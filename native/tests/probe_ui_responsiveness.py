#!/usr/bin/env python3
"""Probe: does the WinUI UI thread ever block on a contended database?

The invariant under test is AGENTS.md section 11: *"The UI thread must never
block on a contended database. Storage work runs on the serial background lane
and the UI thread only awaits its completion. A store wait must be bounded
(sqlite3_busy_timeout is 5 s here) and a wait that exhausts its bound must
surface a truthful error rather than hang."*

Where that lives in the product:

  * Every storage call in MainWindow.xaml.cpp is inside a
    ``co_await selectorQueue_.Background()`` lambda. The draft path is
    ``MainWindow::SaveProjectDraftAsync`` (MainWindow.xaml.cpp:3388-3401): the
    UI thread awaits the serial background lane, and a failure is surfaced as
    ``ShowNotice(L"Draft not confirmed saved: " + error)`` at :3400.
  * ``Storage::SaveDraft`` (Storage.cpp:7149) takes the store mutex and runs
    ``UPDATE projects SET draft=...``.
  * The store's wait is bounded: ``sqlite3_busy_timeout(db_, 5000)`` at
    Storage.cpp:3678, and an exhausted wait throws through ``Check``.

What this probe measures, and why each measurement is shaped the way it is:

  1. **Baseline pump latency.** ``SendMessageTimeoutW(WM_NULL,
     SMTO_ABORTIFHUNG)`` against the main window, sampled at a fixed cadence
     while the application is idle. This is the only latency probe used. A UIA
     descendant walk is *not* a latency probe: it is cross-process COM
     enumeration whose cost grows with the tree, so a slow walk and a blocked
     pump produce the same number (AGENTS.md section 13). UIA is used here only
     to identify controls and read text.

  2. **Contended store.** An external connection holds an EXCLUSIVE write
     transaction (``BEGIN IMMEDIATE`` + a no-op UPDATE) on the isolated store
     copy while a UI action that needs the store is driven (typing into the
     composer starts the 450 ms draft debounce, whose save is a write). The
     pump is sampled concurrently. Lock-taken, action-sent and lock-released
     markers share one time origin with the samples, so a delay can be
     correlated rather than assumed.

  3. **Discrimination control.** The same probe is run while the window's
     owning thread (resolved with ``GetWindowThreadProcessId`` from the window
     handle -- never assumed to be the pid we launched) is suspended. The probe
     must report a timeout there and must recover on resume. Without this
     control a "responsive" reading proves nothing: a probe that cannot fail
     cannot pass.

  4. **Bounded wait.** Two legs: (A) the external lock is held for less than
     the 5 s busy timeout and released -- the action must complete afterwards;
     (B) it is held beyond the timeout -- the application must surface a
     precise error within the documented bound, not hang, and must recover
     afterwards.

Everything runs against a fresh copy of the seeded store fixture. The
production store is never opened. The application is killed at the end.

Run with the base interpreter (pywinauto lives there, not in the managed venv):

    C:\\Python314\\python.exe native\\tests\\probe_ui_responsiveness.py ^
        --evidence-dir native\\tests\\evidence\\ui-responsiveness-<label>

Optional: --exe, --store (destination copy), --fixture (source fixture),
--window-wait, --hold-a, --hold-b. Exit code 0 means every verdict was PASS;
1 means a FAIL or a non-discriminating control (the evidence JSON always says
which).
"""

import argparse
import ctypes
import hashlib
import json
import msvcrt
import os
import shutil
import sqlite3
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from datetime import datetime

DEFAULT_EXE = r"C:\Users\pavan\PROJECTS\Mayasaba-App\native\Mayasaba\bin\x64\Release\Mayasaba.exe"
DEFAULT_FIXTURE = r"C:\Users\pavan\PROJECTS\_ui-verify\multi_test\store.db.fixture-backup"

# One probe cadence and one timeout for the whole run. The timeout is what turns
# "the pump did not answer" into a bounded observation instead of a hang.
PROBE_TIMEOUT_MS = 1000
SAMPLE_INTERVAL_S = 0.05
BASELINE_SECONDS = 3.0

# Control: settle briefly after suspending, then probe with its own (longer)
# timeout. The probe itself takes the full timeout while the thread is
# suspended, so the suspension lasts about 1.7 s and several sampler ticks land
# inside it.
CONTROL_SETTLE_S = 0.2
CONTROL_TIMEOUT_MS = 1500

# Leg A holds less than the application's busy timeout, so the write is still
# waiting when the lock is released and must then complete.
# Leg B holds longer than it, so the wait must exhaust and surface an error.
APP_BUSY_TIMEOUT_MS = 5000
# The draft debounce is 450 ms (MainWindow.xaml.cpp:237) and the notice is read
# through UIA, so the documented bound for surfacing the error is the busy
# timeout plus the debounce plus a margin for the UIA observation lag.
DRAFT_DEBOUNCE_S = 0.45
ERROR_OBSERVATION_MARGIN_S = 1.5
HOLD_A_S = 2.0
HOLD_B_S = 7.5
COMPLETION_TIMEOUT_S = 10.0
RECOVERY_TIMEOUT_S = 10.0

DRAFT_ERROR_PREFIX = "Draft not confirmed saved"

# Shared time origin for pump samples and markers. Set once, right before the
# baseline, so a sample and a marker can be compared without a skew term.
RUN_T0 = 0.0
SAMPLES = []   # [offset_s, answered, elapsed_s, detail]
MARKERS = []   # [offset_s, kind, detail]
LOG_HANDLE = None


def log(message):
    line = f"[{datetime.now().strftime('%H:%M:%S')}] {message}"
    print(line, flush=True)
    if LOG_HANDLE is not None:
        LOG_HANDLE.write(line + "\n")
        LOG_HANDLE.flush()


def now_offset():
    return time.perf_counter() - RUN_T0


def mark(kind, detail=""):
    offset = now_offset()
    MARKERS.append((offset, kind, detail))
    log(f"  [mark t+{offset:.3f}s] {kind}" + (f" ({detail})" if detail else ""))


