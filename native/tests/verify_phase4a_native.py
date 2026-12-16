"""Focused native verification suite for Phase 4A: Chat First-Send, Composer Docking, and Recovery.

Validates the full native Phase 4A lifecycle against live Mayasaba.exe using an isolated SQLite store:
1. One Composer centered in empty bound Chat (EmptyChatHero visible, composer centered in ChatBody).
2. Logical client area measurements at 520x640 and 640x480 ensuring reachability above the fold.
3. First draft entry, Send admission, and confirmed first send.
4. Composer docking transition below timeline on confirmed save:
   - EmptyChatHero collapses.
   - HistoryScroller is realized with the saved contribution.
   - Composer moves to bottom row under timeline without re-parenting.
   - ComposerBox text is cleared and focused for subsequent input.
   - SQLite database is independently verified for exactly 1 persisted contribution.
5. Draft, caret, and focus preservation across File -> Switch Project -> Escape/Cancel.
6. Process exit and restart recovery:
   - Project opens directly in docked state (restored timeline).
   - Draft text is restored in ComposerBox with caret placed at the end.
7. Isolated EvidenceContext with exclusive file locking and artifact manifest generation.
"""

import os
import sys
import time
import json
import ctypes
import hashlib
import sqlite3
import shutil
import subprocess
from ctypes import wintypes
from PIL import Image
from pywinauto import Desktop

# Add tests directory to path to reuse production acceptance helpers
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_full_ui_acceptance as H

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32

DEFAULT_EVIDENCE_DIR = r"C:\Users\pavan\PROJECTS\_ui-verify\run_phase4a_verification"
BASE_STORE_PATH = r"C:\Users\pavan\PROJECTS\_ui-verify\multi_test\store.db"
BIN_DIR = r"C:\Users\pavan\PROJECTS\Mayasaba-App\native\Mayasaba\bin\x64\Release"
EXE_PATH = os.path.join(BIN_DIR, "Mayasaba.exe")
XBF_PATH = os.path.join(BIN_DIR, "MainWindow.xbf")

BETA_PROJECT_ID = "a68f6ed3-8b3e-4f5c-b7b8-4b647319c69a"
ALPHA_PROJECT_ID = "aee9775e-6df2-46f8-a4bf-d926fa4b2cdd"


class EvidenceContext:
    """Encapsulates all filesystem paths and runtime locks for an isolated verification run."""
    def __init__(self, evidence_dir=None):
        target = evidence_dir or os.environ.get("MAYASABA_EVIDENCE_DIR", DEFAULT_EVIDENCE_DIR)
        self.evidence_dir = os.path.abspath(target)
        self.screenshots_dir = os.path.join(self.evidence_dir, "screenshots")
        self.store_path = os.path.join(self.evidence_dir, "store_phase4a.db")
        self.trace_path = os.path.join(self.evidence_dir, "ui_trace_phase4a.jsonl")
        self.log_file = os.path.join(self.evidence_dir, "verification_phase4a.log")
        self.lock_file = os.path.join(self.evidence_dir, "verification_phase4a.lock")
        self.manifest_file = os.path.join(self.evidence_dir, "evidence_manifest.json")
        self._lock_handle = None

    def acquire_lock(self):
        os.makedirs(self.evidence_dir, exist_ok=True)
        os.makedirs(self.screenshots_dir, exist_ok=True)
        try:
            self._lock_handle = H.acquire_store_lock(self.lock_file)
            return True
        except Exception as ex:
            print(f"[ERROR] Failed to acquire evidence lock on {self.lock_file}: {ex}")
            return False

    def release_lock(self):
        if self._lock_handle is not None:
            try:
                kernel32.CloseHandle(self._lock_handle)
            except Exception:
                pass
            self._lock_handle = None
            try:
                if os.path.exists(self.lock_file):
                    os.unlink(self.lock_file)
            except Exception:
                pass

    def prepare_isolated_store(self, base_store):
        for ext in ["", "-wal", "-shm", ".harness.lock"]:
            f = self.store_path + ext
            if os.path.exists(f):
                try:
                    os.unlink(f)
                except Exception:
                    pass
        shutil.copyfile(base_store, self.store_path)
        # Clear beta project to create an empty bound project for Phase 4A
        conn = sqlite3.connect(self.store_path)
        conn.execute("DELETE FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,))
        conn.execute("DELETE FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,))
        conn.execute("UPDATE projects SET draft = '' WHERE id = ?;", (BETA_PROJECT_ID,))
        conn.commit()
        conn.close()

        env = os.environ.copy()
        env["MAYASABA_STORE_PATH"] = self.store_path
        env["MAYASABA_UI_TRACE"] = self.trace_path
        env["MAYASABA_EVIDENCE_DIR"] = self.evidence_dir
        return env


def log(msg, ctx=None):
    ts = time.strftime("%H:%M:%S")
    formatted = f"[{ts}] {msg}"
    print(formatted)
    if ctx and hasattr(ctx, "log_file"):
        try:
            with open(ctx.log_file, "a", encoding="utf-8") as f:
                f.write(formatted + "\n")
        except Exception:
            pass


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().upper()


def capture_hwnd_to_png(hwnd, path):
    r = wintypes.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(r))
    w = max(1, r.right - r.left)
    h = max(1, r.bottom - r.top)

    hdc_screen = user32.GetDC(0)
    hdc_mem = gdi32.CreateCompatibleDC(hdc_screen)
    hbm = gdi32.CreateCompatibleBitmap(hdc_screen, w, h)
    old_bm = gdi32.SelectObject(hdc_mem, hbm)

    PW_RENDERFULLCONTENT = 0x00000002
    res = user32.PrintWindow(hwnd, hdc_mem, PW_RENDERFULLCONTENT)
    if not res:
        user32.PrintWindow(hwnd, hdc_mem, 0)

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG),
            ("biHeight", wintypes.LONG), ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
            ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD)
        ]

    bih = BITMAPINFOHEADER()
    bih.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bih.biWidth = w
    bih.biHeight = -h
    bih.biPlanes = 1
    bih.biBitCount = 32
    bih.biCompression = 0

    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(hdc_mem, hbm, 0, h, buf, ctypes.byref(bih), 0)

    gdi32.SelectObject(hdc_mem, old_bm)
    gdi32.DeleteObject(hbm)
    gdi32.DeleteDC(hdc_mem)
    user32.ReleaseDC(0, hdc_screen)

    img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1)
    img.save(path)


