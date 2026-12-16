"""End-to-end WinUI + Storage + TurnOrchestrator native integration verification suite.

Covers:
1. Live post-commit receipt loss (`MAYASABA_TEST_WITHHOLD_RECEIPT_ONCE=1`) through production
   `SubmitAsync`, proving SQLite commit + UI unknown hold + `Reconcile Send` -> strictly
   1 contribution row and 1 realized timeline entry without duplicates or premature docking.
2. Live machine CLI Start admission refusal (honest D-11 Claude tie / unauthenticated CLIs,
   never fabricating responses or falling back to 1-2 agents).
3. Controlled local CLI executable end-to-end flow via real `cli_pins` in isolated SQLite
   (without UI fixtures inside Mayasaba):
   - Project binding -> explicit Start -> 3 project-scoped sessions (STARTING until a launch is observed)
   - Turn 0 -> Hermes rotating writer -> consolidated reply + expandable Show details
   - Turn 1 -> Kilo Code rotating writer -> consolidated reply
   - Turn 2 -> Explicit Stop cancelling an in-flight hung child tree (`TRIGGER_HANG`)
   - App restart -> restored consolidated history + revoked Start requiring explicit Start
"""

import ctypes
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import time
from ctypes import wintypes

from PIL import Image
from pywinauto import Desktop

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_full_ui_acceptance as H
import verify_phase4a_native as P4A

DEFAULT_EVIDENCE_DIR = r"C:\Users\pavan\PROJECTS\_ui-verify\run_turn_verification"
BASE_STORE_PATH = r"C:\Users\pavan\PROJECTS\_ui-verify\multi_test\store.db"
BIN_DIR = r"C:\Users\pavan\PROJECTS\Mayasaba-App\native\Mayasaba\bin\x64\Release"
EXE_PATH = os.path.join(BIN_DIR, "Mayasaba.exe")
XBF_PATH = os.path.join(BIN_DIR, "MainWindow.xbf")
MOCK_CLI_EXE = r"C:\Users\pavan\PROJECTS\Mayasaba-App\native\tests\bin\mock_cli.exe"
PROD_DB_PATH = os.path.expandvars(r"%LOCALAPPDATA%\Mayasaba\mayasaba.db")

BETA_PROJECT_ID = "a68f6ed3-8b3e-4f5c-b7b8-4b647319c69a"
ALPHA_PROJECT_ID = "aee9775e-6df2-46f8-a4bf-d926fa4b2cdd"