def poll_until(fn, timeout, interval=0.1, label=""):
    """Poll `fn` until it returns a truthy value or the deadline expires.

    A single sample after a fixed sleep turns a slow-but-correct transition
    into a failure of the product; the bound still expires so a genuine hang
    still fails.
    """
    deadline = time.perf_counter() + timeout
    last = None
    while True:
        try:
            last = fn()
        except Exception:
            last = None
        if last:
            return last
        if time.perf_counter() >= deadline:
            if label:
                log(f"  poll_until({label}) expired after {timeout:.1f}s")
            return last
        time.sleep(interval)


# ---------------------------------------------------------------------------
# Win32
# ---------------------------------------------------------------------------

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
ole32 = ctypes.WinDLL("ole32", use_last_error=True)

user32.SendMessageTimeoutW.argtypes = [
    wintypes.HWND, wintypes.UINT, ctypes.c_size_t, ctypes.c_ssize_t,
    wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t)]
user32.SendMessageTimeoutW.restype = ctypes.c_size_t
user32.IsWindow.argtypes = [wintypes.HWND]
user32.IsWindow.restype = wintypes.BOOL
user32.IsHungAppWindow.argtypes = [wintypes.HWND]
user32.IsHungAppWindow.restype = wintypes.BOOL
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD
user32.GetForegroundWindow.restype = wintypes.HWND
kernel32.OpenThread.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
kernel32.OpenThread.restype = wintypes.HANDLE
kernel32.SuspendThread.argtypes = [wintypes.HANDLE]
kernel32.SuspendThread.restype = wintypes.DWORD
kernel32.ResumeThread.argtypes = [wintypes.HANDLE]
kernel32.ResumeThread.restype = wintypes.DWORD
kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
kernel32.CloseHandle.restype = wintypes.BOOL

THREAD_SUSPEND_RESUME = 0x0002
SMTO_ABORTIFHUNG = 0x0002
WM_NULL = 0x0000


def ui_thread_latency(hwnd, timeout_ms=PROBE_TIMEOUT_MS):
    """How long the UI thread takes to answer the message pump.

    Returns (answered, seconds, detail_string). A zero return from
    SendMessageTimeoutW is not by itself a block: it also fails instantly for a
    window that no longer exists, so the window is checked first and a vanished
    window is reported as such rather than counted against the pump.
    """
    if not hwnd:
        return False, 0.0, "no window handle"
    try:
        if not user32.IsWindow(hwnd):
            return False, 0.0, "window_destroyed"
    except Exception as exc:
        return False, 0.0, f"raised {type(exc).__name__}: {exc}"
    result = ctypes.c_size_t()
    started = time.perf_counter()
    try:
        ok = user32.SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG,
                                        timeout_ms, ctypes.byref(result))
    except Exception as exc:
        return False, time.perf_counter() - started, f"raised {type(exc).__name__}: {exc}"
    elapsed = time.perf_counter() - started
    try:
        detail = f"IsHungAppWindow={bool(user32.IsHungAppWindow(hwnd))}"
    except Exception:
        detail = ""
    return bool(ok), elapsed, detail


class PumpSampler(threading.Thread):
    """Samples the application's pump on a fixed cadence until stopped."""

    def __init__(self, hwnd, interval_s=SAMPLE_INTERVAL_S, timeout_ms=PROBE_TIMEOUT_MS):
        super().__init__(name="pump-sampler", daemon=True)
        self.hwnd = hwnd
        self.interval_s = interval_s
        self.timeout_ms = timeout_ms
        self.samples = []
        self._stop = threading.Event()

    def run(self):
        while not self._stop.is_set():
            offset = now_offset()
            answered, elapsed, detail = ui_thread_latency(self.hwnd, self.timeout_ms)
            self.samples.append((offset, answered, elapsed, detail))
            self._stop.wait(self.interval_s)

    def stop(self):
        self._stop.set()
        self.join(timeout=self.timeout_ms / 1000.0 + 2.0)
        return self.samples


def summarize(samples, start=None, end=None):
    """Distribution over the samples inside a marked window (or all of them)."""
    inside = [s for s in samples
              if (start is None or s[0] >= start) and (end is None or s[0] <= end)]
    if not inside:
        return {"count": 0, "answered": 0, "unanswered": 0,
                "p50_ms": None, "p95_ms": None, "p99_ms": None, "max_ms": None,
                "max_offset_s": None, "unanswered_offsets_s": [],
                "note": "no pump samples fell inside the window"}
    elapsed = sorted(s[2] for s in inside)

    def pct(p):
        index = min(len(elapsed) - 1, max(0, int(round(p * (len(elapsed) - 1)))))
        return elapsed[index]

    slowest = max(inside, key=lambda s: s[2])
    unanswered = [s for s in inside if not s[1]]
    return {
        "count": len(inside),
        "answered": sum(1 for s in inside if s[1]),
        "unanswered": len(unanswered),
        "p50_ms": round(pct(0.50) * 1000.0, 3),
        "p95_ms": round(pct(0.95) * 1000.0, 3),
        "p99_ms": round(pct(0.99) * 1000.0, 3),
        "max_ms": round(slowest[2] * 1000.0, 3),
        "max_offset_s": round(slowest[0], 3),
        "unanswered_offsets_s": [round(s[0], 3) for s in unanswered[:10]],
        "window_s": [round(start, 3) if start is not None else None,
                     round(end, 3) if end is not None else None],
    }


def summarize_text(summary):
    if not summary.get("count"):
        return "no samples"
    return (f"{summary['count']} samples, {summary['answered']} answered, "
            f"p50 {summary['p50_ms']:.2f} ms, p95 {summary['p95_ms']:.2f} ms, "
            f"p99 {summary['p99_ms']:.2f} ms, max {summary['max_ms']:.2f} ms "
            f"at t+{summary['max_offset_s']:.3f}s, "
            f"unanswered {summary['unanswered']}"
            + (f" at {summary['unanswered_offsets_s']}" if summary["unanswered"] else ""))


# ---------------------------------------------------------------------------
# Files and evidence identity
# ---------------------------------------------------------------------------

def sha256_of(path):
    try:
        with open(path, "rb") as handle:
            digest = hashlib.sha256()
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError as exc:
        return f"UNAVAILABLE ({exc})"


