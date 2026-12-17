#!/usr/bin/env python3
"""Native accessibility acceptance harness for Mayasaba (UX contract M1).

M1 of docs/MAYASABA-UX-CAPABILITY-ENHANCEMENT-CONTRACT.md asks for live
theme/contrast/motion/keyboard/Narrator/DPI verification. This file is that
harness: it drives a built Mayasaba.exe through UI Automation and records one
explicit verdict per criterion, together with the readings the verdict was
taken from.

Criteria (ids are printed in the summary table):

  W1  Welcome: every interactive control has a non-empty accessible name and a
      semantic UIA control type.
  W2  Welcome: the three CLI status entries expose the CLI name and the observed
      readiness state as text, never as colour alone.
  W3  Welcome: keyboard traversal reaches Next and Skip with visible focus.
  S1  Screen 2 (project selector): interactive-control names and control types.
  S2  Screen 2: CLI status entries.
  S3  Screen 2: keyboard traversal reaches the filter, the folder actions and a
      project row.
  C1  Chat: interactive-control names and control types.
  C2  Chat: CLI status entries.
  C3  Chat: keyboard traversal reaches the composer, Send, Start, Stop, the
      exposed Pause/Resume projection and search.
  C4  Theme: a live Windows light/dark change is followed, and accessible
      names, text and the unsent draft survive it. INCONCLUSIVE when the
      observed change cannot be attributed to the product.
  C5  High contrast: with the Windows high-contrast setting applied, text stays
      present and accessible names are unchanged.
  C6  Reduced motion: with animations disabled, the saved-message overlay rests
      immediately, no animation blocks it, and its controls are usable.
  C7  DPI: layout stays reachable at 100 % display scale. INCONCLUSIVE when the
      display scale is not 100 %, because this harness does not change it.

Verdict vocabulary is AGENTS.md section 13: PASS, FAIL, INCONCLUSIVE, BLOCKED,
NOT_APPLICABLE. A criterion that was never reached is BLOCKED with the reason,
never silently passed.

Rules this harness follows, from AGENTS.md section 13 and native/LOCAL-VALIDATION:

  * Foreground is established and RECORDED before any focus or keyboard
    assertion. UIA reports no keyboard focus for any element when the top-level
    window is not the OS foreground window, so an unqualified focus check cannot
    tell a product defect from a lost foreground.
  * Asynchronous postconditions are POLLED under a bound, never sampled once.
  * Elements are selected by control type as well as by text.
  * NOT_FOUND and UNAVAILABLE are different outcomes and stay different: a UIA
    enumeration that failed is not evidence of absence.
  * Results are tied to the executable and compiled XAML that produced them
    (artifact-identity.json).

Run it with the interpreter that has pywinauto installed (never the managed
virtual environment, never -I), from PowerShell so Windows paths survive:

  C:\\Python314\\python.exe native\\tests\\test_accessibility_native.py --exe native\\Mayasaba\\bin\\x64\\Release\\Mayasaba.exe --store C:\\Users\\pavan\\PROJECTS\\_ui-verify\\multi_test\\store.db.fixture-backup --evidence-dir C:\\Users\\pavan\\PROJECTS\\_ui-verify\\run_accessibility

The --store argument is the seeded fixture that is COPIED for the run; it is
never opened for writing. Every run needs its own fresh --evidence-dir.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
import winreg
from ctypes import wintypes

TESTS_DIR = os.path.dirname(os.path.abspath(__file__))
if TESTS_DIR not in sys.path:
    sys.path.insert(0, TESTS_DIR)

# Established native acceptance helpers (DPI awareness is established at import).
import test_full_ui_acceptance as H  # noqa: E402

try:
    from PIL import Image  # noqa: E402  (only used for theme evidence)
except Exception:  # noqa: BLE001
    Image = None

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32

# ---------------------------------------------------------------------------
# Defaults. Every path can be supplied explicitly; nothing in a run depends on
# a machine-specific directory being guessed.
# ---------------------------------------------------------------------------
DEFAULT_EXE = r"C:\Users\pavan\PROJECTS\Mayasaba-App\native\Mayasaba\bin\x64\Release\Mayasaba.exe"
DEFAULT_STORE_FIXTURE = r"C:\Users\pavan\PROJECTS\_ui-verify\multi_test\store.db.fixture-backup"
DEFAULT_EVIDENCE_DIR = r"C:\Users\pavan\PROJECTS\_ui-verify\run_accessibility"

# The window takes tens of seconds to appear on a cold binary here; a short
# fixed wait reports "no window" against a build that is merely still starting.
WINDOW_WAIT_SECONDS = 40.0
# Readiness detection probes three installed CLIs; the projection is asserted
# only after it has produced a post-markup value (AGENTS.md section 17.8).
READINESS_SETTLE_SECONDS = 60.0

READINESS_STATES = ("CHECKING", "READY", "MISSING", "UNSUPPORTED", "PROBE_FAILED")

CLI_NAMES = ("Hermes Agent CLI", "Kilo Code CLI", "Claude Code CLI")

READINESS_ENTRY_AIDS = {
    "welcome": ("WelcomeHermesStatus", "WelcomeKiloStatus", "WelcomeClaudeStatus"),
    "selector": ("FolderHermesStatus", "FolderKiloStatus", "FolderClaudeStatus"),
    "chat": ("HermesStatus", "KiloStatus", "ClaudeStatus"),
}

# Interactive elements are expected to expose one of these semantic UIA roles.
# A focusable/invokable element of type Pane, Custom or Group is recorded as an
# offender instead of being skipped: a control a screen reader cannot name by
# role is exactly what this criterion exists to find.
SEMANTIC_INTERACTIVE_TYPES = {
    "Button", "Edit", "ComboBox", "CheckBox", "RadioButton", "ListItem",
    "MenuItem", "TabItem", "Tab", "Slider", "Spinner", "TreeItem", "Tree",
    "Hyperlink", "SplitButton", "DataItem", "List", "Table", "DataGrid",
    "HeaderItem", "Text",
}
NON_INTERACTIVE_TYPES = {
    "ScrollBar", "Thumb", "TitleBar", "MenuBar", "ToolBar", "StatusBar",
    "Separator", "Menu", "Window",
}

CRITERIA = (
    ("W1", "welcome_interactive_names"),
    ("W2", "welcome_cli_status"),
    ("W3", "welcome_keyboard"),
    ("S1", "selector_interactive_names"),
    ("S2", "selector_cli_status"),
    ("S3", "selector_keyboard"),
    ("C1", "chat_interactive_names"),
    ("C2", "chat_cli_status"),
    ("C3", "chat_keyboard"),
    ("C4", "theme_follow"),
    ("C5", "high_contrast"),
    ("C6", "reduced_motion"),
    ("C7", "dpi_layout"),
    ("C8", "command_palette"),
    ("C9", "diff_inspector"),
    ("C10", "evidence_timeline_sheet"),
    ("C11", "recovery_inspector_sheet"),
    ("C12", "composer_keyboard_mode"),
    ("C13", "research_viewer_sheet"),
    ("C14", "council_comparison_sheet"),
)

VK_TAB = 0x09
VK_RETURN = 0x0D
VK_DOWN = 0x28
VK_CONTROL = 0x11
VK_K = 0x4B

# ---------------------------------------------------------------------------
# Run logging
# ---------------------------------------------------------------------------
_LOG_HANDLE = None


def log(message):
    line = f"[ACCESSIBILITY] {message}"
    print(line)
    if _LOG_HANDLE is not None:
        try:
            _LOG_HANDLE.write(line + "\n")
            _LOG_HANDLE.flush()
        except Exception:  # noqa: BLE001
            pass


# ---------------------------------------------------------------------------
# Verdict registry
# ---------------------------------------------------------------------------
class VerdictRegistry:
    """One record per criterion: a verdict from the AGENTS.md vocabulary plus
    the details and raw observations the verdict was taken from."""

    def __init__(self, criteria):
        self.order = [cid for cid, _ in criteria]
        self.names = dict(criteria)
        self.records = {
            cid: {
                "criterion": self.names[cid],
                "verdict": "BLOCKED",
                "details": "not executed: the run stopped before this observation",
                "observations": {},
            }
            for cid in self.order
        }

    def set(self, cid, verdict, details, observations=None):
        if verdict not in {"PASS", "FAIL", "INCONCLUSIVE", "BLOCKED", "NOT_APPLICABLE"}:
            raise ValueError(f"unregistered verdict {verdict!r} for {cid}")
        record = self.records[cid]
        record["verdict"] = verdict
        record["details"] = details
        if observations is not None:
            record["observations"] = observations
        log(f"[{verdict}] {cid} {self.names[cid]}: {details}")

    def block_remaining(self, reason, prefix=None):
        for cid in self.order:
            if prefix is not None and not cid.startswith(prefix):
                continue
            if self.records[cid]["verdict"] == "BLOCKED" and self.records[cid]["details"].startswith("not executed"):
                self.records[cid]["details"] = f"blocked: {reason}"

    def counts(self):
        result = {}
        for record in self.records.values():
            result[record["verdict"]] = result.get(record["verdict"], 0) + 1
        return result


# ---------------------------------------------------------------------------
# Filesystem and artifact identity
# ---------------------------------------------------------------------------
def sha256_of(path):
    try:
        digest = hashlib.sha256()
        with open(path, "rb") as handle:
            for chunk in iter(lambda: handle.read(1 << 20), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError as exc:
        return f"UNAVAILABLE ({exc})"


def source_commit():
    repo = os.path.abspath(os.path.join(TESTS_DIR, "..", ".."))
    try:
        completed = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                                   capture_output=True, text=True, timeout=10)
        return completed.stdout.strip() or "UNAVAILABLE"
    except Exception as exc:  # noqa: BLE001
        return f"UNAVAILABLE ({exc})"


def record_artifact_identity(exe_path, store_source, ctx):
    """Ties every result in this run to the binaries that produced it.

    A native result is evidence only for the artifact that produced it, and a
    XAML-only change rebuilds the XBF without relinking the executable, so both
    hashes are recorded.
    """
    bin_dir = os.path.dirname(os.path.abspath(exe_path))
    xbf_path = os.path.join(bin_dir, "MainWindow.xbf")
    identity = {
        "executable": os.path.abspath(exe_path),
        "executable_sha256": sha256_of(exe_path) if os.path.exists(exe_path) else "MISSING",
        "compiled_xaml": xbf_path,
        "compiled_xaml_sha256": sha256_of(xbf_path) if os.path.exists(xbf_path) else "MISSING",
        "source_commit": source_commit(),
        "store_source": os.path.abspath(store_source),
        "store_copy": ctx.store_copy,
        "recorded_at": time.strftime("%Y-%m-%dT%H:%M:%S"),
    }
    target = os.path.join(ctx.evidence_dir, "artifact-identity.json")
    with open(target, "w", encoding="utf-8") as handle:
        json.dump(identity, handle, indent=2)
    log(f"Executable SHA-256:     {identity['executable_sha256']}")
    log(f"MainWindow.xbf SHA-256: {identity['compiled_xaml_sha256']}")
    log(f"Source commit:          {identity['source_commit']}")
    log(f"Artifact identity written: {target}")
    return identity


class RunContext:
    """Every path and lock this run owns, so one run is fully isolated."""

    def __init__(self, evidence_dir, store_fixture):
        self.evidence_dir = os.path.abspath(evidence_dir)
        self.screenshots_dir = os.path.join(self.evidence_dir, "screenshots")
        self.store_copy = os.path.join(self.evidence_dir, "store.db")
        self.store_first_run = os.path.join(self.evidence_dir, "store_firstrun.db")
        self.trace_first_run = os.path.join(self.evidence_dir, "ui-trace-firstrun.log")
        self.trace_main = os.path.join(self.evidence_dir, "ui-trace.log")
        self.log_file = os.path.join(self.evidence_dir, "accessibility-run.log")
        self.manifest_file = os.path.join(self.evidence_dir, "accessibility-manifest.json")
        self.lock_file = os.path.join(self.evidence_dir, "run.lock")
        self.store_fixture = os.path.abspath(store_fixture)
        self.lock_fd = None
        self.store_lock = None

    def prepare(self):
        """Take exclusive ownership of the evidence directory before touching
        any file in it, so two runs can never share one evidence set."""
        os.makedirs(self.evidence_dir, exist_ok=True)
        try:
            self.lock_fd = os.open(self.lock_file, os.O_CREAT | os.O_EXCL | os.O_RDWR)
        except OSError as exc:
            raise RuntimeError(
                f"could not acquire the evidence lock {self.lock_file}: {exc}; "
                "a previous run owns this directory, use a fresh --evidence-dir"
            ) from exc
        os.makedirs(self.screenshots_dir, exist_ok=True)

    def release(self):
        if self.store_lock is not None:
            try:
                self.store_lock.close()
            except Exception:  # noqa: BLE001
                pass
            self.store_lock = None
        if self.lock_fd is not None:
            try:
                os.close(self.lock_fd)
            except Exception:  # noqa: BLE001
                pass
            self.lock_fd = None
            try:
                if os.path.exists(self.lock_file):
                    os.remove(self.lock_file)
            except Exception:  # noqa: BLE001
                pass

    def prepare_store_copy(self):
        """Copy the seeded fixture beside the evidence so the fixture is never
        opened for writing, and drop any stale WAL/SHM siblings."""
        if not os.path.exists(self.store_fixture):
            raise RuntimeError(f"seeded store fixture not found: {self.store_fixture}")
        for suffix in ("", "-wal", "-shm"):
            stale = self.store_copy + suffix
            if os.path.exists(stale):
                try:
                    os.remove(stale)
                except OSError as exc:
                    log(f"could not remove stale {stale}: {exc}")
        shutil.copy2(self.store_fixture, self.store_copy)
        log(f"Copied seeded store: {self.store_fixture} -> {self.store_copy}")

    def prepare_first_run_store(self):
        for suffix in ("", "-wal", "-shm"):
            stale = self.store_first_run + suffix
            if os.path.exists(stale):
                try:
                    os.remove(stale)
                except OSError as exc:
                    log(f"could not remove stale {stale}: {exc}")


# ---------------------------------------------------------------------------
# Application lifecycle
# ---------------------------------------------------------------------------
def kill_stale_instances():
    """Single-instance lock: a leftover Mayasaba.exe would receive this run's
    launch and the harness would drive a window bound to another store
    (AGENTS.md). Kill it first and confirm the task list is empty."""
    try:
        listing = subprocess.run(["tasklist", "/FI", "IMAGENAME eq Mayasaba.exe", "/NH"],
                                 capture_output=True, text=True, timeout=15)
        running = "Mayasaba.exe" in (listing.stdout or "")
        if not running:
            log("No stale Mayasaba.exe instance is running")
            return True, "none running"
        log("A stale Mayasaba.exe is running; terminating it before launch")
        subprocess.run(["taskkill", "/F", "/IM", "Mayasaba.exe"],
                       capture_output=True, text=True, timeout=15)
        time.sleep(0.5)
        confirm = subprocess.run(["tasklist", "/FI", "IMAGENAME eq Mayasaba.exe", "/NH"],
                                 capture_output=True, text=True, timeout=15)
        if "Mayasaba.exe" in (confirm.stdout or ""):
            return False, "Mayasaba.exe is still running after taskkill"
        return True, "terminated one stale instance"
    except Exception as exc:  # noqa: BLE001
        return False, f"stale-instance check failed: {type(exc).__name__}: {exc}"


def launch_app(exe_path, store_path, trace_path):
    env = os.environ.copy()
    env["MAYASABA_STORE_PATH"] = store_path
    if trace_path:
        env["MAYASABA_UI_TRACE"] = trace_path
    return subprocess.Popen([exe_path], cwd=os.path.dirname(os.path.abspath(exe_path)), env=env)


def wait_for_main_window(pid, timeout=WINDOW_WAIT_SECONDS):
    """Bounded wait for the main window; a cold binary is slow, not absent."""
    try:
        desktop = H.Desktop(backend="uia")
    except Exception as exc:  # noqa: BLE001
        log(f"Desktop(backend='uia') is unavailable: {type(exc).__name__}: {exc}")
        return None
    deadline = time.time() + timeout
    last_error = None
    while time.time() < deadline:
        try:
            windows = [w for w in desktop.windows(process=pid)
                       if "Mayasaba" in (w.window_text() or "")
                       or "Engineering Control Room" in (w.window_text() or "")]
            if windows:
                return windows[0]
        except Exception as exc:  # noqa: BLE001
            last_error = f"{type(exc).__name__}: {exc}"
        time.sleep(0.5)
    log(f"No main window appeared within {timeout:.0f} s (last error: {last_error})")
    return None


def stop_app(proc, label):
    if proc is None:
        return
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except Exception:  # noqa: BLE001
        try:
            proc.kill()
        except Exception:  # noqa: BLE001
            pass
    log(f"{label} process terminated")


def establish_foreground(win):
    """Make the window foreground and return the verified reading.

    The return value is what GetForegroundWindow() actually reported, not the
    return code of SetForegroundWindow (which is refused silently when the
    calling process does not own the foreground)."""
    try:
        win.set_focus()
    except Exception as exc:  # noqa: BLE001
        log(f"set_focus raised {type(exc).__name__}: {exc}")
    established, detail = H.establish_foreground(win)
    log(f"Foreground: established={established} ({detail}); now {H.describe_foreground_window()}")
    return established, detail


# ---------------------------------------------------------------------------
# UIA helpers
# ---------------------------------------------------------------------------
def element_name(element):
    # Read the UIA Name property first. pywinauto's window_text() is not the
    # accessible name for every peer class: for an Edit it returns the text
    # content, which is empty for an empty input even when the element publishes
    # a proper AutomationProperties.Name (measured: window_text()='' while
    # element_info.name='Filter recent projects').
    try:
        name = element.element_info.name
        if name:
            return name
    except Exception:  # noqa: BLE001
        pass
    try:
        return element.window_text() or ""
    except Exception:  # noqa: BLE001
        return ""


def control_type(element):
    try:
        return element.element_info.control_type or ""
    except Exception:  # noqa: BLE001
        return ""


def automation_id(element):
    try:
        return element.element_info.automation_id or ""
    except Exception:  # noqa: BLE001
        return ""


def element_help_text(element):
    try:
        return element.element_info.help_text or ""
    except Exception:  # noqa: BLE001
        return ""


def element_value(element):
    """The value of a value-bearing control (TextBox), not its accessible name."""
    try:
        iface = getattr(element, "iface_value", None)
        if iface is not None:
            return iface.CurrentValue or ""
    except Exception:  # noqa: BLE001
        pass
    try:
        return element.window_text() or ""
    except Exception:  # noqa: BLE001
        return ""


def text_pattern_text(element):
    """The element's TextPattern content, when it has one."""
    try:
        iface = getattr(element, "iface_text", None)
        if iface is not None:
            return iface.DocumentRange.GetText(-1) or ""
    except Exception:  # noqa: BLE001
        pass
    return ""