class TurnEvidenceContext:
    def __init__(self, evidence_dir=None):
        target = evidence_dir or os.environ.get("MAYASABA_EVIDENCE_DIR", DEFAULT_EVIDENCE_DIR)
        self.evidence_dir = os.path.abspath(target)
        self.screenshots_dir = os.path.join(self.evidence_dir, "screenshots")
        self.clis_dir = os.path.join(self.evidence_dir, "controlled_clis")
        self.log_file = os.path.join(self.evidence_dir, "verification_turn.log")
        self.lock_file = os.path.join(self.evidence_dir, "verification_turn.lock")
        self.manifest_file = os.path.join(self.evidence_dir, "evidence_manifest.json")
        self._lock_handle = None

    def acquire_lock(self):
        os.makedirs(self.evidence_dir, exist_ok=True)
        os.makedirs(self.screenshots_dir, exist_ok=True)
        os.makedirs(self.clis_dir, exist_ok=True)
        self._lock_handle = H.acquire_store_lock(self.lock_file)
        return True

    def release_lock(self):
        if self._lock_handle is not None:
            try:
                ctypes.windll.kernel32.CloseHandle(self._lock_handle)
            except Exception:
                pass
            self._lock_handle = None
            try:
                if os.path.exists(self.lock_file):
                    os.unlink(self.lock_file)
            except Exception:
                pass

    def prepare_clean_store(self, db_name, extra_env=None):
        store_path = os.path.join(self.evidence_dir, db_name)
        trace_path = os.path.join(self.evidence_dir, db_name + ".trace.jsonl")
        for suffix in ["", "-wal", "-shm", ".harness.lock"]:
            p = store_path + suffix
            if os.path.exists(p):
                os.unlink(p)
        if os.path.exists(trace_path):
            os.unlink(trace_path)

        shutil.copyfile(BASE_STORE_PATH, store_path)
        conn = sqlite3.connect(store_path)
        # Ensure schema tables for turns/sessions/pins don't retain leftovers if base store had any
        tables = {r[0] for r in conn.execute("SELECT name FROM sqlite_master WHERE type='table';").fetchall()}
        for tbl in [
            "contributions", "pending_submissions", "attachments",
            "chat_turns", "agent_chat_responses", "chat_reply_drafts",
            "chat_reply_reviews", "consolidated_chat_replies", "agent_sessions", "cli_pins"
        ]:
            if tbl in tables:
                if tbl == "cli_pins":
                    conn.execute("DELETE FROM cli_pins;")
                else:
                    conn.execute(f"DELETE FROM {tbl} WHERE project_id = ?;", (BETA_PROJECT_ID,))
        conn.execute("UPDATE projects SET draft = '', closed = 0 WHERE id = ?;", (BETA_PROJECT_ID,))
        conn.commit()
        conn.close()

        env = os.environ.copy()
        env["MAYASABA_STORE_PATH"] = store_path
        env["MAYASABA_UI_TRACE"] = trace_path
        env["MAYASABA_EVIDENCE_DIR"] = self.evidence_dir
        if extra_env:
            env.update(extra_env)
        return store_path, trace_path, env


def wait_for_window(proc, timeout=25):
    d = Desktop(backend="uia")
    deadline = time.time() + timeout
    while time.time() < deadline:
        wins = [w for w in d.windows(process=proc.pid) if "Mayasaba" in w.window_text()]
        if wins:
            return wins[0]
        time.sleep(0.4)
    raise AssertionError(f"MainWindow did not appear within {timeout}s for PID {proc.pid}")


def kill_proc(proc):
    if proc is None:
        return
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except Exception:
        try:
            proc.kill()
        except Exception:
            pass


def type_composer_text(win, hwnd, text):
    box = H.observe_by_aid(win, "ComposerBox", retries=8)
    assert box.is_found, "ComposerBox not found"
    box.element.set_focus()
    time.sleep(0.2)
    P4A.set_text_value(box.element, text)
    time.sleep(0.2)
    assert box.element.window_text() == text, f"Composer text mismatch: '{box.element.window_text()}'"
    return box.element


def find_all_texts(win):
    texts = []
    for ctrl in win.descendants():
        try:
            nm = ctrl.window_text()
            if nm:
                texts.append(nm)
        except Exception:
            pass
        try:
            tp = ctrl.iface_text
            if tp:
                t = tp.DocumentRange.GetText(-1)
                if t:
                    texts.append(t)
        except Exception:
            pass
    return texts