def source_commit(bin_dir):
    try:
        repo = os.path.abspath(os.path.join(bin_dir, "..", "..", "..", "..", ".."))
        out = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                             capture_output=True, text=True, timeout=10)
        return out.stdout.strip() or "UNAVAILABLE"
    except Exception as exc:
        return f"UNAVAILABLE ({exc})"


def record_artifact_identity(exe, store, fixture, evidence_dir):
    """Tie every result to the exact binaries that produced it.

    The executable and the compiled XAML are both hashed: a XAML-only change
    rebuilds the XBF without relinking the executable, so the executable hash
    alone does not identify the UI that was tested.
    """
    bin_dir = os.path.dirname(exe)
    identity = {
        "executable": exe,
        "executable_sha256": sha256_of(exe),
        "compiled_xaml": os.path.join(bin_dir, "MainWindow.xbf"),
        "compiled_xaml_sha256": sha256_of(os.path.join(bin_dir, "MainWindow.xbf")),
        "source_commit": source_commit(bin_dir),
        "store": store,
        "fixture": fixture,
        "recorded_at": datetime.now().strftime("%Y-%m-%dT%H:%M:%S"),
    }
    log(f"Executable SHA-256:     {identity['executable_sha256']}")
    log(f"MainWindow.xbf SHA-256: {identity['compiled_xaml_sha256']}")
    log(f"Source commit (HEAD):   {identity['source_commit']}")
    with open(os.path.join(evidence_dir, "artifact-identity.json"), "w", encoding="utf-8") as handle:
        json.dump(identity, handle, indent=2)
    return identity


def prepare_store(fixture, store):
    """Copy the fixture to an isolated store path. The fixture is never mutated."""
    fixture = os.path.abspath(fixture)
    store = os.path.abspath(store)
    if not os.path.isfile(fixture):
        raise RuntimeError(f"fixture store not found: {fixture}")
    if os.path.normcase(fixture) == os.path.normcase(store):
        raise RuntimeError("--store must be a copy, not the fixture itself")
    production = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Mayasaba", "mayasaba.db")
    if os.path.normcase(store) == os.path.normcase(os.path.abspath(production)):
        raise RuntimeError("refusing to run against the production store")
    os.makedirs(os.path.dirname(store), exist_ok=True)
    # A copied main file with a stale -wal/-shm sibling is a different database
    # than the one the fixture represents.
    for suffix in ("-wal", "-shm"):
        sibling = store + suffix
        if os.path.exists(sibling):
            os.remove(sibling)
    shutil.copyfile(fixture, store)
    log(f"Store copy: {store} (from {fixture})")
    return store


def acquire_store_lock(store_path):
    """Exclusive sidecar lock, the same convention as the acceptance harness.

    A second run against the same store would interleave its writes with this
    one's evidence. The lock is a sidecar file, never a byte range inside the
    database, so it cannot contend with the application's own writers.
    """
    lock_path = os.path.abspath(store_path) + ".harness.lock"
    handle = open(lock_path, "a+b")
    try:
        handle.seek(0, os.SEEK_END)
        if handle.tell() == 0:
            handle.write(b"\0")
            handle.flush()
        handle.seek(0)
        msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
    except OSError:
        handle.close()
        raise RuntimeError(f"another run holds the store lock {lock_path}")
    log(f"Store lock acquired: {lock_path}")
    return handle


def kill_stale_instances():
    """A leftover Mayasaba.exe would take the single-instance lock and hand our
    arguments to a window bound to a different store. Kill it before launching."""
    def listing():
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq Mayasaba.exe", "/NH"],
                             capture_output=True, timeout=20)
        return b"Mayasaba.exe" in (out.stdout or b"")

    if not listing():
        log("No stale Mayasaba.exe instance.")
        return False
    log("Stale Mayasaba.exe found; killing it before the run.")
    subprocess.run(["taskkill", "/F", "/IM", "Mayasaba.exe"],
                   capture_output=True, timeout=20)
    deadline = time.perf_counter() + 10.0
    while time.perf_counter() < deadline and listing():
        time.sleep(0.2)
    remaining = listing()
    log(f"Stale instance killed: {not remaining}")
    return True


# ---------------------------------------------------------------------------
# Store helpers (external connections; never the application's own connection)
# ---------------------------------------------------------------------------

def alpha_project_id(store):
    conn = sqlite3.connect(store, timeout=5.0)
    try:
        row = conn.execute("SELECT id FROM projects WHERE display_name='alpha'").fetchone()
    finally:
        conn.close()
    if not row:
        raise RuntimeError("the fixture store has no project named 'alpha'")
    return row[0]


def read_draft(store, project_id):
    conn = sqlite3.connect(store, timeout=2.0)
    try:
        row = conn.execute("SELECT draft FROM projects WHERE id=?", (project_id,)).fetchone()
    finally:
        conn.close()
    return row[0] if row else None


def take_external_write_lock(store, project_id):
    """Hold an EXCLUSIVE (writer) transaction from an external connection.

    In WAL mode a writer blocks other writers but not readers, so this is
    exactly the contention the invariant is about: the application's own write
    must wait, and the question is whether the UI thread waits with it.
    """
    conn = sqlite3.connect(store, timeout=15.0, isolation_level=None)
    conn.execute("PRAGMA busy_timeout=15000")
    conn.execute("BEGIN IMMEDIATE")
    conn.execute("UPDATE projects SET draft=draft WHERE id=?", (project_id,))
    return conn


def release_external_write_lock(conn):
    if conn is None:
        return
    try:
        conn.execute("ROLLBACK")
    finally:
        conn.close()


def lock_is_exclusive(store):
    """Prove a second writer is refused while the lock is held."""
    conn = sqlite3.connect(store, timeout=0.2, isolation_level=None)
    try:
        conn.execute("PRAGMA busy_timeout=200")
        conn.execute("UPDATE projects SET draft=draft WHERE 1")
        conn.execute("ROLLBACK")
        return False, "a second writer acquired the lock"
    except sqlite3.OperationalError as exc:
        return True, str(exc)
    finally:
        conn.close()