def element_rect(element):
    try:
        rect = element.rectangle()
        return (int(rect.left), int(rect.top), int(rect.right), int(rect.bottom))
    except Exception:  # noqa: BLE001
        return None


def has_action(element):
    for attribute in ("iface_invoke", "iface_toggle", "iface_selection_item",
                      "iface_expand_collapse", "iface_value"):
        try:
            if getattr(element, attribute, None) is not None:
                return True
        except Exception:  # noqa: BLE001
            continue
    return False


def is_interactive(element):
    """A control a user can act on.

    An action pattern is decisive. Bare keyboard focus alone is not: a
    ScrollViewer is a focusable 'Pane' and a legitimate control, so a focusable
    element with no action pattern counts only when its own type is one a user
    interacts with. Window chrome is excluded."""
    kind = control_type(element)
    if kind in NON_INTERACTIVE_TYPES:
        return False
    if has_action(element):
        return True
    try:
        focusable = bool(getattr(element.element_info, "is_keyboard_focusable", False))
    except Exception:  # noqa: BLE001
        focusable = False
    return focusable and kind in SEMANTIC_INTERACTIVE_TYPES


def collect_descendants(win, limit=4000):
    """Every descendant in the Control view, plus an error string if the walk
    was incomplete. An incomplete walk is not evidence of absence."""
    elements = []
    try:
        for element in win.descendants():
            elements.append(element)
            if len(elements) >= limit:
                return elements, f"stopped at the {limit}-element cap"
    except Exception as exc:  # noqa: BLE001
        return elements, f"{type(exc).__name__}: {exc}"
    return elements, None


def find_typed_by_name(win, name, expected_type, retries=10, delay=0.25):
    """Select by control type as well as text: the same string can appear on a
    MenuItem and on its Text child, and only one of them is invokable."""
    for _ in range(retries):
        try:
            for element in win.descendants():
                try:
                    if element_name(element) == name and control_type(element) == expected_type:
                        return element
                except Exception:  # noqa: BLE001
                    continue
        except Exception:  # noqa: BLE001
            pass
        time.sleep(delay)
    return None


def set_text_value(control, text, timeout=3.0):
    if control is None:
        return False
    try:
        if getattr(control, "iface_value", None) is not None:
            control.iface_value.SetValue(text)
        else:
            control.set_edit_text(text)
    except Exception as exc:  # noqa: BLE001
        log(f"  writing text failed: {type(exc).__name__}: {exc}")
        return False
    deadline = time.time() + timeout
    while time.time() < deadline:
        if element_value(control) == text:
            return True
        time.sleep(0.05)
    return element_value(control) == text


def invoke_control(control):
    if control is None:
        return False
    try:
        iface = getattr(control, "iface_invoke", None)
        if iface is not None:
            iface.Invoke()
            return True
    except Exception:  # noqa: BLE001
        pass
    try:
        control.invoke()
        return True
    except Exception:  # noqa: BLE001
        return False


def observe_by_aid(win, aid, retries=3):
    """H.observe_by_aid keeps NOT_FOUND and UNAVAILABLE distinct."""
    return H.observe_by_aid(win, aid, retries=retries)


class WinHolder:
    """Minimal handle carrier for the helpers that expect a window wrapper."""

    def __init__(self, hwnd):
        self.handle = hwnd


def get_client_screen_viewport(hwnd):
    point = wintypes.POINT(0, 0)
    user32.ClientToScreen(hwnd, ctypes.byref(point))
    client = wintypes.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(client))
    return H.RECT(point.x, point.y, point.x + (client.right - client.left),
                  point.y + (client.bottom - client.top))


# ---------------------------------------------------------------------------
# Raw UIA reads: focused element and control-type names
# ---------------------------------------------------------------------------
_IUIA = None
_CONTROL_TYPE_NAMES = None


def _iuia():
    global _IUIA
    if _IUIA is None:
        from pywinauto.uia_defines import IUIA
        _IUIA = IUIA().iuia
    return _IUIA


def _control_type_names():
    global _CONTROL_TYPE_NAMES
    if _CONTROL_TYPE_NAMES is None:
        names = {}
        try:
            import comtypes.client
            comtypes.client.GetModule("UIAutomationCore.dll")
            from comtypes.gen import UIAutomationClient as UIA
            for attribute in dir(UIA):
                if attribute.endswith("ControlTypeId"):
                    names[int(getattr(UIA, attribute))] = attribute[len("UIA_"):-len("ControlTypeId")]
        except Exception as exc:  # noqa: BLE001
            log(f"  control-type name map unavailable: {exc}")
        _CONTROL_TYPE_NAMES = names
    return _CONTROL_TYPE_NAMES