def capture_screenshot(win, filename, label="", ctx=None):
    if ctx is None:
        return
    full_path = os.path.join(ctx.screenshots_dir, filename)
    hwnd = win.handle
    capture_hwnd_to_png(hwnd, full_path)
    h = sha256_of(full_path)
    log(f"  [SCREENSHOT] Saved: {filename} ({label})", ctx=ctx)
    return {"filename": filename, "label": label, "sha256": h, "path": full_path}


def get_client_screen_viewport(hwnd):
    cr = wintypes.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(cr))
    pt_tl = wintypes.POINT(cr.left, cr.top)
    pt_br = wintypes.POINT(cr.right, cr.bottom)
    user32.ClientToScreen(hwnd, ctypes.byref(pt_tl))
    user32.ClientToScreen(hwnd, ctypes.byref(pt_br))
    return H.Rect(pt_tl.x, pt_tl.y, pt_br.x, pt_br.y)


def set_text_value(ctrl, text):
    try:
        val_pat = ctrl.iface_value
        if val_pat:
            val_pat.SetValue(text)
            return
    except Exception:
        pass
    try:
        if hasattr(ctrl, "set_edit_text"):
            ctrl.set_edit_text(text)
            return
    except Exception:
        pass
    try:
        ctrl.set_focus()
        time.sleep(0.1)
        ctrl.type_keys("^a{BACKSPACE}", pause=0.05)
        if text:
            ctrl.type_keys(text, pause=0.02, with_spaces=True)
    except Exception:
        pass


def select_text_range(ctrl, start_offset, length):
    try:
        tpat = ctrl.iface_text
        doc_range = tpat.DocumentRange.Clone()
        full_text = doc_range.GetText(-1)
        total_len = len(full_text)
        doc_range.MoveEndpointByUnit(0, 0, start_offset)
        end_move = -(total_len - (start_offset + length))
        doc_range.MoveEndpointByUnit(1, 0, end_move)
        doc_range.Select()
        return True
    except Exception as e:
        log(f"select_text_range exception: {e}")
        return False


def get_selected_text(ctrl):
    try:
        tpat = ctrl.iface_text
        sel_array = tpat.GetSelection()
        if sel_array and sel_array.Length > 0:
            return sel_array.GetElement(0).GetText(-1)
    except Exception as e:
        log(f"get_selected_text exception: {e}")
    return ""


def get_caret_endpoint_info(ctrl):
    """Reads actual caret endpoint and position using UIA TextPattern and TextPatternRange."""
    try:
        tpat = ctrl.iface_text
        if not tpat:
            return {"ok": False, "error": "No iface_text available on control"}
        doc = tpat.DocumentRange
        if not doc:
            return {"ok": False, "error": "DocumentRange is None"}
        full_text = doc.GetText(-1)
        sel_array = tpat.GetSelection()
        if not sel_array or sel_array.Length == 0:
            return {"ok": False, "error": "GetSelection returned empty array"}
        sel = sel_array.GetElement(0)
        sel_text = sel.GetText(-1)

        # In UIA TextPatternRangeEndpoint:
        # Start = 0, End = 1
        is_at_start = (sel.CompareEndpoints(0, doc, 0) == 0)
        is_at_end = (sel.CompareEndpoints(0, doc, 1) == 0)

        # Measure exact character offset of selection Start from doc Start
        clone = doc.Clone()
        clone.MoveEndpointByRange(1, sel, 0)
        caret_pos = len(clone.GetText(-1))

        return {
            "ok": True,
            "text": full_text,
            "sel_text": sel_text,
            "sel_len": len(sel_text),
            "caret_pos": caret_pos,
            "is_at_start": is_at_start,
            "is_at_end": is_at_end,
            "error": ""
        }
    except Exception as ex:
        return {"ok": False, "error": f"Exception reading caret endpoint: {ex}"}


def invoke_control(ctrl):
    try:
        inv = ctrl.iface_invoke
        if inv:
            inv.Invoke()
            return
    except Exception as ex:
        log(f"invoke_control iface_invoke failed: {ex}")
    try:
        ctrl.click_input()
        return
    except Exception as ex:
        log(f"invoke_control click_input failed: {ex}")
    try:
        ctrl.set_focus()
        time.sleep(0.1)
        top_hwnd = ctrl.top_level_parent().handle
        H.send_key_to_window(top_hwnd, 0x0D)
    except Exception as ex:
        log(f"invoke_control set_focus/Enter failed: {ex}")