def measure_external_busy_timeout(store, busy_timeout_ms=APP_BUSY_TIMEOUT_MS):
    """How long SQLite itself makes a second writer wait for the held lock.

    This is the baseline for interpreting the application's error time: it is
    the same SQLite busy-handler behaviour, measured without the application in
    the loop. A caller holding the external transaction invokes this.
    """
    conn = sqlite3.connect(store, timeout=15.0, isolation_level=None)
    try:
        conn.execute(f"PRAGMA busy_timeout={busy_timeout_ms}")
        started = time.perf_counter()
        try:
            conn.execute("UPDATE projects SET draft=draft WHERE 1")
            outcome = "acquired (unexpected: the lock was not exclusive)"
            conn.execute("ROLLBACK")
        except sqlite3.OperationalError as exc:
            outcome = str(exc)
        elapsed = time.perf_counter() - started
        return round(elapsed, 3), outcome
    finally:
        conn.close()


# ---------------------------------------------------------------------------
# UIA (control identification only -- never a latency source)
# ---------------------------------------------------------------------------

def find_by_aid(parent, aid, retries=3, retry_delay=0.15):
    for attempt in range(max(1, retries)):
        try:
            for d in parent.descendants():
                try:
                    if d.element_info.automation_id == aid:
                        return d
                except Exception:
                    continue
        except Exception:
            pass
        if attempt < retries - 1:
            time.sleep(retry_delay)
    return None


def find_by_name(parent, name, retries=3, retry_delay=0.15):
    for attempt in range(max(1, retries)):
        try:
            for d in parent.descendants():
                try:
                    if d.window_text() == name or d.element_info.name == name:
                        return d
                except Exception:
                    continue
        except Exception:
            pass
        if attempt < retries - 1:
            time.sleep(retry_delay)
    return None


def notice_texts(win):
    """Descendant texts of the Notice InfoBar, or [] when it is absent."""
    notice = find_by_aid(win, "Notice")
    if notice is None:
        return []
    try:
        return [d.window_text() for d in notice.descendants() if d.window_text()]
    except Exception:
        return []


def wait_for_window(pid, timeout):
    from pywinauto import Desktop
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        try:
            for win in Desktop(backend="uia").windows(process=pid):
                text = win.window_text() or ""
                if "Mayasaba" in text or "Engineering Control Room" in text:
                    return win
        except Exception:
            pass
        time.sleep(0.5)
    return None


def open_alpha_project(win, timeout=40.0):
    """Reach bound-project Chat for alpha, the fixture's seeded project."""
    button = poll_until(lambda: find_by_name(win, "Open project alpha"),
                        timeout=15.0, interval=0.3, label="Open project alpha")
    if button is None:
        # The three-screen contract can present the first-run Welcome screen
        # first; Next is the documented transition to the folder screen. This
        # branch is recorded rather than assumed.
        nxt = find_by_aid(win, "NextButton")
        if nxt is not None:
            log("Welcome screen detected; invoking Next.")
            try:
                nxt.iface_invoke.Invoke()
            except Exception:
                nxt.invoke()
            button = poll_until(lambda: find_by_name(win, "Open project alpha"),
                                timeout=timeout - 15.0, interval=0.3,
                                label="Open project alpha after Next")
    if button is None:
        raise RuntimeError("'Open project alpha' was not found on the project selector")
    try:
        button.iface_invoke.Invoke()
    except Exception:
        button.invoke()
    composer = poll_until(lambda: find_by_aid(win, "ComposerBox"),
                          timeout=timeout, interval=0.3, label="ComposerBox")
    if composer is None:
        raise RuntimeError("Chat did not open: ComposerBox not found after selecting alpha")
    return composer


def set_composer_text(win, text):
    box = poll_until(lambda: find_by_aid(win, "ComposerBox"), timeout=5.0,
                     interval=0.1, label="ComposerBox")
    if box is None:
        raise RuntimeError("ComposerBox not found")
    box.set_edit_text(text)


# ---------------------------------------------------------------------------
# Measurement phases
# ---------------------------------------------------------------------------

def run_baseline(hwnd):
    log("Baseline: sampling the idle pump.")
    sampler = PumpSampler(hwnd)
    sampler.start()
    time.sleep(BASELINE_SECONDS)
    samples = sampler.stop()
    SAMPLES.extend(samples)
    summary = summarize(samples)
    log(f"Baseline: {summarize_text(summary)}")
    responsive = summary["unanswered"] == 0 and summary["p95_ms"] is not None \
        and summary["p95_ms"] < 250.0
    verdict = "PASS" if responsive else ("INCONCLUSIVE" if summary["unanswered"] else "FAIL")
    return {
        "summary": summary,
        "text": summarize_text(summary),
        "verdict": verdict,
        "reason": ("every probe answered and p95 stayed under 250 ms"
                   if verdict == "PASS" else
                   "samples went unanswered with no contention present"
                   if verdict == "INCONCLUSIVE" else
                   "p95 exceeded 250 ms on an idle application"),
    }