def focused_snapshot():
    """The OS-focused UIA element as plain data, or None.

    Read through IUIAutomation.GetFocusedElement rather than by walking a
    window's descendants: a global read is cheap, and it also tells us when the
    focus went to another process instead of silently reporting "not found"."""
    try:
        element = _iuia().GetFocusedElement()
    except Exception as exc:  # noqa: BLE001
        return {"error": f"GetFocusedElement failed: {type(exc).__name__}: {exc}"}
    if element is None:
        return None

    def read(attribute, default=None):
        try:
            return getattr(element, attribute)
        except Exception:  # noqa: BLE001
            return default

    type_id = int(read("CurrentControlType", 0) or 0)
    rect = read("CurrentBoundingRectangle")
    return {
        "name": str(read("CurrentName", "") or ""),
        "automation_id": str(read("CurrentAutomationId", "") or ""),
        "control_type_id": type_id,
        "control_type": _control_type_names().get(type_id, f"TYPE_{type_id}"),
        "process_id": int(read("CurrentProcessId", 0) or 0),
        "has_keyboard_focus": bool(read("CurrentHasKeyboardFocus", False)),
        "is_offscreen": bool(read("CurrentIsOffscreen", False)),
        "is_enabled": bool(read("CurrentIsEnabled", False)),
        "rect": ((int(rect.left), int(rect.top), int(rect.right), int(rect.bottom))
                 if rect is not None else None),
    }


def _snapshot_key(snapshot):
    return (snapshot.get("control_type"), snapshot.get("name"), snapshot.get("automation_id"))


def _poll_focus_change(previous_key, timeout):
    deadline = time.time() + timeout
    while True:
        snapshot = focused_snapshot()
        if snapshot and "error" not in snapshot:
            if _snapshot_key(snapshot) != previous_key:
                return snapshot
        if time.time() >= deadline:
            return None
        time.sleep(0.05)


def _needs_geometry_settle(snapshot):
    rect = snapshot.get("rect")
    return bool(snapshot.get("has_keyboard_focus")) and (
        not rect
        or (rect[2] - rect[0]) <= 0
        or (rect[3] - rect[1]) <= 0
        or snapshot.get("is_offscreen"))


def settle_focus_geometry(snapshot, timeout=1.5):
    """Poll a freshly focused element's geometry until it is visible.

    Focus can land on an element inside a scroll region before the framework's
    BringIntoView has run, so a single read right after Tab can report a 0x0 or
    offscreen rect for a control that is about to be scrolled into view. The
    postcondition is polled, not sampled once; a rect that never becomes visible
    is then a real finding. Only the same focused element is re-read, so a
    focus that moved elsewhere is not attributed to this one."""
    current = snapshot
    deadline = time.monotonic() + timeout
    while _needs_geometry_settle(current) and time.monotonic() < deadline:
        time.sleep(0.05)
        fresh = focused_snapshot()
        if fresh is None or _snapshot_key(fresh) != _snapshot_key(current):
            break
        current = fresh
    return current


def tab_walk(win, max_tabs=120):
    """Tab through the current screen, recording each focused element.

    Stops after one full cycle (focus returns to where it began) or after the
    same element has held focus repeatedly, so a transient bounce does not
    truncate the walk. The caller decides whether a short walk is a product
    finding or a stimulus limit."""
    hwnd = win.handle
    sequence = []
    first_key = None
    previous_key = None
    consecutive_repeats = 0
    stalls = 0
    for _ in range(max_tabs):
        H.send_key_to_window(hwnd, VK_TAB)
        snapshot = _poll_focus_change(previous_key, timeout=1.5)
        if snapshot is None:
            stalls += 1
            if stalls >= 3:
                break
            continue
        stalls = 0
        snapshot = settle_focus_geometry(snapshot)
        key = _snapshot_key(snapshot)
        sequence.append(snapshot)
        if first_key is None:
            first_key = key
        elif key == first_key:
            break  # one full cycle
        if previous_key is not None and key == previous_key:
            consecutive_repeats += 1
            if consecutive_repeats >= 4:
                break
        else:
            consecutive_repeats = 0
        previous_key = key
    return sequence


def probe_list_with_arrow_keys(win, list_aid, presses=6):
    """If a list's rows are reached by arrows rather than Tab, record what the
    arrow keys reach. Returns snapshots."""
    list_element = H.find_by_aid(win, list_aid)
    if list_element is None:
        return []
    try:
        list_element.set_focus()
    except Exception as exc:  # noqa: BLE001
        log(f"  could not focus {list_aid}: {type(exc).__name__}: {exc}")
        return []
    snapshots = []
    previous_key = _snapshot_key(focused_snapshot() or {})
    for _ in range(presses):
        H.send_key_to_window(win.handle, VK_DOWN)
        snapshot = _poll_focus_change(previous_key, timeout=1.0)
        if snapshot is None:
            break
        snapshots.append(snapshot)
        previous_key = _snapshot_key(snapshot)
    return snapshots


def sequence_summary(sequence, cap=40):
    rows = []
    for snapshot in sequence[:cap]:
        rows.append(f"{snapshot.get('control_type')}:{snapshot.get('name')!r}"
                    f"(aid={snapshot.get('automation_id')!r})")
    if len(sequence) > cap:
        rows.append(f"... {len(sequence) - cap} more")
    return " -> ".join(rows)


# ---------------------------------------------------------------------------
# Interactive-control sweep (W1 / S1 / C1)
# ---------------------------------------------------------------------------
def check_interactive_names(win, cid, reg, screen_label):
    elements, walk_error = collect_descendants(win)
    interactive = []
    read_errors = 0
    for element in elements:
        try:
            if is_interactive(element):
                interactive.append(element)
        except Exception:  # noqa: BLE001
            read_errors += 1

    offenders = []
    inspected = []
    for element in interactive:
        name = element_name(element)
        kind = control_type(element)
        aid = automation_id(element)
        rect = element_rect(element)
        inspected.append({"name": name, "control_type": kind, "automation_id": aid, "rect": rect})
        if not name.strip():
            offenders.append(f"empty accessible name: type={kind} aid={aid!r}")
        if kind not in SEMANTIC_INTERACTIVE_TYPES:
            offenders.append(f"non-semantic control type for an interactive element: "
                             f"type={kind!r} name={name!r} aid={aid!r}")

    observations = {
        "screen": screen_label,
        "elements_walked": len(elements),
        "interactive_controls": len(interactive),
        "walk_error": walk_error,
        "property_read_errors": read_errors,
        "offenders": offenders[:40],
        "inspected": inspected[:120],
        "coverage_note": "only elements realized in the UIA tree are covered; collapsed screens, "
                         "unopened flyouts and virtualized items outside the viewport are not",
    }
    if offenders:
        reg.set(cid, "FAIL",
                f"{screen_label}: {len(offenders)} accessibility defect(s) over "
                f"{len(interactive)} interactive controls: " + "; ".join(offenders[:6]),
                observations)
        return
    if walk_error or read_errors:
        reg.set(cid, "BLOCKED",
                f"{screen_label}: UIA enumeration was incomplete ({walk_error or f'{read_errors} property read errors'}); "
                f"no offender was seen but full coverage is not proven",
                observations)
        return
    reg.set(cid, "PASS",
            f"{screen_label}: all {len(interactive)} interactive controls have a non-empty accessible name "
            f"and a semantic UIA control type ({len(elements)} elements walked)",
            observations)


# ---------------------------------------------------------------------------
# CLI readiness entries (W2 / S2 / C2)
# ---------------------------------------------------------------------------
def state_token(text):
    for state in READINESS_STATES:
        if state in (text or ""):
            return state
    return None


def entry_state(entry):
    """The state an entry exposes through ANY accessibility carrier.

    The Chat entries set AutomationProperties.Name to a static
    '<CLI> readiness', so reading the name alone would never see a state there;
    the state lives in the element's text. All carriers are consulted, and the
    record says which carrier held it."""
    for carrier in ("name", "text", "item_status", "help_text"):
        state = state_token(entry.get(carrier))
        if state:
            return state
    return None


def find_name_containing(win, needle, retries=3, delay=0.2):
    for _ in range(retries):
        try:
            for element in win.descendants():
                try:
                    if needle in element_name(element):
                        return element
                except Exception:  # noqa: BLE001
                    continue
        except Exception:  # noqa: BLE001
            pass
        time.sleep(delay)
    return None


def read_readiness_entries(win, screen):
    aids = READINESS_ENTRY_AIDS[screen]
    entries = []
    for cli_name, aid in zip(CLI_NAMES, aids):
        observation = observe_by_aid(win, aid, retries=2)
        record = {
            "cli": cli_name,
            "automation_id": aid,
            "status": observation.status,
            "name": "",
            "help_text": "",
            "item_status": "",
            "text": "",
        }
        if observation.is_found:
            element = observation.element
            record["name"] = element_name(element)
            record["help_text"] = element_help_text(element)
            record["item_status"] = H.get_item_status(element)
            record["text"] = text_pattern_text(element)
        entries.append(record)
    return entries


def check_cli_status(win, cid, reg, screen):
    """The three entries must expose name AND observed state as text.

    Settling is asserted as a postcondition: CHECKING is both a registered
    state and the value the XAML ships with, so "an entry reads a state" passes
    before any detection runs. The postcondition only a real projection can
    produce is "at least one entry reads something other than CHECKING",
    confirmed twice in agreement. A D-11 tie is a legitimate settled CHECKING
    (two byte-identical launchers), so it is accepted when a need-decision card
    names it."""
    entries = []
    settled = False
    tie_card = None
    started = time.time()
    deadline = started + READINESS_SETTLE_SECONDS
    previous = None
    while time.time() < deadline:
        entries = read_readiness_entries(win, screen)
        states = [entry_state(entry) for entry in entries]
        if any(state and state != "CHECKING" for state in states):
            if previous == states:
                settled = True
                break
            previous = states
        time.sleep(1.0)

    if not settled:
        # A D-11 tie (two byte-identical launcher shims) is a legitimate
        # settled CHECKING: the app owes the user a decision card that names it.
        tie_card = find_name_containing(win, "needs a decision", retries=1)
        if tie_card is not None:
            settled = True

    observations = {
        "screen": screen,
        "settled": settled,
        "settled_by_decision_card": tie_card is not None,
        "entries": entries,
        "waited_seconds": round(time.time() - started, 2),
    }

    unavailable = [entry for entry in entries if entry["status"] == "UNAVAILABLE"]
    missing = [entry for entry in entries if entry["status"] == "NOT_FOUND"]
    if unavailable:
        reg.set(cid, "BLOCKED",
                f"{screen}: readiness entries could not be read: " +
                ", ".join(f"{entry['cli']} ({entry['automation_id']})" for entry in unavailable),
                observations)
        return
    if missing:
        reg.set(cid, "FAIL",
                f"{screen}: readiness entr(y/ies) absent from the UIA tree: " +
                ", ".join(entry["automation_id"] for entry in missing),
                observations)
        return

    problems = []
    notes = []
    for entry in entries:
        carriers = {
            "name": entry["name"],
            "help_text": entry["help_text"],
            "item_status": entry["item_status"],
            "text": entry["text"],
        }
        entry["carriers"] = carriers
        entry["state"] = entry_state(entry)
        entry["name_carries_state"] = state_token(entry["name"]) is not None
        if entry["cli"] not in entry["name"]:
            problems.append(f"{entry['cli']}: accessible name {entry['name']!r} does not name the CLI")
        if entry["state"] is None:
            problems.append(f"{entry['cli']}: no readiness state appears in name/help/status/text "
                            f"(name={entry['name']!r}, text={entry['text']!r})")
        elif not entry["name_carries_state"]:
            notes.append(f"{entry['cli']}: the accessible Name omits the observed state "
                         f"({entry['state']}); the state is exposed only as the element's text")
    if not settled:
        problems.append(f"readiness never produced a post-markup value within "
                        f"{READINESS_SETTLE_SECONDS:.0f} s (all entries still CHECKING and no need-decision card was verified)")
    observations["notes"] = notes
    observations["problems"] = problems

    if problems:
        reg.set(cid, "FAIL", f"{screen}: " + "; ".join(problems[:6]), observations)
    else:
        states = ", ".join(f"{entry['cli']}={entry['state']}" for entry in entries)
        detail = f"{screen}: name and state text exposed for all three entries ({states}); not colour-only"
        if notes:
            detail += " [finding: " + notes[0] + "]"
        reg.set(cid, "PASS", detail, observations)