def run_suite(ctx):
    results = []
    screenshots = []

    def record(name, verdict, details):
        results.append({"name": name, "verdict": verdict, "details": details})
        P4A.log(f"[{verdict}] {name}: {details}", ctx=ctx)

    prod_hash_before = P4A.sha256_of(PROD_DB_PATH) if os.path.exists(PROD_DB_PATH) else "ABSENT"
    exe_sha = P4A.sha256_of(EXE_PATH)
    xbf_sha = P4A.sha256_of(XBF_PATH)
    P4A.log(f"Mayasaba.exe SHA-256:   {exe_sha}", ctx=ctx)
    P4A.log(f"MainWindow.xbf SHA-256: {xbf_sha}", ctx=ctx)
    P4A.log(f"Prod DB SHA-256 before: {prod_hash_before}", ctx=ctx)

    # =========================================================================
    # TEST 1: Real Live Post-Commit Receipt Loss & Recovery (`Reconcile Send`)
    # =========================================================================
    P4A.log("\n=== TEST 1: Live Post-Commit Receipt Loss & Recovery ===", ctx=ctx)
    store1, _, env1 = ctx.prepare_clean_store(
        "store_turn_receipt.db",
        {"MAYASABA_TEST_WITHHOLD_RECEIPT_ONCE": "1"},
    )
    proc1 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env1)
    try:
        win1 = wait_for_window(proc1)
        hwnd1 = win1.handle
        btn_beta = H.observe_by_name(win1, "Open project beta", retries=12)
        assert btn_beta.is_found, "Open project beta missing on Screen 2"
        P4A.invoke_control(btn_beta.element)
        time.sleep(1.5)
        assert H.observe_by_name(win1, "beta", retries=10).is_found, "Chat did not open for beta"

        msg1 = "Live post-commit receipt loss recovery verification"
        box1 = type_composer_text(win1, hwnd1, msg1)
        send1 = H.observe_by_aid(win1, "SendButton", retries=5).element
        assert send1.is_enabled(), "SendButton must be enabled"
        P4A.invoke_control(send1)
        time.sleep(2.5)

        # DB already committed strictly 1 row (no pending_submissions row needed because SaveContribution succeeded before withhold)
        conn = sqlite3.connect(store1)
        c_rows = conn.execute("SELECT row_id, submission_id, body FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        p_rows = conn.execute("SELECT submission_id FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert len(c_rows) == 1 and c_rows[0][2] == msg1, f"Expected 1 committed row in DB, got {c_rows}"
        assert len(p_rows) == 0, f"Expected 0 pending_submissions in DB after commit, got {p_rows}"

        # UI MUST remain un-docked, read-only, offering Reconcile Send, zero realized messages!
        w_hero, _ = H.assert_control_withdrawn(win1, aid="EmptyChatHero")
        w_scroller, _ = H.assert_control_withdrawn(win1, aid="HistoryScroller")
        assert w_hero is False, "EmptyChatHero must remain visible (no premature dock)"
        assert w_scroller is True, "HistoryScroller must remain collapsed during withheld receipt"
        assert box1.window_text() == msg1, "Exact draft must remain in ComposerBox"
        assert send1.window_text() == "Reconcile Send", f"Expected 'Reconcile Send', got '{send1.window_text()}'"
        sat_n, _, _ = H.wait_for_notice(win1, lambda t: any("not confirmed" in s.lower() or "reconcile" in s.lower() for s in t), timeout=5.0)
        assert sat_n, "Notice must explain withheld/unconfirmed outcome"

        s1 = P4A.capture_screenshot(win1, "01_live_post_commit_receipt_withheld.png", "Live post-commit receipt withheld before UI adoption", ctx=ctx)
        screenshots.append(s1)

        # Now click Reconcile Send -> hits Duplicate replay -> strictly 1 DB row, 1 UI item, docked composer
        P4A.invoke_control(send1)
        time.sleep(2.5)

        conn = sqlite3.connect(store1)
        c_after = conn.execute("SELECT row_id, submission_id, body FROM contributions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        p_after = conn.execute("SELECT submission_id FROM pending_submissions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert len(c_after) == 1 and c_after[0][1] == c_rows[0][1], f"Reconciliation must retain exact single submission_id: {c_after}"
        assert len(p_after) == 0, "Pending row must be clean after Duplicate replay"

        w_hero2, _ = H.assert_control_withdrawn(win1, aid="EmptyChatHero")
        assert w_hero2 is True, "Composer must dock after Reconcile Send confirms Duplicate save"
        obs_msg = H.observe_by_name(win1, msg1, retries=6)
        assert obs_msg.is_found, "Realized message must appear in timeline after reconciliation"
        assert box1.window_text() == "", "ComposerBox must clear after confirmed reconciliation"

        s2 = P4A.capture_screenshot(win1, "02_reconciled_after_post_commit_loss.png", "Reconciled after post-commit receipt loss: 1 contribution, docked", ctx=ctx)
        screenshots.append(s2)
        record("live_post_commit_receipt_loss_reconciliation", "PASS", f"Committed sub={c_rows[0][1]}, withheld receipt in UI -> Reconcile Send produced 1 DB row & 1 docked message.")
    finally:
        kill_proc(proc1)
        time.sleep(0.8)

    # =========================================================================
    # TEST 2: Live Machine CLI Start Admission Gate (No Mock Pins)
    # =========================================================================
    P4A.log("\n=== TEST 2: Live Machine CLI Start Admission Gate ===", ctx=ctx)
    store2, _, env2 = ctx.prepare_clean_store("store_turn_live_clis.db")
    proc2 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env2)
    try:
        win2 = wait_for_window(proc2)
        P4A.invoke_control(H.observe_by_name(win2, "Open project beta", retries=12).element)
        time.sleep(5.0)  # Let cold probes run on Hermes, Kilo, Claude tie
        start_btn2 = H.observe_by_aid(win2, "StartButton", retries=6).element
        P4A.invoke_control(start_btn2)
        sat_blk, blk_texts, _ = H.wait_for_notice(
            win2,
            lambda t: any("start incomplete" in s.lower() or "selection" in s.lower() or "checking" in s.lower() for s in t),
            timeout=20.0,
        )
        assert sat_blk, f"Expected truthful Start blocker notice for unpinned live CLIs, got {blk_texts}"

        conn = sqlite3.connect(store2)
        idle_count = conn.execute("SELECT COUNT(*) FROM agent_sessions WHERE project_id = ? AND state = 'IDLE';", (BETA_PROJECT_ID,)).fetchone()[0]
        reply_count = conn.execute("SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
        conn.close()
        # C08: IDLE is recorded only after an observed native reply, never by
        # admission alone (TurnOrchestrator.cpp records IDLE at the reply, and
        # Start records STARTING). Start was refused here and no turn ran, so no
        # session may be IDLE. The previous assertion (`idle_count != 3 or
        # reply_count == 0`) was satisfied by reply_count == 0 no matter what the
        # session rows said, so it could not detect a launch claimed without one.
        assert idle_count == 0, f"No session may be IDLE without an observed reply, got {idle_count}"
        assert reply_count == 0, "No consolidated reply may exist when live Start fails"

        s3 = P4A.capture_screenshot(win2, "03_live_cli_start_blocked_d11.png", "Live Start truthfully refused without D-11 Claude pin or 1/2-agent fallback", ctx=ctx)
        screenshots.append(s3)
        record("live_machine_cli_start_refusal", "PASS", f"Explicit Start refused cleanly on machine CLI tie/missing pin; replies=0. Notice={blk_texts}")
    finally:
        kill_proc(proc2)
        time.sleep(0.8)

    # =========================================================================
    # TEST 3: Controlled Local CLIs End-to-End Flow + Stop + Restart
    # =========================================================================
    P4A.log("\n=== TEST 3: Controlled CLIs Full E2E Conversation, Rotation, Stop & Restart ===", ctx=ctx)
    assert os.path.exists(MOCK_CLI_EXE), f"Missing {MOCK_CLI_EXE}"
    h_exe = os.path.join(ctx.clis_dir, "hermes_ctrl.exe")
    k_exe = os.path.join(ctx.clis_dir, "kilo_ctrl.exe")
    c_exe = os.path.join(ctx.clis_dir, "claude_ctrl.exe")
    shutil.copyfile(MOCK_CLI_EXE, h_exe)
    shutil.copyfile(MOCK_CLI_EXE, k_exe)
    shutil.copyfile(MOCK_CLI_EXE, c_exe)

    store3, _, env3 = ctx.prepare_clean_store("store_turn_e2e.db")
    # First boot Mayasaba.exe briefly so production Storage migrates the copied
    # store to the current schema cleanly (the version is Storage::SchemaVersion(),
    # not a fixed number this harness should restate)
    proc_mig = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env3)
    try:
        win_mig = wait_for_window(proc_mig)
        assert H.observe_by_name(win_mig, "Open project beta", retries=12).is_found, "schema migration init failed on Screen 2"
    finally:
        kill_proc(proc_mig)
        time.sleep(0.8)

    # Seed exact canonical path + SHA-256 into SQLite cli_pins (standard D-11 pin persistence)
    conn = sqlite3.connect(store3)
    for key, p in [("hermes", h_exe), ("kilo-code", k_exe), ("claude-code", c_exe)]:
        conn.execute(
            "INSERT INTO cli_pins (cli_key, canonical_path, stable_identity, sha256) VALUES (?, ?, '', ?);",
            (key, os.path.abspath(p), P4A.sha256_of(p).lower()),
        )
    conn.commit()
    conn.close()

    proc3 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env3)
    try:
        win3 = wait_for_window(proc3)
        hwnd3 = win3.handle
        P4A.invoke_control(H.observe_by_name(win3, "Open project beta", retries=12).element)
        time.sleep(2.5)  # Wait for pinned --version probes

        start_btn3 = H.observe_by_aid(win3, "StartButton", retries=6).element
        P4A.invoke_control(start_btn3)
        sat_started, st_texts, _ = H.wait_for_notice(
            win3,
            lambda t: any("start admitted: all three project-scoped cli sessions" in s.lower() for s in t),
            timeout=15.0,
        )
        assert sat_started, f"Expected Started confirmation notice, got {st_texts}"

        conn = sqlite3.connect(store3)
        idle_sess = conn.execute("SELECT cli_key, state FROM agent_sessions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        # Admission is not a launch: Start records STARTING until a turn observes the native handshake.
        assert len(idle_sess) == 3 and all(r[1] == "STARTING" for r in idle_sess), f"Expected 3 STARTING sessions after Start, got {idle_sess}"

        # Turn 0 -> Hermes rotating writer
        msg_t0 = "Hello team, please review our project plan"
        type_composer_text(win3, hwnd3, msg_t0)
        P4A.invoke_control(H.observe_by_aid(win3, "SendButton", retries=5).element)

        deadline = time.time() + 20.0
        while time.time() < deadline:
            conn = sqlite3.connect(store3)
            cnt = conn.execute("SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
            conn.close()
            if cnt >= 1:
                break
            time.sleep(0.3)

        conn = sqlite3.connect(store3)
        turns = conn.execute("SELECT turn_ordinal, writer_cli, state, failure_reason FROM chat_turns WHERE project_id = ? ORDER BY turn_ordinal;", (BETA_PROJECT_ID,)).fetchall()
        resps = conn.execute("SELECT cli_key, status FROM agent_chat_responses WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        revs = conn.execute("SELECT reviewer_cli, disposition, draft_digest FROM chat_reply_reviews WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        reps = conn.execute("SELECT turn_ordinal, writer_cli, final_draft_digest, body, attribution FROM consolidated_chat_replies WHERE project_id = ? ORDER BY turn_ordinal;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()

        assert len(turns) == 1 and turns[0][:3] == (0, "hermes", "COMPLETED"), f"Turn 0 state mismatch: {turns}"
        assert len(resps) == 3 and all(r[1] == "ACCEPTED" for r in resps), f"Expected 3 ACCEPTED responses: {resps}"
        assert len(revs) == 2 and all(r[1] == "APPROVED" for r in revs), f"Expected 2 APPROVED reviews: {revs}"
        assert len(reps) == 1 and reps[0][1] == "hermes" and all(r[2] == reps[0][2] for r in revs), f"Digest/writer mismatch: {reps}"

        time.sleep(0.8)
        obs_rep0 = H.observe_by_name(win3, "Mayasaba · Three-Perspective Reply", retries=8)
        assert obs_rep0.is_found, "Consolidated reply card header missing in UI timeline"
        # Expand Show details on Turn 0 reply card
        obs_details_btn = H.observe_by_name(win3, "Show reply details", retries=6)
        assert obs_details_btn.is_found, "Show reply details toggle missing on AgentReply card"
        btn_rect = obs_details_btn.element.rectangle()
        w_rect3 = H.safe_window_rect(win3)
        P4A.log(f"DEBUG Show reply details rect={btn_rect}, win3={w_rect3}, visible={obs_details_btn.element.is_visible()}, enabled={obs_details_btn.element.is_enabled()}", ctx=ctx)
        # Click Show reply details cleanly after establishing foreground
        H.establish_foreground(win3)
        P4A.invoke_control(obs_details_btn.element)
        time.sleep(0.8)
        obs_hide_btn = H.observe_by_name(win3, "Hide reply details", retries=5)
        all_t = find_all_texts(win3)
        P4A.log(f"DEBUG Hide btn found={obs_hide_btn.is_found}; matching details texts={[x for x in all_t if 'Hide' in x or 'Independent' in x or 'Turn 0' in x]}", ctx=ctx)
        assert any("Turn 0 · Writer: Hermes Agent CLI" in x for x in all_t), "Attribution 'Turn 0 · Writer: Hermes Agent CLI' missing"
        assert obs_hide_btn.is_found or any("Hide reply details" in x or "Hide details" in x for x in all_t), "Show details button did not toggle to Hide state"
        assert any("Three Independent Responses" in x for x in all_t), "Expanded details must show Three Independent Responses section"

        s4 = P4A.capture_screenshot(win3, "04_e2e_turn0_hermes_writer_details.png", "Turn 0 finalized by Hermes writer with Show details expanded", ctx=ctx)
        screenshots.append(s4)

        # Turn 1 -> Kilo Code rotating writer
        msg_t1 = "Second message verifying rotating writer"
        type_composer_text(win3, hwnd3, msg_t1)
        P4A.invoke_control(H.observe_by_aid(win3, "SendButton", retries=5).element)

        deadline = time.time() + 20.0
        while time.time() < deadline:
            conn = sqlite3.connect(store3)
            cnt = conn.execute("SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
            conn.close()
            if cnt >= 2:
                break
            time.sleep(0.3)

        conn = sqlite3.connect(store3)
        reps2 = conn.execute("SELECT turn_ordinal, writer_cli, body FROM consolidated_chat_replies WHERE project_id = ? ORDER BY turn_ordinal;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert len(reps2) == 2 and reps2[1][0] == 1 and reps2[1][1] == "kilo-code", f"Turn 1 writer rotation failed: {reps2}"
        time.sleep(0.8)
        all_t2 = find_all_texts(win3)
        assert any("Turn 1 · Writer: Kilo Code CLI" in x for x in all_t2), "UI missing Turn 1 Kilo Code writer attribution"

        s5 = P4A.capture_screenshot(win3, "05_e2e_turn1_kilo_writer.png", "Turn 1 finalized by Kilo Code rotating writer", ctx=ctx)
        screenshots.append(s5)

        # Turn 2 -> In-flight hang cancelled immediately by Stop
        msg_t2 = "Verify immediate Stop TRIGGER_HANG cancellation"
        type_composer_text(win3, hwnd3, msg_t2)
        P4A.invoke_control(H.observe_by_aid(win3, "SendButton", retries=5).element)
        time.sleep(1.0)  # Let Turn 2 spawn child mock_cli sleeping 60s

        stop_btn3 = H.observe_by_aid(win3, "StopButton", retries=5).element
        t_stop0 = time.time()
        P4A.invoke_control(stop_btn3)
        sat_stop, stop_texts, _ = H.wait_for_notice(
            win3,
            lambda t: any("stop" in s.lower() and ("cancelled" in s.lower() or "held" in s.lower() or "halted" in s.lower() or "stopped" in s.lower()) for s in t),
            timeout=6.0,
        )
        stop_elapsed = time.time() - t_stop0
        assert sat_stop, f"Expected Stop cancellation notice promptly, got {stop_texts}"
        time.sleep(0.6)

        conn = sqlite3.connect(store3)
        turn2_row = conn.execute("SELECT chat_turns.state, agent_sessions.stop_hold FROM chat_turns JOIN agent_sessions ON chat_turns.project_id = agent_sessions.project_id WHERE chat_turns.project_id = ? AND chat_turns.turn_ordinal = 2 LIMIT 1;", (BETA_PROJECT_ID,)).fetchone()
        rep_cnt = conn.execute("SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchone()[0]
        conn.close()
        assert turn2_row is not None and turn2_row[0] == "STOPPED" and turn2_row[1] == 1, f"Expected Turn 2 STOPPED with stop_hold=1, got {turn2_row}"
        assert rep_cnt == 2, f"Cancelled turn must NOT produce consolidated reply (expected 2, got {rep_cnt})"

        s6 = P4A.capture_screenshot(win3, "06_e2e_stop_cancelled_hang.png", "In-flight Turn 2 halted immediately by explicit Stop", ctx=ctx)
        screenshots.append(s6)
    finally:
        kill_proc(proc3)
        time.sleep(0.8)

    # Restart verification on same store3
    proc4 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env3)
    try:
        win4 = wait_for_window(proc4)
        P4A.invoke_control(H.observe_by_name(win4, "Open project beta", retries=12).element)
        time.sleep(2.0)

        all_t4 = find_all_texts(win4)
        assert any("STOPPED" in x for x in all_t4), "Turn 2 STOPPED state missing after restart"
        assert any("explicit start required" in x.lower() for x in all_t4), "Restart must require fresh explicit Start rather than auto-resuming"
        assert any("Turn 1 · Writer: Kilo Code CLI" in x for x in all_t4), "Turn 1 reply missing after restart"
        if not any("Turn 0 · Writer: Hermes Agent CLI" in x for x in all_t4):
            obs_sc4 = H.observe_by_aid(win4, "HistoryScroller", retries=4)
            if obs_sc4.is_found:
                try:
                    obs_sc4.element.set_focus()
                    time.sleep(0.1)
                    H.send_key_to_window(win4.handle, 0x24) # VK_HOME
                    time.sleep(0.5)
                    all_t4 = find_all_texts(win4)
                except Exception:
                    pass
        assert any("Turn 0 · Writer: Hermes Agent CLI" in x for x in all_t4), "Turn 0 reply missing after restart"

        conn = sqlite3.connect(store3)
        sess_after_launch = conn.execute("SELECT state FROM agent_sessions WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert all(s[0] != "IDLE" and s[0] != "BUSY" for s in sess_after_launch), f"Prior-run active sessions must be reconciled on launch: {sess_after_launch}"

        s7 = P4A.capture_screenshot(win4, "07_e2e_restart_restored_history.png", "Restart restores 2 consolidated replies + Turn 2 STOPPED, holds for explicit Start", ctx=ctx)
        screenshots.append(s7)
        record(
            "controlled_cli_e2e_conversation_stop_restart",
            "PASS",
            f"Full UI+DB flow: Start -> Turn 0 (hermes) + Show details -> Turn 1 (kilo-code) -> Turn 2 Stop cancel ({stop_elapsed:.2f}s) -> Restart reconciliation."
        )
    finally:
        kill_proc(proc4)

    prod_hash_after = P4A.sha256_of(PROD_DB_PATH) if os.path.exists(PROD_DB_PATH) else "ABSENT"
    assert prod_hash_before == prod_hash_after, f"Production DB hash changed! {prod_hash_before} -> {prod_hash_after}"
    P4A.log(f"Prod DB SHA-256 after (unchanged): {prod_hash_after}", ctx=ctx)

    manifest = {
        "exe_sha256": exe_sha,
        "xbf_sha256": xbf_sha,
        "prod_db_sha256": prod_hash_after,
        "results": results,
        "screenshots": screenshots,
    }
    with open(ctx.manifest_file, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    return 0


def main():
    ctx = TurnEvidenceContext()
    ctx.acquire_lock()
    try:
        return run_suite(ctx)
    finally:
        ctx.release_lock()


if __name__ == "__main__":
    sys.exit(main())