def run_control(win, hwnd):
    """Discrimination control: suspend the window's owning thread, probe, resume.

    The thread is resolved from the window handle with GetWindowThreadProcessId;
    it is not assumed to be the pid we launched, which for a hosted window can be
    a different process entirely.
    """
    log("Control: suspending the window's owning thread to prove the probe discriminates.")
    owner_pid = wintypes.DWORD()
    tid = user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner_pid))
    record = {
        "window_thread_id": int(tid),
        "window_owner_pid": int(owner_pid.value),
        "suspend_count_before": None,
        "resume_previous_count": None,
        "suspend_error": None,
        "probe_during_suspend": None,
        "probe_after_resume": None,
        "recovered": False,
        "recovery_s": None,
    }
    if not tid:
        record["verdict"] = "INCONCLUSIVE"
        record["reason"] = "GetWindowThreadProcessId returned no thread"
        return record
    sampler = PumpSampler(hwnd)
    sampler.start()
    thread_handle = kernel32.OpenThread(THREAD_SUSPEND_RESUME, False, tid)
    if not thread_handle:
        sampler.stop()
        record["verdict"] = "INCONCLUSIVE"
        record["reason"] = f"OpenThread failed (error {ctypes.get_last_error()})"
        return record
    try:
        mark("control.suspend_begin")
        before = kernel32.SuspendThread(thread_handle)
        record["suspend_count_before"] = int(before)
        if before == 0xFFFFFFFF:
            record["suspend_error"] = f"SuspendThread failed (error {ctypes.get_last_error()})"
        time.sleep(CONTROL_SETTLE_S)
        during = ui_thread_latency(hwnd, timeout_ms=CONTROL_TIMEOUT_MS)
        record["probe_during_suspend"] = {
            "answered": bool(during[0]),
            "elapsed_ms": round(during[1] * 1000.0, 3),
            "detail": during[2],
        }
        mark("control.suspend_end", f"probe answered={during[0]} elapsed={during[1] * 1000:.1f} ms")
        prev = kernel32.ResumeThread(thread_handle)
        record["resume_previous_count"] = int(prev)
    finally:
        kernel32.CloseHandle(thread_handle)
    mark("control.resume")
    started = time.perf_counter()
    after = (False, 0.0, "")
    while time.perf_counter() - started < 5.0:
        after = ui_thread_latency(hwnd, timeout_ms=CONTROL_TIMEOUT_MS)
        if after[0]:
            break
        time.sleep(0.05)
    record["recovered"] = bool(after[0])
    record["recovery_s"] = round(time.perf_counter() - started, 3)
    record["probe_after_resume"] = {
        "answered": bool(after[0]),
        "elapsed_ms": round(after[1] * 1000.0, 3),
        "detail": after[2],
    }
    time.sleep(0.3)
    samples = sampler.stop()
    SAMPLES.extend(samples)
    # Summarize just the suspension window from the markers themselves. The
    # window starts slightly BEFORE suspend_begin: the sample that proves the
    # block is the one already in flight when the thread is suspended, and it
    # carries the offset at which it started, which can precede the marker by
    # a few milliseconds. Starting the window exactly at the marker excluded
    # exactly that sample on the first run.
    suspend_begin = next((m[0] for m in reversed(MARKERS) if m[1] == "control.suspend_begin"), None)
    resume_at = next((m[0] for m in reversed(MARKERS) if m[1] == "control.resume"), None)
    window_start = suspend_begin - 0.2 if suspend_begin is not None else None
    suspended_window = summarize(samples, window_start, resume_at)
    after_window = summarize(samples, resume_at, resume_at + 1.0 if resume_at else None)
    # The in-flight sample must have exhausted the sampler's own timeout inside
    # the suspension: that is a block measured by the same instrument the rest
    # of the probe uses, not only by the one-off probe above.
    blocked_samples = [s for s in samples
                        if window_start is not None and resume_at is not None
                        and window_start <= s[0] <= resume_at
                        and not s[1] and s[2] >= 0.9 * PROBE_TIMEOUT_MS / 1000.0]
    record["blocked_samples_in_suspension"] = len(blocked_samples)
    record["suspended_window"] = suspended_window
    record["after_resume_window"] = after_window
    record["suspended_window_text"] = summarize_text(suspended_window)
    record["after_resume_window_text"] = summarize_text(after_window)
    discriminative = (
        record["suspend_error"] is None
        and record["probe_during_suspend"] is not None
        and not record["probe_during_suspend"]["answered"]
        and record["probe_during_suspend"]["elapsed_ms"] >= 0.9 * CONTROL_TIMEOUT_MS
        and len(blocked_samples) >= 1
        and record["recovered"]
        and after_window["answered"] >= 1
    )
    record["verdict"] = "PASS" if discriminative else "FAIL"
    record["reason"] = (
        f"probe timed out ({record['probe_during_suspend']['elapsed_ms'] if record['probe_during_suspend'] else 'n/a'} ms) "
        f"while thread {record['window_thread_id']} was suspended and answered again "
        f"{record['recovery_s']} s after resume"
        if discriminative else
        "the probe did NOT distinguish a suspended UI thread from a responsive one; "
        "its responsive readings prove nothing"
    )
    log(f"Control: {record['verdict']} -- {record['reason']}")
    return record


class NoticeWatcher(threading.Thread):
    """Watches the Notice InfoBar for a new error text while the main thread
    holds the store lock.

    It runs on its own thread with its own COM apartment and its own pywinauto
    objects. The Notice element is resolved once before the measurement window
    (a full-tree walk is expensive and would pollute the pump samples); only
    its small subtree is read per poll, and it is re-resolved on failure.
    """

    def __init__(self, pid, hwnd, baseline_texts, needle, timeout_s):
        super().__init__(name="notice-watcher", daemon=True)
        self.pid = pid
        self.hwnd = hwnd
        self.baseline_texts = set(baseline_texts)
        self.needle = needle
        self.timeout_s = timeout_s
        self.offset = None
        self.texts = []
        self.error = None
        self.polls = []
        self.ready = threading.Event()
        self._win = None
        self._notice = None
        self._stop = threading.Event()

    def run(self):
        try:
            ole32.CoInitializeEx(None, 2)  # COINIT_APARTMENTTHREADED
        except Exception:
            pass
        try:
            # Pre-warm outside the measurement window. The first UIA call from
            # a fresh thread is a cold cross-process enumeration and can take
            # seconds (measured: 9.28 s once); doing it while the store lock is
            # held would make a slow walk look like a late application error.
            self._window()
            if self._win is not None:
                self._notice = find_by_aid(self._win, "Notice")
            self.ready.set()
            deadline = time.perf_counter() + self.timeout_s
            while not self._stop.is_set() and time.perf_counter() < deadline:
                try:
                    poll_started = time.perf_counter()
                    texts = self._texts()
                    read_ms = (time.perf_counter() - poll_started) * 1000.0
                    if len(self.polls) < 200:
                        self.polls.append({
                            "offset_s": round(now_offset(), 3),
                            "read_ms": round(read_ms, 2),
                            "notice_found": self._notice is not None,
                            "text_count": len(texts),
                        })
                    fresh = [t for t in texts if t not in self.baseline_texts]
                    if any(self.needle in t for t in fresh):
                        self.texts = texts
                        self.offset = now_offset()
                        return
                except Exception as exc:
                    self.error = f"{type(exc).__name__}: {exc}"
                self._stop.wait(0.2)
        finally:
            try:
                ole32.CoUninitialize()
            except Exception:
                pass

    def _window(self):
        # Resolved once, retried while it is still None; the window handle does
        # not change for the life of the run.
        if self._win is None:
            from pywinauto import Desktop
            for w in Desktop(backend="uia").windows(process=self.pid):
                if w.handle == self.hwnd:
                    self._win = w
                    break
        return self._win

    def _texts(self):
        # The Notice element is resolved once (a full-tree walk per poll would
        # pollute the pump samples this leg is measuring) and only its small
        # subtree is read afterwards. A stale reference is re-resolved once.
        win = self._window()
        if win is None:
            return []
        if self._notice is None:
            self._notice = find_by_aid(win, "Notice")
            if self._notice is None:
                return []
        try:
            return [d.window_text() for d in self._notice.descendants() if d.window_text()]
        except Exception:
            self._notice = None
            return []

    def stop(self):
        self._stop.set()
        self.join(timeout=3.0)