# ---------------------------------------------------------------------------
# Keyboard traversal (W3 / S3 / C3)
# ---------------------------------------------------------------------------
def check_keyboard(win, cid, reg, screen, required, extra_sequence=None, max_tabs=120, context=None,
                   setup=None, teardown=None):
    foreground_ok, foreground_detail = establish_foreground(win)
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"{screen}: could not establish the OS foreground window, so focus cannot be read "
                f"({foreground_detail}); {H.describe_foreground_window()}",
                {"foreground": foreground_detail})
        return

    if setup is not None:
        setup()
    sequence = tab_walk(win, max_tabs=max_tabs)
    if teardown is not None:
        teardown()
    if callable(extra_sequence):
        extra_sequence = extra_sequence()
    if extra_sequence:
        sequence = sequence + extra_sequence

    distinct = {_snapshot_key(snapshot) for snapshot in sequence}
    observations = {
        "screen": screen,
        "foreground": foreground_detail,
        "foreground_now": H.describe_foreground_window(),
        "tab_stops": len(sequence),
        "distinct_tab_stops": len(distinct),
        "sequence": sequence_summary(sequence),
        "required": [label for label, _ in required],
        "context": context or {},
        "focus_note": "visible focus is verified as UIA keyboard focus plus non-zero, on-screen "
                      "bounds; the focus ring itself is a XAML visual not exposed through UIA",
    }

    if len(distinct) < 2:
        reg.set(cid, "INCONCLUSIVE",
                f"{screen}: posted Tab produced {len(distinct)} distinct focused element(s); a stimulus that "
                f"never moved focus cannot be told apart from a product that ignores it "
                f"({H.describe_foreground_window()})",
                observations)
        return

    zero_size_focus = [
        snapshot for snapshot in sequence
        if snapshot.get("has_keyboard_focus") and (
            not snapshot.get("rect") or
            (snapshot["rect"][2] - snapshot["rect"][0]) <= 0 or
            (snapshot["rect"][3] - snapshot["rect"][1]) <= 0 or
            snapshot.get("is_offscreen"))
    ]
    observations["zero_size_or_offscreen_focus"] = [
        f"{snapshot['control_type']}:{snapshot['name']!r}" for snapshot in zero_size_focus
    ]

    missing = [label for label, predicate in required
               if not any(predicate(snapshot) for snapshot in sequence)]
    observations["missing"] = missing

    if missing:
        reg.set(cid, "FAIL",
                f"{screen}: keyboard traversal did not reach: {', '.join(missing)} "
                f"(after {len(sequence)} tab stops, {len(distinct)} distinct)",
                observations)
        return
    if zero_size_focus:
        reg.set(cid, "FAIL",
                f"{screen}: focus landed on {len(zero_size_focus)} zero-size or off-screen element(s): " +
                ", ".join(observations["zero_size_or_offscreen_focus"][:5]),
                observations)
        return
    reg.set(cid, "PASS",
            f"{screen}: keyboard traversal reached every required control "
            f"({', '.join(label for label, _ in required)}) with visible focus over "
            f"{len(sequence)} tab stops; foreground was established and recorded",
            observations)


def _match(aid=None, name=None, name_prefix=None):
    prefixes = ()
    if isinstance(name_prefix, (list, tuple)):
        prefixes = tuple(name_prefix)
    elif name_prefix:
        prefixes = (name_prefix,)

    def predicate(snapshot):
        if aid and snapshot.get("automation_id") == aid:
            return True
        snapshot_name = snapshot.get("name") or ""
        if name and snapshot_name == name:
            return True
        return any(snapshot_name.startswith(prefix) for prefix in prefixes)
    return predicate


# ---------------------------------------------------------------------------
# Screenshots and theme (C4)
# ---------------------------------------------------------------------------
class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wintypes.DWORD),
        ("biWidth", wintypes.LONG),
        ("biHeight", wintypes.LONG),
        ("biPlanes", wintypes.WORD),
        ("biBitCount", wintypes.WORD),
        ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD),
        ("biXPelsPerMeter", wintypes.LONG),
        ("biYPelsPerMeter", wintypes.LONG),
        ("biClrUsed", wintypes.DWORD),
        ("biClrImportant", wintypes.DWORD),
    ]


def capture_window_png(hwnd, path):
    """Capture the window's rendered content (PrintWindow, PW_RENDERFULLCONTENT)."""
    if Image is None:
        return None
    rect = wintypes.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return None
    width = rect.right - rect.left
    height = rect.bottom - rect.top
    if width <= 0 or height <= 0:
        return None
    window_dc = user32.GetWindowDC(hwnd)
    memory_dc = gdi32.CreateCompatibleDC(window_dc)
    bitmap = gdi32.CreateCompatibleBitmap(window_dc, width, height)
    previous = gdi32.SelectObject(memory_dc, bitmap)
    try:
        if not user32.PrintWindow(hwnd, memory_dc, 2):  # PW_RENDERFULLCONTENT
            user32.PrintWindow(hwnd, memory_dc, 0)
        header = BITMAPINFOHEADER()
        header.biSize = ctypes.sizeof(BITMAPINFOHEADER)
        header.biWidth = width
        header.biHeight = -height
        header.biPlanes = 1
        header.biBitCount = 32
        header.biCompression = 0
        buffer = (ctypes.c_ubyte * (width * height * 4))()
        gdi32.GetDIBits(memory_dc, bitmap, 0, height, ctypes.byref(buffer),
                        ctypes.byref(header), 0)
        image = Image.frombuffer("RGBA", (width, height), bytes(buffer), "raw", "BGRA", 0, 1)
        image.save(path)
        return path
    except Exception as exc:  # noqa: BLE001
        log(f"  window capture failed: {type(exc).__name__}: {exc}")
        return None
    finally:
        gdi32.SelectObject(memory_dc, previous)
        gdi32.DeleteObject(bitmap)
        gdi32.DeleteDC(memory_dc)
        user32.ReleaseDC(hwnd, window_dc)


def image_stats(path):
    if Image is None or not path or not os.path.exists(path):
        return None
    try:
        with Image.open(path) as image:
            histogram = image.convert("L").histogram()
    except Exception as exc:  # noqa: BLE001
        log(f"  could not read {path}: {exc}")
        return None
    total = sum(histogram)
    if total == 0:
        return None
    mean = sum(index * count for index, count in enumerate(histogram)) / total
    variance = sum(((index - mean) ** 2) * count for index, count in enumerate(histogram)) / total
    return {"mean": mean, "stdev": variance ** 0.5}


PERSONALIZE_KEY = r"Software\Microsoft\Windows\CurrentVersion\Themes\Personalize"


def read_reg_dword(name):
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, PERSONALIZE_KEY) as key:
            value, _ = winreg.QueryValueEx(key, name)
            return int(value)
    except FileNotFoundError:
        return None
    except OSError as exc:
        log(f"  registry read of {name} failed: {exc}")
        return None


def write_reg_dword(name, value):
    with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, PERSONALIZE_KEY, 0, winreg.KEY_SET_VALUE) as key:
        winreg.SetValueEx(key, name, 0, winreg.REG_DWORD, int(value))


def restore_reg_value(name, original):
    if original is None:
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, PERSONALIZE_KEY, 0,
                                winreg.KEY_SET_VALUE) as key:
                winreg.DeleteValue(key, name)
        except FileNotFoundError:
            pass
    else:
        write_reg_dword(name, original)


def key_control_fingerprint(win, key_aids):
    """aid -> (name, control_type) for the named key controls that exist now."""
    wanted = set(key_aids)
    found = {}
    try:
        for element in win.descendants():
            try:
                aid = automation_id(element)
                if aid in wanted:
                    found[aid] = (element_name(element), control_type(element))
            except Exception:  # noqa: BLE001
                continue
    except Exception as exc:  # noqa: BLE001
        log(f"  key-control fingerprint walk failed: {type(exc).__name__}: {exc}")
    return found


def check_theme(win, cid, reg, ctx):
    high_contrast_on = False
    try:
        high_contrast_on = bool(get_high_contrast().dwFlags & HCF_HIGHCONTRASTON)
    except Exception:  # noqa: BLE001
        pass
    if high_contrast_on:
        reg.set(cid, "INCONCLUSIVE",
                "Windows high contrast is currently enabled, so the standard light/dark palettes are "
                "overridden and a theme change cannot be observed")
        return

    observations = {}
    original = read_reg_dword("AppsUseLightTheme")
    observations["apps_use_light_theme_before"] = original
    if original is None:
        target = 0
    else:
        target = 0 if original != 0 else 1
    observations["target"] = target

    base_shot = os.path.join(ctx.screenshots_dir, "theme-baseline.png")
    changed_shot = os.path.join(ctx.screenshots_dir, "theme-changed.png")
    capture_window_png(win.handle, base_shot)
    base_stats = image_stats(base_shot)
    observations["baseline_capture"] = base_stats
    if base_stats is None or base_stats["stdev"] < 1.0:
        reg.set(cid, "INCONCLUSIVE",
                "the captured window is uniform (or capture is unavailable), so a colour change cannot be "
                "judged from it; PrintWindow produced no usable rendering",
                observations)
        return

    key_aids = ["ProjectHeading", "ComposerBox", "SendButton", "StartButton", "StopButton",
                "SearchMessagesButton", "HermesStatus", "KiloStatus", "ClaudeStatus"]
    fingerprint_before = key_control_fingerprint(win, key_aids)
    observations["key_controls_before"] = fingerprint_before

    composer = H.find_by_aid(win, "ComposerBox")
    draft_before = element_value(composer) if composer is not None else ""
    draft_probe = draft_before or "theme probe draft"
    if composer is not None and not draft_before:
        set_text_value(composer, draft_probe)

    changed = False
    after_stats = None
    fingerprint_after = None
    draft_after = None
    write_failed = None
    try:
        try:
            write_reg_dword("AppsUseLightTheme", target)
        except OSError as exc:
            write_failed = f"{type(exc).__name__}: {exc}"
        if write_failed is None:
            for section in ("ImmersiveColorSet", "Personalize", ""):
                H.broadcast_setting_change(section)
            deadline = time.time() + 10.0
            while time.time() < deadline:
                time.sleep(0.5)
                capture_window_png(win.handle, changed_shot)
                stats = image_stats(changed_shot)
                if stats and abs(stats["mean"] - base_stats["mean"]) > 2.0:
                    changed = True
                    after_stats = stats
                    break
            if changed:
                fingerprint_after = key_control_fingerprint(win, key_aids)
                current_composer = H.find_by_aid(win, "ComposerBox")
                draft_after = element_value(current_composer) if current_composer is not None else ""
    finally:
        try:
            restore_reg_value("AppsUseLightTheme", original)
            for section in ("ImmersiveColorSet", "Personalize", ""):
                H.broadcast_setting_change(section)
        except OSError as exc:  # noqa: BLE001
            log(f"  RESTORING THE THEME SETTING FAILED: {exc}")
        restore_shot = os.path.join(ctx.screenshots_dir, "theme-restored.png")
        deadline = time.time() + 10.0
        restored_stats = None
        while time.time() < deadline:
            capture_window_png(win.handle, restore_shot)
            restored_stats = image_stats(restore_shot)
            if restored_stats and abs(restored_stats["mean"] - base_stats["mean"]) <= 1.5:
                break
            time.sleep(0.5)
        observations["restored_capture"] = restored_stats
        if not draft_before:
            current_composer = H.find_by_aid(win, "ComposerBox")
            if current_composer is not None:
                set_text_value(current_composer, "")

    observations.update({
        "changed": changed,
        "changed_capture": after_stats,
        "key_controls_after": fingerprint_after,
        "draft_before": draft_before,
        "draft_probe": draft_probe,
        "draft_after": draft_after,
    })

    if write_failed:
        reg.set(cid, "INCONCLUSIVE",
                f"the Windows theme value could not be written ({write_failed}); no change was attempted",
                observations)
        return
    if not changed:
        reg.set(cid, "INCONCLUSIVE",
                f"AppsUseLightTheme was set to {target} (read back) and WM_SETTINGCHANGE was broadcast, but the "
                f"captured window luminance stayed at {base_stats['mean']:.2f}; the harness cannot distinguish a "
                f"product that ignores the live change from a framework that did not observe the stimulus",
                observations)
        return
    lost = [aid for aid, value in fingerprint_before.items()
            if fingerprint_after is not None and fingerprint_after.get(aid) != value]
    draft_preserved = (draft_after == draft_probe)
    if lost or not draft_preserved:
        reg.set(cid, "FAIL",
                f"theme changed (mean {base_stats['mean']:.2f} -> {after_stats['mean']:.2f}) but "
                f"{'key controls changed: ' + ', '.join(lost) if lost else ''}"
                f"{'; ' if lost else ''}"
                f"{'the unsent draft was lost (' + repr(draft_before) + ' -> ' + repr(draft_after) + ')' if not draft_preserved else ''}",
                observations)
        return
    reg.set(cid, "PASS",
            f"the live light/dark change was followed (window mean luminance {base_stats['mean']:.2f} -> "
            f"{after_stats['mean']:.2f}), key accessible names and the unsent draft survived, and the setting was restored",
            observations)