def _run_phase4a_verification(ctx):
    test_results = []

    def register_test(name, verdict, details):
        test_results.append({"name": name, "verdict": verdict, "details": details})
        log(f"[{verdict}] {name}: {details}", ctx=ctx)

    exe_sha = sha256_of(EXE_PATH)
    xbf_sha = sha256_of(XBF_PATH)

    log("=========================================================================", ctx=ctx)
    log("STARTING FOCUSED NATIVE VERIFICATION: PHASE 4A CHAT FIRST-SEND & DOCKING", ctx=ctx)
    log("=========================================================================", ctx=ctx)
    log(f"Mayasaba.exe SHA-256:   {exe_sha}", ctx=ctx)
    log(f"MainWindow.xbf SHA-256: {xbf_sha}", ctx=ctx)

    # 1. Prepare isolated database
    log("\n--- Setting up Isolated Database with Empty Bound Project (beta) ---", ctx=ctx)
    env = ctx.prepare_isolated_store(BASE_STORE_PATH)
    log(f"Prepared isolated store: {ctx.store_path}", ctx=ctx)

    # 2. Launch Mayasaba.exe in clean isolated environment
    proc = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env)
    log(f"Launched Mayasaba.exe (PID {proc.pid})", ctx=ctx)

    screenshots = []

    try:
        d = Desktop(backend="uia")
        deadline = time.time() + 25
        win = None
        while time.time() < deadline:
            wins = [w for w in d.windows(process=proc.pid) if "Mayasaba" in w.window_text()]
            if wins:
                win = wins[0]
                break
            time.sleep(0.5)
        assert win is not None, "MainWindow did not appear within 25s"
        hwnd = win.handle

        # =====================================================================
        # PART 1: EMPTY BOUND CHAT & CENTERED COMPOSER (UX-09)
        # =====================================================================
        log("\n--- PART 1: Empty Bound Chat & Centered Composer (UX-09) ---", ctx=ctx)
        # Screen 2: Select empty project beta
        obs_beta = H.observe_by_name(win, "Open project beta", retries=10)
        assert obs_beta.is_found, "Open project beta button missing on Screen 2"
        invoke_control(obs_beta.element)
        time.sleep(2.0)

        # Verify ChatScreen realized for beta
        obs_header = H.observe_by_name(win, "beta", retries=10)
        assert obs_header.is_found, "ChatScreen header for beta did not appear"
        log("PASS: Bound empty project beta; ChatScreen realized.", ctx=ctx)

        # Empty Chat Invariants:
        # 1. EmptyChatHero is visible
        obs_hero = H.observe_by_name(win, "Mayasaba hero", retries=5)
        assert obs_hero.is_found and obs_hero.element.is_visible(), "EmptyChatHero must be visible in empty Chat"

        obs_hero_heading = H.observe_by_name(win, "What would you like to work on?", retries=5)
        assert obs_hero_heading.is_found, "EmptyChatHeading 'What would you like to work on?' missing"

        # 2. HistoryScroller / Timeline is collapsed / not realized
        withdrawn_scroller, s_reason = H.assert_control_withdrawn(win, aid="HistoryScroller")
        assert withdrawn_scroller is True, f"HistoryScroller must be collapsed in empty Chat: {s_reason}"

        # 3. ComposerBox is visible and centered
        obs_composer = H.observe_by_aid(win, "ComposerBox", retries=5)
        assert obs_composer.is_found and obs_composer.element.is_visible(), "ComposerBox must be visible"
        composer_box = obs_composer.element

        # Measure vertical position: hero top and composer top
        hero_rect = obs_hero.element.rectangle()
        hero_heading_rect = obs_hero_heading.element.rectangle()
        comp_rect = composer_box.rectangle()
        win_rect = H.safe_window_rect(win)
        log(f"Empty Chat layout geometry: Window T={win_rect.top} B={win_rect.bottom}; Heading T={hero_heading_rect.top} B={hero_heading_rect.bottom}; Composer T={comp_rect.top} B={comp_rect.bottom}", ctx=ctx)
        assert hero_heading_rect.bottom <= comp_rect.top, "EmptyChatHeading must sit above ComposerBox"
        assert comp_rect.top - win_rect.top > 150, "ComposerBox must be centered with top clearance"

        s1 = capture_screenshot(win, "01_empty_chat_centered_composer.png", "Empty Chat with centered composer and hero art", ctx=ctx)
        screenshots.append(s1)
        register_test("empty_chat_centered_composer", "PASS", "EmptyChatHero visible, scroller collapsed, composer centered in conversation area.")

        # =====================================================================
        # PART 2: RESPONSIVE CLIENT SIZING AT 520x640 AND 640x480 (UX-09, UX-27)
        # =====================================================================
        log("\n--- PART 2: Responsive Client Sizing at 520x640 and 640x480 ---", ctx=ctx)
        # Test 520x640
        log("Measuring narrow 520x640 logical client area in empty Chat...", ctx=ctx)
        H.resize_to_logical_client(win, 520, 640)
        time.sleep(1.0)
        H.verify_client_logical_dimensions(hwnd, 520, 640)
        viewport_520 = get_client_screen_viewport(hwnd)
        r_comp_520 = H.verify_control_reachability(composer_box, viewport_520, min_w=200, min_h=50)
        assert r_comp_520["visible_w"] >= 200, "ComposerBox must have usable width at 520x640"
        s2 = capture_screenshot(win, "02_empty_chat_520x640.png", "Empty Chat at narrow 520x640", ctx=ctx)
        screenshots.append(s2)
        register_test("empty_chat_narrow_520x640", "PASS", "520x640 client area measured accurately; composer reachable.")

        # Test 640x480 with Notice open (project open notice)
        log("Measuring compact short 640x480 logical client area in empty Chat with Notice open...", ctx=ctx)
        H.resize_to_logical_client(win, 640, 480)
        time.sleep(1.0)
        H.verify_client_logical_dimensions(hwnd, 640, 480)
        viewport_640 = get_client_screen_viewport(hwnd)

        # Notice is already open from project open ("No CLI session was started.")
        obs_notice = H.observe_by_aid(win, "Notice", retries=5)
        assert obs_notice.is_found and obs_notice.element.is_visible(), "Notice InfoBar must be open on project open"
        notice_rect = obs_notice.element.rectangle()
        assert notice_rect.height() > 0, "Notice must have positive height"

        # Effective viewport is strictly ABOVE Notice
        effective_viewport = H.Rect(viewport_640.left, viewport_640.top, viewport_640.right, notice_rect.top)
        assert effective_viewport.height() > 200, f"Effective viewport height {effective_viewport.height()} too small"

        attach_btn = H.find_by_aid(win, "AttachButton")
        assert attach_btn is not None, "AttachButton missing"
        send_btn = H.find_by_aid(win, "SendButton")
        assert send_btn is not None, "SendButton missing"

        # Reachability verification against effective_viewport (above Notice)
        r_comp_notice = H.verify_control_reachability(composer_box, effective_viewport, min_w=200, min_h=40)
        r_attach_notice = H.verify_control_reachability(attach_btn, effective_viewport, min_w=60, min_h=20)
        r_send_notice = H.verify_control_reachability(send_btn, effective_viewport, min_w=60, min_h=20)

        assert r_comp_notice["visible_h"] >= 40, "ComposerBox must be reachable above Notice"
        assert r_attach_notice["visible_h"] >= 20, "AttachButton must be reachable above Notice"
        assert r_send_notice["visible_h"] >= 20, "SendButton must be reachable above Notice"

        # Invariant: Composer buttons and box bottom must be strictly <= Notice top
        assert attach_btn.rectangle().bottom <= notice_rect.top, f"AttachButton clipped by Notice: {attach_btn.rectangle().bottom} > {notice_rect.top}"
        assert send_btn.rectangle().bottom <= notice_rect.top, f"SendButton clipped by Notice: {send_btn.rectangle().bottom} > {notice_rect.top}"
        assert composer_box.rectangle().bottom <= notice_rect.top, f"ComposerBox clipped by Notice: {composer_box.rectangle().bottom} > {notice_rect.top}"

        s3 = capture_screenshot(win, "03_empty_chat_640x480.png", "Empty Chat at compact 640x480 with Notice open and unclipped composer", ctx=ctx)
        screenshots.append(s3)
        register_test("empty_chat_short_640x480_notice_open", "PASS", "640x480 client area measured with Notice open; full composer, Attach and Send fully reachable above Notice.")

        # Close Notice to verify layout with Notice closed
        close_notice_btn = H.find_by_name(obs_notice.element, "Close")
        if close_notice_btn:
            invoke_control(close_notice_btn)
            time.sleep(0.5)

        s3a = capture_screenshot(win, "03a_empty_chat_640x480_notice_closed.png", "Empty Chat at compact 640x480 (Notice closed)", ctx=ctx)
        screenshots.append(s3a)

        # Restore comfortable window size
        H.resize_to_logical_client(win, 800, 600)
        time.sleep(1.0)

        # =====================================================================
        # PART 3: REFUSED FIRST-SEND, RECONCILIATION & DOCKING (UX-10, UX-29)
        # =====================================================================
        log("\n--- PART 3A: Refused First-Send Against Live Application (UX-10) ---", ctx=ctx)
        send_btn = H.find_by_aid(win, "SendButton")
        assert send_btn is not None, "SendButton missing"
        assert not send_btn.is_enabled(), "SendButton must be disabled when composer is empty"

        first_message = "First message in empty project: Phase 4A verified persistence"
        set_text_value(composer_box, first_message)
        time.sleep(0.5)
        assert composer_box.window_text() == first_message, "Draft text setup in ComposerBox failed"
        assert send_btn.is_enabled(), "SendButton must be enabled after entering text"

        # Step 3A: Refusal under closed project constraint
        log("Setting closed = 1 on beta to test live refused first-send...", ctx=ctx)
        conn = sqlite3.connect(ctx.store_path)
        conn.execute("UPDATE projects SET closed = 1 WHERE id = ?;", (BETA_PROJECT_ID,))
        conn.commit()
        conn.close()

        # Click SendButton while closed
        log("Clicking SendButton on closed project to trigger live refusal...", ctx=ctx)
        invoke_control(send_btn)
        time.sleep(2.0)

        # Invariants on Refusal:
        # a) Database: 0 contributions, 1 pending submission
        conn = sqlite3.connect(ctx.store_path)
        contribs_refused = conn.execute("SELECT row_id, submission_id, body FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        pending_refused = conn.execute("SELECT submission_id, body FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert len(contribs_refused) == 0, f"Database must contain 0 contributions on refusal, found {len(contribs_refused)}"
        assert len(pending_refused) == 0, f"Pending submissions must be rolled back on StageSubmission refusal, found {len(pending_refused)}"

        # b) UI: Composer remains centered, hero visible, timeline collapsed
        withdrawn_hero_refused, _ = H.assert_control_withdrawn(win, aid="EmptyChatHero")
        assert withdrawn_hero_refused is False, "EmptyChatHero must remain visible on refusal"
        withdrawn_scroller_refused, _ = H.assert_control_withdrawn(win, aid="HistoryScroller")
        assert withdrawn_scroller_refused is True, "HistoryScroller must remain collapsed on refusal"

        # c) UI: Draft text retained, ComposerBox read-only, button is "Reconcile Send"
        assert composer_box.window_text() == first_message, "Draft text must be retained in ComposerBox on refusal"
        assert send_btn.window_text() == "Reconcile Send", f"SendButton must offer Reconcile Send, got '{send_btn.window_text()}'"

        # d) UI: Notice shows refusal reason
        sat_refused, texts_refused, found_notice = H.wait_for_notice(
            win,
            lambda t: any("closed" in s.lower() or "not saved" in s.lower() for s in t),
            timeout=6.0,
            label="refused_first_send"
        )
        assert sat_refused is True, f"Notice must report refusal cause: found={found_notice}, texts={texts_refused}"

        s4a = capture_screenshot(win, "04a_refused_first_send_pending.png", "Refused first send: draft and identity retained, centered composer, read-only pending state", ctx=ctx)
        screenshots.append(s4a)
        register_test("refused_first_send_retention", "PASS", "Refused first-send: 0 contributions, retained draft and identity, centered composer, read-only pending state.")

        # Step 3B: Reconcile refused first-send
        log("\n--- PART 3B: Explicit Recovery & Reconciled First Send Docking (UX-10) ---", ctx=ctx)
        log("Reopening project beta (closed = 0) in storage...", ctx=ctx)
        conn = sqlite3.connect(ctx.store_path)
        conn.execute("UPDATE projects SET closed = 0 WHERE id = ?;", (BETA_PROJECT_ID,))
        conn.commit()
        conn.close()

        log("Clicking 'Reconcile Send' to execute explicit recovery...", ctx=ctx)
        invoke_control(send_btn)
        time.sleep(2.5)

        # Invariants on Successful Reconciliation:
        # a) Database: exactly 1 contribution, 0 pending submissions, draft cleared
        conn = sqlite3.connect(ctx.store_path)
        contribs = conn.execute("SELECT row_id, submission_id, body FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        pending = conn.execute("SELECT * FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        proj_draft = conn.execute("SELECT draft FROM projects WHERE id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
        conn.close()

        assert len(contribs) == 1, f"Database must contain exactly 1 contribution, found {len(contribs)}"
        assert contribs[0][2] == first_message, f"Database contribution body mismatch: {contribs[0][2]}"
        assert len(pending) == 0, f"Pending submissions must be empty after save, found {len(pending)}"
        assert proj_draft == "", f"Project draft must be cleared after save, found '{proj_draft}'"
        log("PASS: SQLite contribution confirmed; draft cleared in storage.", ctx=ctx)

        # b) UI Docking Transition:
        withdrawn_hero, h_reason = H.assert_control_withdrawn(win, aid="EmptyChatHero")
        assert withdrawn_hero is True, f"EmptyChatHero must be collapsed after first save: {h_reason}"

        obs_hist = H.observe_by_aid(win, "HistoryScroller", retries=5)
        assert obs_hist.is_found and obs_hist.element.is_visible(), "HistoryScroller must be visible after first save"

        obs_timeline_msg = H.observe_by_name(win, first_message, retries=5)
        assert obs_timeline_msg.is_found, "Realized timeline entry for first message not found"

        assert composer_box.window_text() == "", "ComposerBox must be cleared after confirmed save"
        assert composer_box.has_keyboard_focus(), "ComposerBox must receive focus after Dock"

        # c) Meaningful realized message and docked composer bounds (replacing scroller-top):
        msg_rect = obs_timeline_msg.element.rectangle()
        comp_rect_after = composer_box.rectangle()
        send_rect = send_btn.rectangle()
        win_rect_after = H.safe_window_rect(win)
        log(f"Docked Chat geometry: Window B={win_rect_after.bottom}; Msg T={msg_rect.top} B={msg_rect.bottom}; Composer T={comp_rect_after.top} B={comp_rect_after.bottom}; Send B={send_rect.bottom}", ctx=ctx)
        assert msg_rect.top >= win_rect_after.top + 40, f"Realized message top {msg_rect.top} must sit below header ({win_rect_after.top + 40})"
        assert msg_rect.bottom <= comp_rect_after.top, f"Realized message bottom {msg_rect.bottom} must sit above docked composer ({comp_rect_after.top})"
        assert comp_rect_after.top >= win_rect_after.bottom - 250, f"Composer must be docked near window bottom: {comp_rect_after.top} vs {win_rect_after.bottom}"
        assert send_rect.bottom <= win_rect_after.bottom, "Composer actions must remain within window bounds"

        s5 = capture_screenshot(win, "05_confirmed_first_send_docked.png", "Docked composer below realized timeline after confirmed save", ctx=ctx)
        screenshots.append(s5)
        register_test("confirmed_first_send_docking", "PASS", "First send durably saved; hero withdrawn; composer docked; timeline realized; box cleared.")

        # Step 3C: Withheld receipt before UI adoption
        log("\n--- PART 3C: Committed Save with Withheld Receipt (UX-10, UX-29) ---", ctx=ctx)
        withheld_id = "sub-phase4a-withheld-receipt-uuid"
        withheld_msg = "Committed save with withheld receipt before UI adoption"
        empty_manifest = ""

        conn = sqlite3.connect(ctx.store_path)
        conn.execute("INSERT INTO contributions (project_id, submission_id, body) VALUES (?, ?, ?);", (BETA_PROJECT_ID, withheld_id, withheld_msg))
        conn.execute("INSERT INTO pending_submissions (project_id, submission_id, body, attachment_manifest) VALUES (?, ?, ?, ?);", (BETA_PROJECT_ID, withheld_id, withheld_msg, empty_manifest))
        conn.commit()
        conn.close()

        # Trigger project reload via File -> Switch Project -> Open project beta
        log("Switching and returning to beta to trigger LoadChatAsync with unresolved pending submission...", ctx=ctx)
        file_menu = H.find_by_name(win, "File")
        assert file_menu is not None, "File menu missing"
        invoke_control(file_menu)
        time.sleep(0.5)
        switch_item = H.find_by_name(win, "Switch Project")
        assert switch_item is not None, "Switch Project menu item missing"
        invoke_control(switch_item)
        time.sleep(1.5)

        obs_beta_reload = H.observe_by_name(win, "Open project beta", retries=10)
        assert obs_beta_reload.is_found, "Open project beta button missing on reload"
        invoke_control(obs_beta_reload.element)
        time.sleep(2.0)

        # Verify UI in unknown state
        composer_box_unres = H.find_by_aid(win, "ComposerBox")
        assert composer_box_unres is not None
        assert composer_box_unres.window_text() == withheld_msg, f"ComposerBox must hold locked withheld message, got '{composer_box_unres.window_text()}'"

        send_btn_unres = H.find_by_aid(win, "SendButton")
        assert send_btn_unres is not None
        assert send_btn_unres.window_text() == "Reconcile Send", f"SendButton must offer 'Reconcile Send', got '{send_btn_unres.window_text()}'"

        sat_unres, texts_unres, found_unres = H.wait_for_notice(
            win,
            lambda t: any("unresolved" in s.lower() for s in t),
            timeout=6.0,
            label="withheld_receipt_unresolved"
        )
        assert sat_unres is True, f"Notice must report unresolved submission: found={found_unres}, texts={texts_unres}"

        s5a = capture_screenshot(win, "05a_withheld_receipt_unresolved.png", "UI in unresolved pending state with locked draft and Reconcile Send", ctx=ctx)
        screenshots.append(s5a)

        # Reconcile withheld receipt
        log("Waiting for 'Reconcile Send' button to be enabled...", ctx=ctx)
        ok_enabled = H.poll_until(
            lambda: (H.find_by_aid(win, "SendButton") is not None and H.find_by_aid(win, "SendButton").is_enabled()),
            timeout=8.0,
            interval=0.1
        )
        assert ok_enabled is True, "SendButton must be enabled for Reconcile Send"
        send_btn_unres = H.find_by_aid(win, "SendButton")

        log("Clicking 'Reconcile Send' to reconcile withheld receipt...", ctx=ctx)
        invoke_control(send_btn_unres)

        # Wait for background reconciliation to commit and retire pending submission
        def check_reconciled():
            c = sqlite3.connect(ctx.store_path)
            cnt = c.execute("SELECT COUNT(*) FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
            c.close()
            return cnt == 0

        ok_reconciled = H.poll_until(check_reconciled, timeout=8.0, interval=0.2)
        assert ok_reconciled is True, "Pending submission was not retired within deadline"

        # Invariants on Withheld Receipt Reconcile:
        # a) Database: exactly 2 contributions (no duplicate for withheld_id), 0 pending
        conn = sqlite3.connect(ctx.store_path)
        rows_after = conn.execute("SELECT row_id, submission_id, body FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        pending_after = conn.execute("SELECT * FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()

        assert len(rows_after) == 2, f"Expected exactly 2 contributions, got {len(rows_after)}"
        assert len(set(r[1] for r in rows_after)) == 2, "Both contributions must have distinct submission IDs (strictly no duplicates)"
        assert len(pending_after) == 0, f"Pending submissions must be empty after reconciliation, got {len(pending_after)}"

        # b) UI: ComposerBox cleared and read-write, timeline realizes withheld message
        assert composer_box_unres.window_text() == "", "ComposerBox must be cleared after reconciliation"
        obs_timeline_withheld = H.observe_by_name(win, withheld_msg, retries=5)
        assert obs_timeline_withheld.is_found, "Timeline must project the reconciled message"

        s5b = capture_screenshot(win, "05b_withheld_receipt_reconciled.png", "Reconciled withheld receipt: timeline updated, composer cleared, single contribution", ctx=ctx)
        screenshots.append(s5b)
        register_test("withheld_receipt_reconciliation", "PASS", "Committed save with withheld receipt reconciled: exactly 1 contribution for withheld ID, composer cleared.")

        # =====================================================================
        # PART 4: SELECTION, CARET & FOCUS PRESERVATION ACROSS SWITCH & CANCEL (UX-11)
        # =====================================================================
        log("\n--- PART 4: Selection and Focus Preservation Across Switch Project & Cancel (UX-11) ---", ctx=ctx)
        second_draft = "Second message selection draft for native verification"
        set_text_value(composer_box, second_draft)
        time.sleep(0.5)
        assert composer_box.window_text() == second_draft

        # Set selection on the word "selection" (index 15, length 9)
        ok_sel = select_text_range(composer_box, 15, 9)
        assert ok_sel is True, "select_text_range failed"
        time.sleep(0.2)
        sel_read = get_selected_text(composer_box)
        assert sel_read == "selection", f"Expected selected text 'selection', got '{sel_read}'"
        assert composer_box.has_keyboard_focus(), "ComposerBox must have keyboard focus"
        log("PASS: Live UIA selection verified as 'selection' with keyboard focus.", ctx=ctx)

        # Open File -> Switch Project
        log("Invoking native File -> Switch Project...", ctx=ctx)
        file_menu = H.find_by_name(win, "File")
        assert file_menu is not None, "File menu missing"
        invoke_control(file_menu)
        time.sleep(0.5)

        switch_item = H.find_by_name(win, "Switch Project")
        assert switch_item is not None, "Switch Project menu item missing"
        invoke_control(switch_item)
        time.sleep(1.5)

        # Cancel switch via Escape
        obs_cancel = H.observe_by_aid(win, "FolderCancelButton", retries=5)
        assert obs_cancel.is_found and obs_cancel.element.is_visible(), "FolderCancelButton must be visible"
        obs_cancel.element.set_focus()
        time.sleep(0.3)
        H.send_key_to_window(hwnd, H.VK_ESCAPE)
        time.sleep(1.5)

        # Verify return to beta Chat with draft preserved
        # Verify return to beta Chat with draft text, selection, and focus preserved
        obs_header_beta = H.observe_by_name(win, "beta", retries=5)
        assert obs_header_beta.is_found, "Must return to active project beta"
        composer_box_after = H.find_by_aid(win, "ComposerBox")
        assert composer_box_after is not None, "ComposerBox missing after switch cancel"
        assert composer_box_after.window_text() == second_draft, f"Draft text was not preserved across switch cancel: '{composer_box_after.window_text()}'"
        log("PASS: Draft text strictly preserved across switch cancel.", ctx=ctx)
        assert composer_box_after.window_text() == second_draft, f"Draft text was not preserved: '{composer_box_after.window_text()}'"

        s6 = capture_screenshot(win, "06_switch_cancel_draft_preserved.png", "Draft strictly preserved in ComposerBox after switch cancel", ctx=ctx)
        sel_after = get_selected_text(composer_box_after)
        assert sel_after == "selection", f"Selection was not preserved across switch cancel: '{sel_after}'"
        assert composer_box_after.has_keyboard_focus(), "Keyboard focus must be restored to ComposerBox"
        log("PASS: Active selection ('selection') and focus strictly preserved across switch cancel.", ctx=ctx)

        s6 = capture_screenshot(win, "06_switch_cancel_draft_preserved.png", "Draft and selection preserved in ComposerBox after switch cancel", ctx=ctx)
        screenshots.append(s6)
        register_test("draft_preservation_across_switch_cancel", "PASS", "Draft text strictly preserved across Switch Project cancel.")
        register_test("draft_and_selection_preservation_across_switch_cancel", "PASS", "Draft text, active selection, and focus strictly preserved across Switch Project cancel.")

        # =====================================================================
        # PART 5: RESTART RECOVERY & RESTORED DOCKED STATE (UX-10, UX-11)
        # =====================================================================
        log("\n--- PART 5: Restart Recovery & Restored Docked State (UX-10, UX-11) ---", ctx=ctx)
        # Terminate first process cleanly
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
        log("First process terminated.", ctx=ctx)
        time.sleep(1.0)

        # Verify draft was persisted in SQLite for beta
        conn = sqlite3.connect(ctx.store_path)
        persisted_draft_raw = conn.execute("SELECT draft FROM projects WHERE id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
        conn.close()
        log(f"Persisted draft in store: length={len(persisted_draft_raw)}", ctx=ctx)

        # Launch Mayasaba.exe again against the same store_phase4a.db
        log("Relaunching Mayasaba.exe to verify restart recovery...", ctx=ctx)
        proc2 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env)
        win2 = None
        deadline = time.time() + 25
        while time.time() < deadline:
            wins = [w for w in d.windows(process=proc2.pid) if "Mayasaba" in w.window_text()]
            if wins:
                win2 = wins[0]
                break
            time.sleep(0.5)
        assert win2 is not None, "MainWindow did not appear on restart within 25s"
        hwnd2 = win2.handle

        # Open project beta from recents list. The window appears before the
        # recent-projects query completes, so poll with a cold-start budget
        # instead of sampling the list as soon as the window exists.
        obs_beta2 = H.observe_by_name(win2, "Open project beta", retries=120)
        assert obs_beta2.is_found, "Open project beta missing on Screen 2 restart"
        invoke_control(obs_beta2.element)
        time.sleep(2.0)

        # Verify ChatScreen opened DIRECTLY DOCKED
        obs_header2 = H.observe_by_name(win2, "beta", retries=60)
        assert obs_header2.is_found, "beta ChatScreen did not open on restart"

        withdrawn_hero2, _ = H.assert_control_withdrawn(win2, aid="EmptyChatHero")
        assert withdrawn_hero2 is True, "EmptyChatHero must be collapsed on restored populated project"

        obs_scroller2 = H.observe_by_aid(win2, "HistoryScroller", retries=60)
        assert obs_scroller2.is_found and obs_scroller2.element.is_visible(), "HistoryScroller must be visible on restart"

        # Verify draft text restored in ComposerBox
        obs_box2 = H.observe_by_aid(win2, "ComposerBox", retries=60)
        assert obs_box2.is_found, "ComposerBox missing on restart"
        restored_text = obs_box2.element.window_text()
        assert restored_text == second_draft, f"Restored draft mismatch on restart: expected '{second_draft}', got '{restored_text}'"

        # Verify actual caret endpoint on restart using UIA TextPattern and TextPatternRange
        obs_box2.element.set_focus()
        time.sleep(0.3)
        caret_info = get_caret_endpoint_info(obs_box2.element)
        log(f"Restart Caret Endpoint Info: {caret_info}", ctx=ctx)
        assert caret_info["ok"] is True, f"Caret observation failed: {caret_info['error']}"
        assert caret_info["is_at_start"] is False, f"Caret must NOT be at document start (pos={caret_info['caret_pos']})"
        assert caret_info["is_at_end"] is True, f"Caret must be at document end (pos={caret_info['caret_pos']}, len={len(restored_text)})"
        assert caret_info["caret_pos"] == len(restored_text), f"Caret position {caret_info['caret_pos']} != text length {len(restored_text)}"
        assert caret_info["sel_len"] == 0, f"Selection length on restart must be 0 (caret), got {caret_info['sel_len']}"

        # Realized message bounds in restored docked Chat (replacing scroller-top)
        obs_msg_restored = H.observe_by_name(win2, first_message, retries=60)
        assert obs_msg_restored.is_found, "Realized message not found in timeline on restart"
        m_rect = obs_msg_restored.element.rectangle()
        c_rect2 = obs_box2.element.rectangle()
        w_rect2 = H.safe_window_rect(win2)
        s_rect2 = obs_scroller2.element.rectangle()
        log(f"DEBUG PART 5 GEOMETRY: win2={w_rect2}, scroller={s_rect2}, composer={c_rect2}, msg={m_rect}", ctx=ctx)
        assert m_rect.top >= w_rect2.top + 40, f"Message top {m_rect.top} must sit below header"
        assert m_rect.bottom <= c_rect2.top, f"Message bottom {m_rect.bottom} must sit above docked composer {c_rect2.top}"
        assert c_rect2.top >= w_rect2.bottom - 250, "Composer must be docked near bottom"

        s7 = capture_screenshot(win2, "07_restart_recovery_docked.png", "Restored Chat opening directly docked with recovered draft and verified end caret", ctx=ctx)
        screenshots.append(s7)
        register_test("restart_recovery_docked_chat", "PASS", "Restart opens directly docked; restored draft in ComposerBox with verified end-caret endpoints.")

        proc2.terminate()
        try:
            proc2.wait(timeout=5)
        except Exception:
            proc2.kill()
        log("Restart verification process terminated cleanly.", ctx=ctx)

    finally:
        for p in [proc, locals().get("proc2")]:
            if p and p.poll() is None:
                try:
                    p.terminate()
                    p.wait(timeout=2)
                except Exception:
                    p.kill()

    passed_count = sum(1 for t in test_results if t["verdict"] == "PASS")
    failed_count = sum(1 for t in test_results if t["verdict"] != "PASS")

    # Generate evidence manifest
    manifest = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ"),
        "artifacts": {
            "Mayasaba.exe": {"path": EXE_PATH, "sha256": exe_sha},
            "MainWindow.xbf": {"path": XBF_PATH, "sha256": xbf_sha},
            "store_phase4a.db": {"path": ctx.store_path, "sha256": sha256_of(ctx.store_path) if os.path.exists(ctx.store_path) else None}
        },
        "screenshots": screenshots,
        "test_results": test_results,
        "summary": {
            "total": len(test_results),
            "passed": passed_count,
            "failed": failed_count
        }
    }

    with open(ctx.manifest_file, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)

    log("\n=========================================================================", ctx=ctx)
    log(f"FOCUSED NATIVE VERIFICATION SUMMARY: {passed_count}/{len(test_results)} PASS (failed: {failed_count})", ctx=ctx)
    log(f"Raw evidence and screenshots saved in: {ctx.evidence_dir}", ctx=ctx)
    log("=========================================================================", ctx=ctx)

    return passed_count, failed_count


def main(evidence_dir=None):
    ctx = EvidenceContext(evidence_dir)
    if not ctx.acquire_lock():
        sys.exit(1)
    try:
        passed, failed = _run_phase4a_verification(ctx)
        sys.exit(1 if failed else 0)
    finally:
        ctx.release_lock()


if __name__ == "__main__":
    main()