def run_contended_leg(win, store, project_id, label, hold_s, hwnd):
    """Hold an external write transaction while the UI performs a store write."""
    log(f"Leg {label}: holding an external write lock for {hold_s:.1f}s "
        f"while typing into the composer.")
    pre = read_draft(store, project_id)
    sampler = PumpSampler(hwnd)
    sampler.start()

    conn = None
    lock_taken = None
    release_offset = None
    completion_offset = None
    try:
        mark(f"leg{label}.lock_taken")
        lock_taken = now_offset()
        conn = take_external_write_lock(store, project_id)
        exclusive, exclusive_detail = lock_is_exclusive(store)
        mark(f"leg{label}.lock_verified", exclusive_detail)
        text = f"probe ui responsiveness {label} {int(time.time())}"
        mark(f"leg{label}.action_initiated", text)
        initiated = now_offset()
        set_composer_text(win, text)
        # The reference time is taken AFTER the UIA call returns: the call
        # includes a full-tree element lookup, so timing from before it would
        # attribute the harness's own walk to the application's wait.
        mark(f"leg{label}.text_set")
        action_offset = now_offset()
        # Hold exactly hold_s from lock acquisition, independent of how long
        # the UIA action itself took.
        while now_offset() < lock_taken + hold_s:
            time.sleep(0.02)
        during = read_draft(store, project_id)
        mark(f"leg{label}.lock_release", "read while locked: "
             + ("unchanged" if during == pre else "CHANGED"))
        release_external_write_lock(conn)
        conn = None
        release_offset = now_offset()
        changed = poll_until(lambda: read_draft(store, project_id) != pre,
                             timeout=COMPLETION_TIMEOUT_S, interval=0.05,
                             label=f"leg{label} draft change")
        completion_offset = now_offset() if changed else None
    finally:
        release_external_write_lock(conn)
        mark(f"leg{label}.sampler_stop")
        samples = sampler.stop()
        SAMPLES.extend(samples)

    window = summarize(samples, lock_taken, completion_offset if completion_offset else release_offset + 2.0)
    record = {
        "leg": label,
        "hold_s": hold_s,
        "lock_verified_exclusive": exclusive,
        "lock_verification_detail": exclusive_detail,
        "draft_unchanged_while_locked": during == pre,
        "release_offset_s": round(release_offset, 3) if release_offset is not None else None,
        "action_initiated_offset_s": round(initiated, 3),
        "action_offset_s": round(action_offset, 3),
        "completion_offset_s": round(completion_offset, 3) if completion_offset else None,
        "completion_after_action_s": round(completion_offset - action_offset, 3) if completion_offset else None,
        "completion_after_release_s": round(completion_offset - release_offset, 3) if (completion_offset and release_offset) else None,
        "pump_window": window,
        "pump_window_text": summarize_text(window),
        "notice_texts_after": [],
    }
    log(f"Leg {label}: pump {record['pump_window_text']}")
    log(f"Leg {label}: completion after action: {record['completion_after_action_s']}s "
        f"(after release: {record['completion_after_release_s']}s)")
    return record


def run_timeout_leg(win, store, project_id, pid, hwnd, hold_s):
    """Hold the lock past the app's 5 s busy timeout: an error must surface.

    The notice is watched from its own thread so the exact time-to-error is
    measured while the main thread's hold stays exact.
    """
    log(f"Leg B: holding the external write lock for {hold_s:.1f}s, beyond the "
        f"{APP_BUSY_TIMEOUT_MS} ms busy timeout.")
    pre = read_draft(store, project_id)
    baseline_texts = notice_texts(win)
    watcher = NoticeWatcher(pid, hwnd, baseline_texts, DRAFT_ERROR_PREFIX,
                            timeout_s=hold_s + COMPLETION_TIMEOUT_S)
    watcher.start()
    # Wait for the cold UIA enumeration to finish before the lock is taken, so
    # the observed error time is the application's, not the watcher's warm-up.
    watcher.ready.wait(timeout=30.0)
    sampler = PumpSampler(hwnd)
    sampler.start()

    conn = None
    release_offset = None
    try:
        mark("legB.lock_taken")
        lock_taken = now_offset()
        conn = take_external_write_lock(store, project_id)
        exclusive, exclusive_detail = lock_is_exclusive(store)
        mark("legB.lock_verified", exclusive_detail)
        text = f"probe ui responsiveness timeout {int(time.time())}"
        mark("legB.action_initiated", text)
        initiated = now_offset()
        set_composer_text(win, text)
        # Reference time after the UIA call returns (see leg A).
        mark("legB.text_set")
        action_offset = now_offset()
        while now_offset() < lock_taken + hold_s:
            time.sleep(0.02)
        during = read_draft(store, project_id)
        mark("legB.lock_release", "read while locked: "
             + ("unchanged" if during == pre else "CHANGED"))
        release_external_write_lock(conn)
        conn = None
        release_offset = now_offset()
        # The error must have been surfaced *before* release: if the write were
        # still waiting, the released lock would let it complete and change the
        # draft. Give it a second after release to prove it does not.
        time.sleep(1.0)
        after = read_draft(store, project_id)
    finally:
        release_external_write_lock(conn)
        watcher.stop()
        samples = sampler.stop()
        SAMPLES.extend(samples)

    window = summarize(samples, lock_taken, release_offset)
    record = {
        "hold_s": hold_s,
        "lock_verified_exclusive": exclusive,
        "lock_verification_detail": exclusive_detail,
        "draft_unchanged_while_locked": during == pre,
        "draft_unchanged_one_second_after_release": after == pre,
        "release_offset_s": round(release_offset, 3),
        "action_initiated_offset_s": round(initiated, 3),
        "action_offset_s": round(action_offset, 3),
        "error_notice_offset_s": round(watcher.offset, 3) if watcher.offset is not None else None,
        "error_notice_after_action_s": round(watcher.offset - action_offset, 3)
        if watcher.offset is not None else None,
        "error_notice_texts": watcher.texts,
        "error_time_note": ("measured from the UIA observation of the notice, polled "
                            "every 0.2 s plus read time, so it is an upper bound on "
                            "when the application displayed it"),
        "notice_watcher_polls": watcher.polls[:100],
        "notice_watcher_error": watcher.error,
        "pump_window": window,
        "pump_window_text": summarize_text(window),
    }
    log(f"Leg B: pump {record['pump_window_text']}")
    log(f"Leg B: error notice after action: {record['error_notice_after_action_s']}s "
        f"(texts: {record['error_notice_texts']})")
    return record