# ---------------------------------------------------------------------------
# High contrast (C5)
# ---------------------------------------------------------------------------
SPI_GETHIGHCONTRAST = 0x0042
SPI_SETHIGHCONTRAST = 0x0043
HCF_HIGHCONTRASTON = 0x00000001


class HIGHCONTRAST(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("lpszDefaultScheme", wintypes.LPWSTR),
    ]


def get_high_contrast():
    state = HIGHCONTRAST()
    state.cbSize = ctypes.sizeof(HIGHCONTRAST)
    if not user32.SystemParametersInfoW(SPI_GETHIGHCONTRAST, state.cbSize,
                                       ctypes.byref(state), 0):
        raise ctypes.WinError(ctypes.get_last_error())
    return state


def set_high_contrast(state):
    state.cbSize = ctypes.sizeof(HIGHCONTRAST)
    # SPIF_SENDCHANGE makes Windows broadcast the change; the harness also
    # broadcasts explicitly, because the app observes AccessibilitySettings.
    if not user32.SystemParametersInfoW(SPI_SETHIGHCONTRAST, state.cbSize,
                                       ctypes.byref(state), 0x01):
        raise ctypes.WinError(ctypes.get_last_error())


def check_high_contrast(win, cid, reg, ctx):
    observations = {}
    try:
        original = get_high_contrast()
    except Exception as exc:  # noqa: BLE001
        reg.set(cid, "INCONCLUSIVE",
                f"the Windows high-contrast setting could not be read: {type(exc).__name__}: {exc}")
        return
    was_on = bool(original.dwFlags & HCF_HIGHCONTRASTON)
    observations["was_on"] = was_on
    # The pointer returned by SPI_GETHIGHCONTRAST is only valid until the next
    # SystemParametersInfo call, so copy the scheme text now and keep our own
    # buffer alive for every later Set call.
    scheme_text = original.lpszDefaultScheme or ""
    scheme_buffer = ctypes.create_unicode_buffer(scheme_text) if scheme_text else None

    def high_contrast_with_flags(flags):
        state = HIGHCONTRAST()
        state.dwFlags = flags
        if scheme_buffer is not None:
            state.lpszDefaultScheme = ctypes.cast(scheme_buffer, wintypes.LPWSTR)
        return state

    key_aids = ["ProjectHeading", "ComposerBox", "SendButton", "StartButton", "StopButton",
                "SearchMessagesButton"]
    fingerprint_before = key_control_fingerprint(win, key_aids)
    observations["key_controls_before"] = fingerprint_before

    baseline_shot = os.path.join(ctx.screenshots_dir, "high-contrast-baseline.png")
    capture_window_png(win.handle, baseline_shot)
    baseline_stats = image_stats(baseline_shot)
    observations["baseline_capture"] = baseline_stats

    applied = was_on
    stats = None
    fingerprint_after = {}
    visual_changed = was_on
    shot = os.path.join(ctx.screenshots_dir, "high-contrast.png")
    try:
        if not was_on:
            try:
                set_high_contrast(high_contrast_with_flags(original.dwFlags | HCF_HIGHCONTRASTON))
            except Exception as exc:  # noqa: BLE001
                reg.set(cid, "INCONCLUSIVE",
                        f"Windows refused to apply high contrast: {type(exc).__name__}: {exc}",
                        observations)
                return
            for section in ("Accessibility", "VisualEffects", ""):
                H.broadcast_setting_change(section)
            deadline = time.time() + 5.0
            while time.time() < deadline:
                try:
                    applied = bool(get_high_contrast().dwFlags & HCF_HIGHCONTRASTON)
                except Exception:  # noqa: BLE001
                    applied = False
                if applied:
                    break
                time.sleep(0.25)
            # A PASS must not be possible when the app never repainted: poll
            # the rendering for a visible change before judging the names.
            if applied and baseline_stats is not None:
                paint_deadline = time.time() + 5.0
                while time.time() < paint_deadline:
                    capture_window_png(win.handle, shot)
                    stats = image_stats(shot)
                    if stats and abs(stats["mean"] - baseline_stats["mean"]) > 1.0:
                        visual_changed = True
                        break
                    time.sleep(0.25)
        time.sleep(0.5)
        if stats is None:
            capture_window_png(win.handle, shot)
            stats = image_stats(shot)
        fingerprint_after = key_control_fingerprint(win, key_aids)
    finally:
        if not was_on:
            try:
                set_high_contrast(high_contrast_with_flags(original.dwFlags))
            except Exception as exc:  # noqa: BLE001
                log(f"  RESTORING HIGH CONTRAST FAILED: {type(exc).__name__}: {exc}")
            for section in ("Accessibility", "VisualEffects", ""):
                H.broadcast_setting_change(section)

    observations["applied"] = applied
    observations["capture"] = stats
    observations["visual_changed"] = visual_changed
    observations["key_controls_after"] = fingerprint_after

    if not applied:
        reg.set(cid, "INCONCLUSIVE",
                "high contrast was requested but the system setting did not read back as enabled",
                observations)
        return
    if not visual_changed:
        reg.set(cid, "INCONCLUSIVE",
                "the system high-contrast setting is enabled, but the window rendering did not change "
                "within 5 s (or no baseline capture was available), so the app's high-contrast palette "
                "was not proven to be in effect; the accessible names recorded are not evidence either way",
                observations)
        return
    lost = [aid for aid, value in fingerprint_before.items()
            if fingerprint_after.get(aid) != value]
    heading = fingerprint_after.get("ProjectHeading")
    text_present = bool(heading and heading[0].strip())
    if lost or not text_present:
        reg.set(cid, "FAIL",
                f"under high contrast the accessible tree changed: "
                f"{'lost/changed controls: ' + ', '.join(lost) if lost else ''}"
                f"{'; the project heading carries no text' if not text_present else ''}",
                observations)
        return
    mode = "already enabled; no transition was observed" if was_on else "applied and restored"
    reg.set(cid, "PASS",
            f"high contrast ({mode}): all {len(fingerprint_before)} key controls kept their accessible name "
            f"and control type, and the project heading text is present",
            observations)


# ---------------------------------------------------------------------------
# Reduced motion (C6)
# ---------------------------------------------------------------------------
SPI_GETCLIENTAREAANIMATION = 0x1042
SPI_SETCLIENTAREAANIMATION = 0x1043


def get_client_area_animation():
    value = wintypes.BOOL()
    if not user32.SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0,
                                       ctypes.byref(value), 0):
        raise ctypes.WinError(ctypes.get_last_error())
    return bool(value.value)


def set_client_area_animation(enabled, flags=0):
    """Sets the animation preference with the documented value form.

    Measured 2026-12-17: SPI_SETCLIENTAREAANIMATION takes the BOOL value as
    pvParam, not a pointer to it. A probe passing c_void_p(0) disabled the
    setting (SPI_GETCLIENTAREAANIMATION read back 0) and passing the original
    value restored it, while the previous pointer form (byref(BOOL)) passes a
    non-null pointer that the API reads as TRUE - so the old "disable" step
    actually enabled animation and the read-back could never agree.
    SPIF_UPDATEINIFILE | SPIF_SENDCHANGE (0x3) makes the change observable; the
    caller restores the original value in a finally block."""
    value = 1 if enabled else 0
    return bool(user32.SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0,
                                             ctypes.c_void_p(value), flags))


def parse_overlay_status(status):
    parsed = {}
    for part in (status or "").split(";"):
        if "=" in part:
            key, _, value = part.partition("=")
            parsed[key] = value
        elif part:
            parsed.setdefault("state", part)
    return parsed


def check_reduced_motion(win, cid, reg):
    observations = {}
    try:
        original = get_client_area_animation()
    except Exception as exc:  # noqa: BLE001
        reg.set(cid, "INCONCLUSIVE",
                f"the Windows animation setting could not be read: {type(exc).__name__}: {exc}")
        return
    observations["animations_before"] = original

    # Escape is a key press, so the foreground is established and recorded
    # before the overlay is opened or closed.
    foreground_ok, foreground_detail = establish_foreground(win)
    observations["foreground"] = foreground_detail
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"the OS foreground window could not be established ({foreground_detail}); "
                f"{H.describe_foreground_window()}",
                observations)
        return

    # Make sure the overlay starts closed.
    panel = H.find_by_aid(win, "MessageSearchPanel")
    if panel is not None and safe_visible(panel):
        H.send_key_to_window(win.handle, H.VK_ESCAPE)
        time.sleep(0.5)

    status = ""
    elapsed = None
    box_usable = False
    overlay_closed = False
    try:
        observations["set_ok"] = set_client_area_animation(False, flags=0x3)
        for section in ("VisualEffects", "Accessibility", ""):
            H.broadcast_setting_change(section)
        time.sleep(0.5)
        try:
            applied = (get_client_area_animation() is False)
        except Exception:  # noqa: BLE001
            applied = False
        observations["applied"] = applied
        if not applied:
            reg.set(cid, "INCONCLUSIVE",
                    "the Windows animation setting did not read back as disabled after "
                    "SPI_SETCLIENTAREAANIMATION (pointer form); the harness does not guess a second marshalling",
                    observations)
            return

        search_button = H.find_by_aid(win, "SearchMessagesButton")
        if search_button is None:
            reg.set(cid, "BLOCKED", "SearchMessagesButton was not found; the overlay cannot be opened")
            return
        invoked = invoke_control(search_button)
        observations["search_action_invoked"] = invoked
        if not invoked:
            reg.set(cid, "BLOCKED", "the search action could not be invoked; no overlay was opened")
            return
        started = time.time()
        deadline = started + 3.0
        while time.time() < deadline:
            panel = H.find_by_aid(win, "MessageSearchPanel")
            if panel is not None:
                status = H.get_item_status(panel)
                parsed = parse_overlay_status(status)
                size = parsed.get("size", "")
                if ("resting" in status and "animations=off" in status
                        and parsed.get("vis") == "Visible" and "x" in size):
                    width, _, height = size.partition("x")
                    try:
                        if float(width) > 0 and float(height) > 0:
                            break
                    except ValueError:
                        pass
            time.sleep(0.05)
        elapsed = time.time() - started

        query_box = find_typed_by_name(win, "Search query input", "Edit", retries=10)
        if query_box is not None:
            box_usable = set_text_value(query_box, "alpha")
        observations["query_box_value"] = element_value(query_box) if query_box is not None else ""

        H.send_key_to_window(win.handle, H.VK_ESCAPE)
        closed_deadline = time.time() + 3.0
        while time.time() < closed_deadline:
            panel = H.find_by_aid(win, "MessageSearchPanel")
            if panel is None or not safe_visible(panel):
                overlay_closed = True
                break
            time.sleep(0.05)
    finally:
        try:
            set_client_area_animation(original, flags=0x3)
        except Exception as exc:  # noqa: BLE001
            log(f"  RESTORING THE ANIMATION SETTING FAILED: {exc}")
        for section in ("VisualEffects", "Accessibility", ""):
            H.broadcast_setting_change(section)

    observations.update({
        "status": status,
        "elapsed_seconds": round(elapsed, 3) if elapsed is not None else None,
        "query_box_usable": box_usable,
        "overlay_closed": overlay_closed,
    })

    if "animations=on" in status:
        reg.set(cid, "INCONCLUSIVE",
                f"the OS animation setting read back as disabled, but the overlay reports "
                f"'{status}'; the app did not observe the change and the harness cannot attribute that "
                f"to the product or to the system notification",
                observations)
        return
    if ("resting" not in status or "animations=off" not in status
            or not box_usable or not overlay_closed):
        reg.set(cid, "FAIL",
                f"with animations disabled the overlay did not settle as resting and usable within "
                f"{elapsed:.2f}s (status={status!r}, query box usable={box_usable}, closed={overlay_closed})"
                if elapsed is not None else "the overlay was never observed",
                observations)
        return
    reg.set(cid, "PASS",
            f"with animations disabled the overlay was resting and animations=off after {elapsed:.2f}s, "
            f"its query box accepted text, and Escape closed it",
            observations)


# ---------------------------------------------------------------------------
# DPI (C7)
# ---------------------------------------------------------------------------
def check_dpi(win, cid, reg):
    hwnd = win.handle
    try:
        dpi = H.get_window_dpi(hwnd)
    except Exception as exc:  # noqa: BLE001
        reg.set(cid, "INCONCLUSIVE", f"window DPI could not be measured: {type(exc).__name__}: {exc}")
        return
    scale = dpi / 96.0
    original = wintypes.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(original))

    measurements = {}
    try:
        for target_w, target_h in ((640, 480), (520, 640)):
            label = f"{target_w}x{target_h}"
            try:
                H.resize_to_logical_client(WinHolder(hwnd), target_w, target_h)
                viewport = get_client_screen_viewport(hwnd)
                for aid in ("ComposerBox", "SendButton", "StartButton", "StopButton",
                            "SearchMessagesButton", "ProjectHeading"):
                    observed = H.observe_by_aid(win, aid)
                    if not observed.is_found:
                        # NOT_FOUND and UNAVAILABLE stay distinct: a failed scan
                        # is not evidence that the control is absent.
                        measurements[f"{label}:{aid}"] = observed.status
                        continue
                    control = observed.element
                    try:
                        info = H.verify_control_reachability(control, viewport, min_h=8)
                        measurements[f"{label}:{aid}"] = f"reachable {info['visible_w']}x{info['visible_h']}"
                    except Exception as exc:  # noqa: BLE001
                        measurements[f"{label}:{aid}"] = f"UNREACHABLE {exc}"
            except Exception as exc:  # noqa: BLE001
                measurements[label] = f"resize/measure failed: {exc}"
    finally:
        user32.MoveWindow(hwnd, original.left, original.top,
                          original.right - original.left, original.bottom - original.top, True)
        time.sleep(0.5)

    unreachable = [key for key, value in measurements.items()
                   if str(value).startswith(("UNREACHABLE", "MISSING", "UNAVAILABLE"))
                   or "failed" in str(value)]
    observations = {"dpi": dpi, "scale_percent": round(scale * 100, 1),
                    "measurements": measurements, "unreachable": unreachable}
    if dpi != 96:
        reg.set(cid, "INCONCLUSIVE",
                f"the window is at {dpi} DPI ({scale * 100:.0f} %); layout reachability at 100 % was not "
                f"measurable on this display and this harness does not change the display scale"
                + (f"; at the current scale these were not reachable: {', '.join(unreachable)}"
                   if unreachable else ""),
                observations)
        return
    if unreachable:
        reg.set(cid, "FAIL",
                f"at 100 % display scale (96 DPI) these controls were not reachable: {', '.join(unreachable)}",
                observations)
        return
    reg.set(cid, "PASS",
            f"at 100 % display scale (96 DPI) every key control stayed reachable at 640x480 and 520x640",
            observations)


# ---------------------------------------------------------------------------
# Command palette (C8, UXE-11)
# ---------------------------------------------------------------------------
def send_ctrl_key(vk_code):
    """Presses Ctrl plus one key with real input (SendInput).

    The application reads the modifier state through GetKeyState, which a
    posted WM_KEYDOWN does not update, so the palette shortcut cannot be
    exercised with the posted-key helper the Tab walk uses. The target is
    already foreground, so the input goes to it.
    """
    KEYEVENTF_KEYUP = 0x0002

    class KEYBDINPUT(ctypes.Structure):
        _fields_ = [("wVk", wintypes.WORD), ("wScan", wintypes.WORD),
                    ("dwFlags", wintypes.DWORD), ("time", wintypes.DWORD),
                    ("dwExtraInfo", ctypes.POINTER(ctypes.c_ulong))]

    class INPUT(ctypes.Structure):
        class _Input(ctypes.Union):
            # The union is as large as the largest INPUT member (MOUSEINPUT on
            # x64 is 32 bytes). Declaring only the keyboard member would make
            # sizeof(INPUT) too small and SendInput would read the array at the
            # wrong stride.
            _fields_ = [("ki", KEYBDINPUT), ("_padding", ctypes.c_byte * 32)]

        _anonymous_ = ("i",)
        _fields_ = [("type", wintypes.DWORD), ("i", _Input)]

    def key(vk, up=False):
        item = INPUT()
        item.type = 1  # INPUT_KEYBOARD
        item.ki.wVk = vk
        item.ki.dwFlags = KEYEVENTF_KEYUP if up else 0
        return item

    events = (INPUT * 4)(key(VK_CONTROL), key(vk_code), key(vk_code, True), key(VK_CONTROL, True))
    return user32.SendInput(4, events, ctypes.sizeof(INPUT))


def text_by_aid(win, aid):
    observed = H.observe_by_aid(win, aid)
    if not observed.is_found:
        return None
    return element_name(observed.element)


def check_command_palette(win, cid, reg):
    foreground_ok, foreground_detail = establish_foreground(win)
    observations = {"foreground": foreground_detail}
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"could not establish the OS foreground window ({foreground_detail}); "
                f"the palette shortcut cannot be delivered",
                observations)
        return

    def panel_visible():
        panel = H.find_by_aid(win, "CommandPalettePanel")
        return panel is not None and safe_visible(panel)

    sent = send_ctrl_key(VK_K)
    observations["send_input_events"] = sent
    deadline = time.time() + 4.0
    opened = False
    while time.time() < deadline:
        if panel_visible():
            opened = True
            break
        time.sleep(0.05)
    observations["opened_by_ctrl_k"] = opened
    if not opened:
        reg.set(cid, "FAIL", "Ctrl+K did not open the command palette within 4 s", observations)
        return

    query = H.observe_by_aid(win, "CommandPaletteQueryBox")
    query_name = element_name(query.element) if query.is_found else ""
    observations["query_found"] = query.is_found
    observations["query_name"] = query_name

    hint_initial = text_by_aid(win, "CommandPaletteHint")
    set_text_value(query.element, "stop")
    time.sleep(0.4)
    hint_matched = text_by_aid(win, "CommandPaletteHint")
    set_text_value(query.element, "zzzz-no-such-command")
    time.sleep(0.4)
    hint_unmatched = text_by_aid(win, "CommandPaletteHint")
    observations.update({"hint_initial": hint_initial, "hint_matched": hint_matched,
                         "hint_unmatched": hint_unmatched})

    H.send_key_to_window(win.handle, H.VK_ESCAPE)
    deadline = time.time() + 4.0
    closed = False
    while time.time() < deadline:
        if not panel_visible():
            closed = True
            break
        time.sleep(0.05)
    observations["closed_by_escape"] = closed

    problems = []
    if not query.is_found or query_name != "Command palette query":
        problems.append(f"query name {query_name!r}")
    if not hint_matched or "No command matches" in hint_matched:
        problems.append("a matching query produced no listed command")
    if hint_unmatched != "No command matches the query.":
        problems.append(f"an unmatched query did not say so ({hint_unmatched!r})")
    if not closed:
        problems.append("Escape did not close the palette")
    if problems:
        reg.set(cid, "FAIL", "command palette: " + "; ".join(problems), observations)
    else:
        reg.set(cid, "PASS",
                "Ctrl+K opened the palette, its query filtered to a match and to an explicit "
                "empty result, and Escape closed it", observations)


# ---------------------------------------------------------------------------
# Diff inspector (C9, UXE-03)
# ---------------------------------------------------------------------------
def check_diff_inspector(win, cid, reg):
    foreground_ok, foreground_detail = establish_foreground(win)
    observations = {"foreground": foreground_detail}
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"could not establish the OS foreground window ({foreground_detail})", observations)
        return

    def visible(aid):
        element = H.find_by_aid(win, aid)
        return element is not None and safe_visible(element)

    more = H.find_by_aid(win, "MoreProjectActionsButton")
    observations["more_actions_found"] = more is not None
    if more is None:
        reg.set(cid, "FAIL", "the more-actions button was not found", observations)
        return
    observations["menu_invoked"] = invoke_control(more)

    deadline = time.time() + 3.0
    item = None
    while time.time() < deadline:
        item = H.find_by_aid(win, "DiffInspectorMenuItem")
        if item is not None:
            break
        time.sleep(0.05)
    observations["menu_item_found"] = item is not None
    if item is None:
        reg.set(cid, "FAIL", "the Diff inspector menu item did not appear in the flyout", observations)
        return
    observations["item_invoked"] = invoke_control(item)

    deadline = time.time() + 5.0
    opened = False
    while time.time() < deadline:
        if visible("DiffInspectorPanel"):
            opened = True
            break
        time.sleep(0.05)
    observations["opened"] = opened
    if not opened:
        reg.set(cid, "FAIL", "the diff inspector sheet did not open within 5 s", observations)
        return

    status = text_by_aid(win, "DiffInspectorStatusText") or ""
    observations["status_text"] = status
    search = H.observe_by_aid(win, "SearchDiffBox")
    observations["search_found"] = search.is_found
    observations["search_name"] = element_name(search.element) if search.is_found else ""

    H.send_key_to_window(win.handle, H.VK_ESCAPE)
    deadline = time.time() + 4.0
    closed = False
    while time.time() < deadline:
        if not visible("DiffInspectorPanel"):
            closed = True
            break
        time.sleep(0.05)
    observations["closed_by_escape"] = closed

    problems = []
    if not status.strip():
        problems.append("the status line is empty")
    if not search.is_found or not observations["search_name"].strip():
        problems.append("the diff search box is missing or unnamed")
    if not closed:
        problems.append("Escape did not close the sheet")
    if problems:
        reg.set(cid, "FAIL", "diff inspector: " + "; ".join(problems), observations)
    else:
        reg.set(cid, "PASS",
                "the diff inspector opened from the more-actions menu, reported a status, exposed a named "
                "search box, and closed with Escape", observations)