def run_busy_baseline(store, project_id):
    """Calibration: how long SQLite alone makes a second writer wait.

    Measured with the same held transaction and the same 5 s busy timeout, but
    without the application, so the application's error time can be compared
    against SQLite's behaviour instead of against an assumption.
    """
    log("Busy baseline: measuring SQLite's own wait for a second writer.")
    conn = take_external_write_lock(store, project_id)
    try:
        elapsed, outcome = measure_external_busy_timeout(store)
    finally:
        release_external_write_lock(conn)
    record = {
        "busy_timeout_ms": APP_BUSY_TIMEOUT_MS,
        "elapsed_s": elapsed,
        "outcome": outcome,
    }
    log(f"Busy baseline: second writer failed after {elapsed}s ({outcome}).")
    return record


def run_recovery(win, store, project_id):
    """After the exhausted wait, the next ordinary save must still succeed."""
    log("Recovery: typing again after the timeout leg.")
    pre = read_draft(store, project_id)
    text = f"probe ui responsiveness recovery {int(time.time())}"
    set_composer_text(win, text)
    changed = poll_until(lambda: read_draft(store, project_id) != pre,
                         timeout=RECOVERY_TIMEOUT_S, interval=0.05, label="recovery draft change")
    texts = notice_texts(win)
    record = {
        "recovered": bool(changed),
        "notice_texts": texts,
        "verdict": "PASS" if changed else "FAIL",
        "reason": ("a later ordinary draft save succeeded" if changed else
                   "the draft did not save again after the busy timeout"),
    }
    log(f"Recovery: {record['verdict']} -- {record['reason']} (notice texts: {texts})")
    return record


def launch(exe, store):
    env = os.environ.copy()
    env["MAYASABA_STORE_PATH"] = store
    proc = subprocess.Popen([exe], cwd=os.path.dirname(exe), env=env)
    log(f"Launched {exe} (PID {proc.pid}) against {store}")
    return proc


def stop_app(proc):
    if proc is None or proc.poll() is not None:
        return "not running"
    proc.terminate()
    try:
        proc.wait(timeout=5)
        return "terminated"
    except Exception:
        proc.kill()
        try:
            proc.wait(timeout=5)
        except Exception:
            pass
        return "killed"


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

def parse_args(argv):
    parser = argparse.ArgumentParser(
        description="Probe UI-thread responsiveness under a contended store.")
    parser.add_argument("--exe", default=DEFAULT_EXE)
    parser.add_argument("--store", default=None,
                        help="destination store copy (default <evidence-dir>/store.db)")
    parser.add_argument("--fixture", default=DEFAULT_FIXTURE,
                        help="seeded store fixture to copy")
    parser.add_argument("--evidence-dir", default=None)
    parser.add_argument("--window-wait", type=float, default=90.0,
                        help="seconds to wait for the main window (a cold start takes tens)")
    parser.add_argument("--hold-a", type=float, default=HOLD_A_S)
    parser.add_argument("--hold-b", type=float, default=HOLD_B_S)
    return parser.parse_args(argv)


def main(argv=None):
    global RUN_T0, LOG_HANDLE
    args = parse_args(argv)
    exe = os.path.abspath(args.exe)
    evidence_dir = os.path.abspath(args.evidence_dir) if args.evidence_dir else os.path.abspath(
        os.path.join(os.path.dirname(__file__), "evidence",
                     "ui-responsiveness-" + datetime.now().strftime("%Y%m%d-%H%M%S")))
    store = os.path.abspath(args.store) if args.store else os.path.join(evidence_dir, "store.db")
    os.makedirs(evidence_dir, exist_ok=True)
    LOG_HANDLE = open(os.path.join(evidence_dir, "probe-run.log"), "w",
                      encoding="utf-8", buffering=1)

    log("UI-thread responsiveness under a contended store probe")
    log(f"Evidence directory: {evidence_dir}")
    identity = record_artifact_identity(exe, store, os.path.abspath(args.fixture), evidence_dir)

    store_lock = None
    proc = None
    verdicts = {}
    evidence = {
        "probe": "probe_ui_responsiveness",
        "question": ("Does the WinUI UI thread ever block on a contended database, per "
                     "AGENTS.md section 11 (storage on the serial background lane, the UI "
                     "thread only awaits its completion, the store wait bounded at 5 s)?"),
        "artifact": identity,
        "budgets": {
            "probe_timeout_ms": PROBE_TIMEOUT_MS,
            "sample_interval_s": SAMPLE_INTERVAL_S,
            "baseline_s": BASELINE_SECONDS,
            "control_settle_s": CONTROL_SETTLE_S,
            "control_timeout_ms": CONTROL_TIMEOUT_MS,
            "app_busy_timeout_ms": APP_BUSY_TIMEOUT_MS,
            "hold_a_s": args.hold_a,
            "hold_b_s": args.hold_b,
            "completion_timeout_s": COMPLETION_TIMEOUT_S,
        },
        "environment": {},
        "baseline": None,
        "control": None,
        "contended_completion": None,
        "busy_baseline": None,
        "contended_timeout": None,
        "recovery": None,
        "verdicts": verdicts,
        "markers": [],
        "pump_samples": [],
    }
    exit_code = 1
    try:
        prepare_store(args.fixture, store)
        store_lock = acquire_store_lock(store)
        kill_stale_instances()
        project_id = alpha_project_id(store)
        log(f"Seeded project 'alpha' id: {project_id}")

        proc = launch(exe, store)
        win = wait_for_window(proc.pid, args.window_wait)
        if win is None:
            raise RuntimeError(f"the main window did not appear within {args.window_wait}s")
        hwnd = int(win.handle)
        owner_pid = wintypes.DWORD()
        tid = user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner_pid))
        evidence["environment"] = {
            "launched_pid": proc.pid,
            "window_hwnd": hwnd,
            "window_title": win.window_text(),
            "window_thread_id": int(tid),
            "window_owner_pid": int(owner_pid.value),
            "foreground_hwnd_at_start": int(user32.GetForegroundWindow() or 0),
            "store": store,
        }
        log(f"Connected to '{win.window_text()}' (HWND {hwnd}, thread {tid}, owner pid {owner_pid.value}, "
            f"launched pid {proc.pid})")

        open_alpha_project(win)
        log("Bound-project Chat for alpha is open.")

        RUN_T0 = time.perf_counter()
        evidence["baseline"] = run_baseline(hwnd)
        verdicts["baseline_ui_responsive"] = {
            "verdict": evidence["baseline"]["verdict"],
            "reason": evidence["baseline"]["reason"],
        }

        evidence["control"] = run_control(win, hwnd)
        verdicts["control_discriminates"] = {
            "verdict": evidence["control"]["verdict"],
            "reason": evidence["control"]["reason"],
        }

        leg_a = run_contended_leg(win, store, project_id, "A", args.hold_a, hwnd)
        evidence["contended_completion"] = leg_a
        verdicts["contended_write_ui_responsive_A"] = {
            "verdict": "PASS" if leg_a["pump_window"]["unanswered"] == 0
            and leg_a["pump_window"]["count"] > 0 else "FAIL",
            "reason": leg_a["pump_window_text"],
        }
        verdicts["leg_A_completed_after_release"] = {
            "verdict": "PASS" if leg_a["completion_offset_s"] is not None else "FAIL",
            "reason": (f"draft changed {leg_a['completion_after_action_s']}s after the action, "
                       f"{leg_a['completion_after_release_s']}s after release"
                       if leg_a["completion_offset_s"] is not None else
                       "the draft never changed after the lock was released"),
        }
        verdicts["leg_A_no_write_while_locked"] = {
            "verdict": "PASS" if leg_a["draft_unchanged_while_locked"] else "FAIL",
            "reason": ("the external transaction excluded the application's write"
                       if leg_a["draft_unchanged_while_locked"] else
                       "the draft changed while the external lock was held; the lock was not exclusive"),
        }
        leg_a_notice = notice_texts(win)
        leg_a["notice_texts_after"] = leg_a_notice
        time.sleep(0.5)

        evidence["busy_baseline"] = run_busy_baseline(store, project_id)

        leg_b = run_timeout_leg(win, store, project_id, proc.pid, hwnd, args.hold_b)
        evidence["contended_timeout"] = leg_b
        verdicts["contended_write_ui_responsive_B"] = {
            "verdict": "PASS" if leg_b["pump_window"]["unanswered"] == 0
            and leg_b["pump_window"]["count"] > 0 else "FAIL",
            "reason": leg_b["pump_window_text"],
        }
        error_within_bound = (
            leg_b["error_notice_offset_s"] is not None
            and leg_b["error_notice_after_action_s"] is not None
            and leg_b["error_notice_after_action_s"]
            <= APP_BUSY_TIMEOUT_MS / 1000.0 + DRAFT_DEBOUNCE_S + ERROR_OBSERVATION_MARGIN_S
        )
        verdicts["leg_B_surfaced_precise_error"] = {
            "verdict": "PASS" if error_within_bound else "FAIL",
            "reason": (f"error notice {leg_b['error_notice_after_action_s']}s after the action "
                       f"(bound: busy timeout {APP_BUSY_TIMEOUT_MS} ms + debounce + margin): "
                       f"{leg_b['error_notice_texts']}"
                       if leg_b["error_notice_offset_s"] is not None else
                       "no error notice appeared; the action neither completed nor reported"),
        }
        verdicts["leg_B_no_write_while_locked"] = {
            "verdict": "PASS" if (leg_b["draft_unchanged_while_locked"]
                                  and leg_b["draft_unchanged_one_second_after_release"]) else "FAIL",
            "reason": ("draft unchanged while locked and after release, so the failure "
                       "happened before release" if leg_b["draft_unchanged_while_locked"]
                       and leg_b["draft_unchanged_one_second_after_release"] else
                       "the draft changed, so the write was still waiting at release"),
        }

        evidence["recovery"] = run_recovery(win, store, project_id)
        verdicts["app_recovered_after_timeout"] = {
            "verdict": evidence["recovery"]["verdict"],
            "reason": evidence["recovery"]["reason"],
        }

        exit_code = 0 if all(v["verdict"] == "PASS" for v in verdicts.values()) else 1
    except Exception as exc:
        import traceback
        traceback.print_exc()
        log(f"Probe aborted: {type(exc).__name__}: {exc}")
        evidence["aborted"] = f"{type(exc).__name__}: {exc}"
    finally:
        close_note = stop_app(proc)
        log(f"Application stop: {close_note}")
        if store_lock is not None:
            try:
                store_lock.close()
                log("Store lock released.")
            except Exception as exc:
                log(f"Notice while releasing the store lock: {exc}")
        evidence["markers"] = [[round(o, 3), k, d] for (o, k, d) in MARKERS]
        evidence["pump_samples"] = [[round(o, 3), bool(a), round(e, 6), d]
                                    for (o, a, e, d) in SAMPLES]
        with open(os.path.join(evidence_dir, "ui-responsiveness.json"), "w",
                  encoding="utf-8") as handle:
            json.dump(evidence, handle, indent=2)
        log(f"Evidence written: {os.path.join(evidence_dir, 'ui-responsiveness.json')}")
        if LOG_HANDLE is not None:
            LOG_HANDLE.close()
            LOG_HANDLE = None
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