# ---------------------------------------------------------------------------
# Menu-opened read-only sheets (C10 evidence timeline, C11 recovery inspector)
# ---------------------------------------------------------------------------
def check_research_request_entry(win, observations):
    """C13 extras: the research request entry is reachable and an empty
    question is refused in English without starting a run.

    The question is deliberately left empty: this suite never enters a real
    question and never starts a coding CLI."""
    problems = []
    question = H.find_by_aid(win, "ResearchQuestionBox")
    run = H.find_by_aid(win, "RunResearchButton")
    observations["question_box_present"] = question is not None
    observations["run_button_present"] = run is not None
    if question is None or run is None:
        problems.append("the research question box or the Run research button was not found")
        return problems

    observations["question_box_visible"] = safe_visible(question)
    observations["run_button_visible"] = safe_visible(run)
    observations["run_button_enabled"] = safe_enabled(run)
    if not safe_visible(question) or not safe_visible(run):
        problems.append("the research question box or the Run research button is not reachable")
        return problems
    if not safe_enabled(run):
        problems.append("the Run research button is not enabled before a run")
        return problems

    # The summary strip: six cells, each with its own label, always reachable
    # when the sheet is open. Values are set only from a projection, so they are
    # polled to a settled non-empty reading rather than sampled once.
    summary_cells = {
        "ResearchSummaryFindingsValue": "Findings",
        "ResearchSummarySourcesValue": "Sources",
        "ResearchSummarySharedSourcesValue": "Shared sources",
        "ResearchSummaryContradictionsValue": "Contradictions",
        "ResearchSummarySilentClisValue": "Silent CLIs",
        "ResearchSummaryVerifiedSourcesValue": "Verified sources",
    }
    strip = H.find_by_aid(win, "ResearchSummaryStrip")
    observations["summary_strip_present"] = strip is not None
    observations["summary_strip_visible"] = strip is not None and safe_visible(strip)
    if strip is None or not safe_visible(strip):
        problems.append("the research summary strip is missing or not reachable")

    def summary_readings():
        readings = {}
        for aid in summary_cells:
            element = H.find_by_aid(win, aid)
            text = ""
            if element is not None:
                text = (text_pattern_text(element) or "").strip()
            readings[aid] = (element, text)
        return readings

    deadline = time.time() + 15.0
    readings = summary_readings()
    while time.time() < deadline and any(
            element is None or not text for element, text in readings.values()):
        time.sleep(0.05)
        readings = summary_readings()
    for aid, label in summary_cells.items():
        element, text = readings[aid]
        observations[f"summary_{aid}"] = {
            "present": element is not None,
            "label": element_name(element) if element is not None else "",
            "value": text,
        }
        if element is None or not safe_visible(element):
            problems.append(f"the {label} summary cell is missing or not reachable")
            continue
        if element_name(element) != label:
            problems.append(
                f"the {label} summary cell is not labelled with its own name "
                f"({element_name(element)!r})")
        if not text:
            problems.append(f"the {label} summary cell never showed a settled value")

    # The empty state, for a project with no research records, states the exact
    # no-findings sentence. This suite never seeds research rows.
    exact_no_findings = "No research findings are recorded for this project."
    deadline = time.time() + 15.0
    empty_state = None
    empty_text = ""
    while time.time() < deadline:
        empty_state = H.find_by_aid(win, "ResearchViewerEmptyState")
        if empty_state is not None:
            empty_text = ((text_pattern_text(empty_state) or "").strip()
                          or (element_name(empty_state) or ""))
            if empty_text:
                break
        time.sleep(0.05)
    observations["empty_state_text"] = empty_text
    if empty_state is None:
        problems.append("the research empty state is not shown for a project with no research records")
    elif exact_no_findings not in empty_text:
        problems.append(
            f"the research empty state does not state the exact no-findings sentence ({empty_text!r})")

    # The status TextBlock carries an explicit accessible name, so its UIA Name
    # is constant; read the actual text through TextPattern instead.
    def status_text():
        element = H.find_by_aid(win, "ResearchViewerStatusText")
        if element is None:
            return ""
        return (text_pattern_text(element) or "").strip() or (element_name(element) or "")

    # Never risk starting real research: confirm the box is empty before Run.
    try:
        if getattr(question, "iface_value", None) is not None:
            question.iface_value.SetValue("")
    except Exception as exc:  # noqa: BLE001
        observations["question_clear_error"] = f"{type(exc).__name__}: {exc}"
    if element_value(question):
        problems.append("the research question box could not be confirmed empty; Run was not pressed")
        return problems

    status_before = status_text()
    if not invoke_control(run):
        problems.append("the Run research button could not be invoked")
        return problems

    # Poll the postcondition; never sample an asynchronous transition once.
    deadline = time.time() + 4.0
    status_after = status_before
    while time.time() < deadline:
        status_after = status_text()
        if "Enter a research question" in status_after:
            break
        time.sleep(0.05)
    observations["status_after_empty_run"] = status_after
    observations["run_button_enabled_after"] = safe_enabled(run)
    observations["question_value_after"] = element_value(question)

    if "Enter a research question" not in status_after:
        problems.append("an empty question did not produce the English refusal in the status text")
    if "Research is running" in status_after:
        problems.append("an empty question started a research run")
    if not safe_enabled(run):
        problems.append("the Run research button was left disabled after the refusal")
    if element_value(question):
        problems.append("the empty question box gained text")
    return problems


def check_menu_sheet(win, cid, reg, label, menu_item_aid, panel_aid, status_aid, while_open=None):
    foreground_ok, foreground_detail = establish_foreground(win)
    observations = {"foreground": foreground_detail, "label": label}
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"could not establish the OS foreground window ({foreground_detail})", observations)
        return

    def visible(aid):
        element = H.find_by_aid(win, aid)
        return element is not None and safe_visible(element)

    more = H.find_by_aid(win, "MoreProjectActionsButton")
    if more is None:
        reg.set(cid, "FAIL", f"{label}: the more-actions button was not found", observations)
        return
    invoke_control(more)

    deadline = time.time() + 3.0
    item = None
    while time.time() < deadline:
        item = H.find_by_aid(win, menu_item_aid)
        if item is not None:
            break
        time.sleep(0.05)
    if item is None:
        reg.set(cid, "FAIL", f"{label}: the menu item did not appear in the flyout", observations)
        return
    invoke_control(item)

    deadline = time.time() + 6.0
    opened = False
    while time.time() < deadline:
        if visible(panel_aid):
            opened = True
            break
        time.sleep(0.05)
    observations["opened"] = opened
    if not opened:
        reg.set(cid, "FAIL", f"{label}: the sheet did not open within 6 s", observations)
        return

    status = text_by_aid(win, status_aid) or ""
    observations["status_text"] = status

    # A sheet-specific check runs while the sheet is still open, before Escape,
    # and reports its own problems into the same verdict.
    extra_problems = []
    if while_open is not None:
        extra_problems = list(while_open(win, observations) or [])

    H.send_key_to_window(win.handle, H.VK_ESCAPE)
    deadline = time.time() + 4.0
    closed = False
    while time.time() < deadline:
        if not visible(panel_aid):
            closed = True
            break
        time.sleep(0.05)
    observations["closed_by_escape"] = closed

    problems = list(extra_problems)
    if not status.strip():
        problems.append("the status line is empty")
    if not closed:
        problems.append("Escape did not close the sheet")
    if problems:
        reg.set(cid, "FAIL", f"{label}: " + "; ".join(problems), observations)
    else:
        reg.set(cid, "PASS",
                f"{label}: the sheet opened from the more-actions menu, reported a status, and closed with Escape",
                observations)


# ---------------------------------------------------------------------------
# Composer keyboard mode (C12)
# ---------------------------------------------------------------------------
def check_composer_keyboard_mode(win, cid, reg):
    foreground_ok, foreground_detail = establish_foreground(win)
    observations = {"foreground": foreground_detail}
    if not foreground_ok:
        reg.set(cid, "BLOCKED",
                f"could not establish the OS foreground window ({foreground_detail})", observations)
        return

    composer = H.find_by_aid(win, "ComposerBox")
    toggle = H.find_by_aid(win, "ComposerShortcutHintButton")
    observations["composer_found"] = composer is not None
    observations["toggle_found"] = toggle is not None
    if composer is None or toggle is None:
        reg.set(cid, "FAIL", "the composer or its keyboard-mode control was not found", observations)
        return

    name_before = element_name(toggle)
    observations["mode_before"] = name_before
    enter_sends_before = "Enter sends" in name_before

    # Work in the accessibility mode (Enter inserts a newline) without losing
    # the user's own setting: toggle once if needed and restore in finally.
    changed_mode = False
    try:
        if enter_sends_before:
            invoke_control(toggle)
            changed_mode = True
            deadline = time.time() + 2.0
            while time.time() < deadline and element_name(toggle) == name_before:
                time.sleep(0.05)
        name_accessibility = element_name(toggle)
        observations["mode_in_use"] = name_accessibility

        set_text_value(composer, "mode probe")
        try:
            composer.set_focus()
        except Exception as exc:  # noqa: BLE001
            observations["composer_focus_error"] = f"{type(exc).__name__}: {exc}"
        text_before = element_value(composer)
        observations["text_before"] = text_before

        # Enter must insert a newline, not submit.
        H.send_key_to_window(win.handle, VK_RETURN)
        deadline = time.time() + 2.0
        text_after_enter = text_before
        while time.time() < deadline:
            text_after_enter = element_value(composer)
            if len(text_after_enter) > len(text_before):
                break
            time.sleep(0.05)
        observations["text_after_enter"] = text_after_enter
        enter_inserted_newline = len(text_after_enter) > len(text_before)

        # Ctrl+Enter must send: the composer clears once the send is adopted.
        send_ctrl_key(VK_RETURN)
        deadline = time.time() + 8.0
        text_after_ctrl_enter = text_after_enter
        while time.time() < deadline:
            text_after_ctrl_enter = element_value(composer)
            if not text_after_ctrl_enter:
                break
            time.sleep(0.1)
        observations["text_after_ctrl_enter"] = text_after_ctrl_enter
        ctrl_enter_sent = not text_after_ctrl_enter
    finally:
        if changed_mode:
            try:
                invoke_control(toggle)
            except Exception:  # noqa: BLE001
                pass
        try:
            set_text_value(composer, "")
        except Exception:  # noqa: BLE001
            pass

    observations["mode_restored"] = element_name(toggle) == name_before
    problems = []
    if not enter_inserted_newline:
        problems.append("Enter did not insert a newline in the accessibility mode")
    if not ctrl_enter_sent:
        problems.append("Ctrl+Enter did not send in the accessibility mode")
    if not observations["mode_restored"]:
        problems.append("the keyboard mode was not restored")
    if problems:
        reg.set(cid, "FAIL", "composer keyboard mode: " + "; ".join(problems), observations)
    else:
        reg.set(cid, "PASS",
                "in the Ctrl+Enter mode Enter inserted a newline and Ctrl+Enter sent the draft; the mode was restored",
                observations)


# ---------------------------------------------------------------------------
# Phase drivers
# ---------------------------------------------------------------------------
def run_guarded(reg, cid, function, *args, **kwargs):
    """Run one criterion's checks.

    An unexpected harness or UIA error blocks only that criterion: the rest of
    the run continues and every later criterion is still observed on its own.
    The error is recorded verbatim, never converted into a PASS."""
    try:
        function(*args, **kwargs)
    except Exception as exc:  # noqa: BLE001
        log(f"  {cid} observation raised {type(exc).__name__}: {exc}")
        reg.set(cid, "BLOCKED",
                f"the observation could not be completed: {type(exc).__name__}: {exc}")


def safe_visible(element):
    try:
        return bool(element.is_visible())
    except Exception:  # noqa: BLE001
        return False


def safe_enabled(element):
    try:
        return bool(element.is_enabled())
    except Exception:  # noqa: BLE001
        return False


def run_welcome_phase(args, ctx, reg):
    ctx.prepare_first_run_store()
    proc = launch_app(args.exe, ctx.store_first_run, ctx.trace_first_run)
    log(f"Launched Mayasaba.exe for the first-run Welcome screen (PID {proc.pid})")
    try:
        win = wait_for_main_window(proc.pid)
        if win is None:
            reg.block_remaining("the Welcome window never appeared", prefix="W")
            return
        log(f"Welcome window: {win.window_text()!r} HWND {win.handle}")
        establish_foreground(win)
        if H.poll_until(lambda: H.find_by_aid(win, "NextButton"), timeout=20.0) is None:
            reg.block_remaining("the Welcome controls never appeared", prefix="W")
            return

        run_guarded(reg, "W1", check_interactive_names, win, "W1", reg, "Welcome")
        run_guarded(reg, "W2", check_cli_status, win, "W2", reg, "welcome")
        run_guarded(reg, "W3", check_keyboard, win, "W3", reg, "Welcome", required=[
            ("Next", _match(name="Continue to project selection")),
            ("Skip", _match(name="Skip the introduction")),
        ])
    finally:
        stop_app(proc, "Welcome")


def run_selector_and_chat_phase(args, ctx, reg):
    ctx.prepare_store_copy()
    ctx.store_lock = H.acquire_store_lock(ctx.store_copy)
    log(f"Store lock held: {os.path.abspath(ctx.store_copy)}.harness.lock")

    proc = launch_app(args.exe, ctx.store_copy, ctx.trace_main)
    log(f"Launched Mayasaba.exe for the project selector and Chat (PID {proc.pid})")
    try:
        win = wait_for_main_window(proc.pid)
        if win is None:
            reg.block_remaining("the project selector window never appeared", prefix="S")
            reg.block_remaining("the project selector window never appeared", prefix="C")
            return
        log(f"Main window: {win.window_text()!r} HWND {win.handle}")
        establish_foreground(win)
        if H.poll_until(lambda: H.find_by_aid(win, "RecentProjectsFilterBox"), timeout=20.0) is None:
            reg.block_remaining("the Screen 2 controls never appeared", prefix="S")
            reg.block_remaining("the Screen 2 controls never appeared", prefix="C")
            return

        # ---- Screen 2 ----------------------------------------------------
        run_guarded(reg, "S1", check_interactive_names, win, "S1", reg, "Screen 2 project selector")
        run_guarded(reg, "S2", check_cli_status, win, "S2", reg, "selector")

        run_guarded(reg, "S3", check_keyboard, win, "S3", reg, "Screen 2 project selector", required=[
            ("project filter", _match(aid="RecentProjectsFilterBox", name="Filter recent projects")),
            ("open-existing-folder action", _match(name="Open an existing project folder")),
            ("create-project-folder action", _match(name="Create a new project folder")),
            ("project row", _match(name_prefix=("Open project ", "View history "))),
        ], extra_sequence=lambda: probe_list_with_arrow_keys(win, "RecentProjectsList"))

        # ---- Open the seeded project ------------------------------------
        row = find_typed_by_name(win, "Open project alpha", "Button")
        if row is None:
            reg.block_remaining("the 'Open project alpha' Button was not observed "
                                "(absent from the Control view, or UIA unavailable)", prefix="C")
            return
        invoke_control(row)
        composer = H.poll_until(lambda: H.find_by_aid(win, "ComposerBox"), timeout=30.0)
        if composer is None:
            reg.block_remaining("Chat did not open after invoking the alpha project row", prefix="C")
            return
        heading = H.find_by_aid(win, "ProjectHeading")
        log(f"Chat opened; project heading reads {element_name(heading)!r}")
        establish_foreground(win)

        # ---- Chat --------------------------------------------------------
        run_guarded(reg, "C1", check_interactive_names, win, "C1", reg, "Chat")
        run_guarded(reg, "C2", check_cli_status, win, "C2", reg, "chat")

        pause = H.find_by_aid(win, "PauseButton")
        resume = H.find_by_aid(win, "ResumeButton")
        projection = {
            "pause_present": pause is not None,
            "pause_visible": pause is not None and safe_visible(pause),
            "pause_enabled": pause is not None and safe_enabled(pause),
            "resume_present": resume is not None,
            "resume_visible": resume is not None and safe_visible(resume),
            "resume_enabled": resume is not None and safe_enabled(resume),
        }
        exposed = []
        if projection["pause_visible"] and projection["pause_enabled"]:
            exposed.append(("Pause", _match(aid="PauseButton", name="Pause")))
        if projection["resume_visible"] and projection["resume_enabled"]:
            exposed.append(("Resume", _match(aid="ResumeButton", name="Resume")))
        # Send is disabled for an empty composer by contract (a disabled control
        # is correctly not focusable), so reachability is asserted for the
        # enabled state: put one character in the draft, walk, then restore it.
        composer = H.find_by_aid(win, "ComposerBox")

        def enable_send():
            if composer is None:
                return
            try:
                composer.set_focus()
                composer.iface_value.SetValue("probe")
            except Exception as exc:  # noqa: BLE001
                log(f"  could not enable Send for the walk: {type(exc).__name__}: {exc}")

        def restore_composer():
            if composer is None:
                return
            try:
                composer.iface_value.SetValue("")
            except Exception as exc:  # noqa: BLE001
                log(f"  could not restore the composer: {type(exc).__name__}: {exc}")

        run_guarded(reg, "C3", check_keyboard, win, "C3", reg, "Chat", required=[
            ("composer", _match(aid="ComposerBox", name="Chat message")),
            ("Send", _match(aid="SendButton", name_prefix="Send")),
            ("Start", _match(aid="StartButton", name="Start")),
            ("Stop", _match(aid="StopButton", name="Stop")),
            ("search", _match(aid="SearchMessagesButton", name="Search saved user messages")),
        ] + exposed, max_tabs=200, context=projection, setup=enable_send, teardown=restore_composer)

        run_guarded(reg, "C4", check_theme, win, "C4", reg, ctx)
        run_guarded(reg, "C5", check_high_contrast, win, "C5", reg, ctx)
        run_guarded(reg, "C6", check_reduced_motion, win, "C6", reg)
        run_guarded(reg, "C7", check_dpi, win, "C7", reg)
        run_guarded(reg, "C8", check_command_palette, win, "C8", reg)
        run_guarded(reg, "C9", check_diff_inspector, win, "C9", reg)
        run_guarded(reg, "C10", check_menu_sheet, win, "C10", reg, "Evidence timeline",
                    "EvidenceTimelineMenuItem", "EvidenceTimelinePanel", "EvidenceTimelineStatusText")
        run_guarded(reg, "C11", check_menu_sheet, win, "C11", reg, "Recovery inspector",
                    "RecoveryInspectorMenuItem", "RecoveryInspectorPanel", "RecoveryInspectorStatusText")
        run_guarded(reg, "C12", check_composer_keyboard_mode, win, "C12", reg)
        run_guarded(reg, "C13", check_menu_sheet, win, "C13", reg, "Research findings",
                    "ResearchViewerMenuItem", "ResearchViewerPanel", "ResearchViewerStatusText",
                    while_open=check_research_request_entry)
        run_guarded(reg, "C14", check_menu_sheet, win, "C14", reg, "Council comparison",
                    "CouncilComparisonMenuItem", "CouncilComparisonPanel", "CouncilComparisonStatusText")
    finally:
        stop_app(proc, "Main")


# ---------------------------------------------------------------------------
# Manifest and exit
# ---------------------------------------------------------------------------
def write_manifest(ctx, reg, identity, environment):
    counts = reg.counts()
    manifest = {
        "harness": os.path.abspath(__file__),
        "artifact_identity": identity,
        "environment": environment,
        "criteria": reg.records,
        "summary": {
            "counts": counts,
            "complete": counts.get("FAIL", 0) == 0 and counts.get("BLOCKED", 0) == 0,
        },
    }
    with open(ctx.manifest_file, "w", encoding="utf-8") as handle:
        json.dump(manifest, handle, indent=2)
    log(f"Manifest written: {ctx.manifest_file}")


def exit_code(reg, strict):
    counts = reg.counts()
    if counts.get("FAIL", 0) or counts.get("BLOCKED", 0):
        return 1
    if strict and counts.get("INCONCLUSIVE", 0):
        return 1
    return 0


def parse_args(argv):
    parser = argparse.ArgumentParser(
        description="Native accessibility acceptance harness (theme, high contrast, reduced motion, "
                    "keyboard, UIA semantics, DPI).")
    parser.add_argument("--exe", default=DEFAULT_EXE,
                        help="Mayasaba.exe to drive (default: the Release build path)")
    parser.add_argument("--store", default=DEFAULT_STORE_FIXTURE,
                        help="Seeded store to COPY for the run; the source is never modified "
                             "(default: the multi_test fixture backup)")
    parser.add_argument("--evidence-dir", default=DEFAULT_EVIDENCE_DIR,
                        help="Fresh directory for this run's log, manifest, screenshots and store copy")
    parser.add_argument("--strict", action="store_true",
                        help="Treat INCONCLUSIVE criteria as a non-zero exit")
    return parser.parse_args(argv)


def main(argv=None):
    global _LOG_HANDLE
    args = parse_args(sys.argv[1:] if argv is None else argv)
    args.exe = os.path.abspath(args.exe)
    H.apply_cli_overrides(["--exe", args.exe, "--store", args.store,
                           "--evidence-dir", args.evidence_dir])

    ctx = RunContext(args.evidence_dir, args.store)
    try:
        ctx.prepare()
    except RuntimeError as exc:
        sys.stderr.write(f"FATAL: {exc}\n")
        return 1

    reg = VerdictRegistry(CRITERIA)
    identity = {}
    environment = {}
    try:
        _LOG_HANDLE = open(ctx.log_file, "w", encoding="utf-8")
        log("=" * 78)
        log("MAYASABA NATIVE ACCESSIBILITY ACCEPTANCE (UX contract M1)")
        log("=" * 78)
        log(f"Executable: {args.exe}")
        log(f"Store source: {args.store}")
        log(f"Evidence: {ctx.evidence_dir}")

        identity = record_artifact_identity(args.exe, args.store, ctx)
        if identity["executable_sha256"] == "MISSING":
            reg.block_remaining(f"executable not found: {args.exe}")
        else:
            stale_ok, stale_detail = kill_stale_instances()
            environment["stale_instances"] = stale_detail
            if not stale_ok:
                reg.block_remaining(f"a stale Mayasaba.exe could not be excluded: {stale_detail}")
            else:
                run_welcome_phase(args, ctx, reg)
                run_selector_and_chat_phase(args, ctx, reg)
    except Exception as exc:  # noqa: BLE001
        log(f"UNEXPECTED HARNESS ERROR: {type(exc).__name__}: {exc}")
        import traceback
        traceback.print_exc()
        reg.block_remaining(f"the harness stopped on an unexpected error: {type(exc).__name__}: {exc}")
    finally:
        ctx.release()
        write_manifest(ctx, reg, identity, environment)

    counts = reg.counts()
    log("=" * 78)
    log("ACCESSIBILITY ACCEPTANCE SUMMARY")
    log("=" * 78)
    for cid in reg.order:
        record = reg.records[cid]
        log(f"  {cid:<3} {reg.names[cid]:<32} [{record['verdict']:<12}] {record['details']}")
    log("-" * 78)
    log(f"  Total: {len(reg.order)} | Passed: {counts.get('PASS', 0)} | "
        f"Inconclusive: {counts.get('INCONCLUSIVE', 0)} | Failed: {counts.get('FAIL', 0)} | "
        f"Blocked: {counts.get('BLOCKED', 0)} | N/A: {counts.get('NOT_APPLICABLE', 0)}")
    if _LOG_HANDLE is not None:
        try:
            _LOG_HANDLE.close()
        except Exception:  # noqa: BLE001
            pass
        _LOG_HANDLE = None
    return exit_code(reg, args.strict)


if __name__ == "__main__":
    sys.exit(main())
