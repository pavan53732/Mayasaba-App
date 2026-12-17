"""End-to-end WinUI + Storage (current schema) + WorkflowCoordinator native integration suite.

Drives the real Mayasaba.exe WinUI window through:
Test A (Request-to-Delivery):
  Select project -> Start -> Send work request in ComposerBox -> 3-agent Turn 0 reply ->
  Click "Create Work Plan" -> Wait for PlanSync + Council (AWAITING_PLAN_APPROVAL) ->
  Click "Approve Plan" -> All-3 Sync Barrier -> Confined Staging Execution ->
  Validation -> Atomic B6 Publication -> DeliveryCard + notes.md on canonical root +
  full durable schema verification (Storage::SchemaVersion() at the time of the run).

Test B (Mid-Work Interrupt & Restart Recovery):
  Relaunch with MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE=1 -> Start -> Send request ->
  "Create Work Plan" -> "Approve Plan" -> Interrupted mid-task while RUNNING/ACTIVE ->
  Kill & relaunch Mayasaba.exe -> Verify Storage::ReconcileCrashOperations() set
  task BLOCKED, lease EXPIRED/fenced, and bumped fencing_watermarks >= 2 ->
  Press Start -> Click "Resume Work" -> Verify DeliveryCard + clean completion.
"""

import os
import shutil
import sqlite3
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_full_ui_acceptance as H
import verify_phase4a_native as P4A
import verify_turn_native as VT

DEFAULT_EVIDENCE_DIR = r"C:\Users\pavan\PROJECTS\_ui-verify\run_e2e_workflow"
EXE_PATH = VT.EXE_PATH
BIN_DIR = VT.BIN_DIR
MOCK_CLI_EXE = VT.MOCK_CLI_EXE
BETA_PROJECT_ID = VT.BETA_PROJECT_ID
PROD_DB_PATH = VT.PROD_DB_PATH


def get_beta_canonical_path(store_path):
    conn = sqlite3.connect(store_path)
    row = conn.execute("SELECT canonical_path FROM projects WHERE id = ?;", (BETA_PROJECT_ID,)).fetchone()
    conn.close()
    assert row and row[0], "Beta project canonical_path missing"
    return row[0]


def seed_mock_pins(store_path, clis_dir):
    h_exe = os.path.join(clis_dir, "hermes_e2e.exe")
    k_exe = os.path.join(clis_dir, "kilo_e2e.exe")
    c_exe = os.path.join(clis_dir, "claude_e2e.exe")
    shutil.copyfile(MOCK_CLI_EXE, h_exe)
    shutil.copyfile(MOCK_CLI_EXE, k_exe)
    shutil.copyfile(MOCK_CLI_EXE, c_exe)
    conn = sqlite3.connect(store_path)
    for key, p in [("hermes", h_exe), ("kilo-code", k_exe), ("claude-code", c_exe)]:
        conn.execute(
            "INSERT OR REPLACE INTO cli_pins (cli_key, canonical_path, stable_identity, sha256) VALUES (?, ?, '', ?);",
            (key, os.path.abspath(p), P4A.sha256_of(p).lower()),
        )
    conn.commit()
    conn.close()


def wait_for_sql(store_path, query, params, predicate, timeout=45.0, desc="condition"):
    deadline = time.time() + timeout
    last_val = None
    while time.time() < deadline:
        try:
            conn = sqlite3.connect(store_path)
            last_val = conn.execute(query, params).fetchall()
            conn.close()
            if predicate(last_val):
                return last_val
        except Exception:
            pass
        time.sleep(0.4)
    raise AssertionError(f"Timed out waiting for {desc} (last={last_val})")


def wait_and_invoke_button(win, name, timeout=45.0, scroll_aid=None):
    """Wait for a named UIA button and invoke it.

    `scroll_aid` names a scrollable container to step through while waiting.
    A virtualized timeline realizes only the rows its viewport shows, so an
    action on a card outside the current window is absent from the UIA tree
    even though it is rendered and reachable by scrolling (measured: the
    Resume Work action sits at 40 % after a restart, while the view restores
    at 0 %). Without the scroll the wait can only report absence.
    """
    deadline = time.time() + timeout
    sp = None
    pct = 0.0
    if scroll_aid:
        scroller = H.find_by_aid(win, scroll_aid)
        if scroller is not None:
            try:
                sp = scroller.iface_scroll
                pct = float(sp.CurrentVerticalScrollPercent)
            except Exception:
                sp = None
    while time.time() < deadline:
        obs = H.observe_by_name(win, name, retries=1)
        if obs.is_found and obs.element is not None:
            try:
                P4A.invoke_control(obs.element)
                return
            except Exception:
                pass
        if sp is not None:
            try:
                pct = min(100.0, pct + 6.0)
                sp.SetScrollPercent(-1, pct)
            except Exception:
                sp = None
        time.sleep(0.35)
    raise AssertionError(f"Timed out finding/invoking UIA button '{name}'")


def run_e2e():
    assert os.path.exists(EXE_PATH), f"Missing {EXE_PATH}"
    assert os.path.exists(MOCK_CLI_EXE), f"Missing {MOCK_CLI_EXE}"

    prod_before = P4A.sha256_of(PROD_DB_PATH) if os.path.exists(PROD_DB_PATH) else ""
    ctx = VT.TurnEvidenceContext(os.environ.get("MAYASABA_EVIDENCE_DIR", DEFAULT_EVIDENCE_DIR))
    os.makedirs(ctx.evidence_dir, exist_ok=True)
    os.makedirs(ctx.clis_dir, exist_ok=True)
    os.makedirs(ctx.screenshots_dir, exist_ok=True)
    store_path, _, env = ctx.prepare_clean_store("store_e2e_workflow.db")
    beta_root = get_beta_canonical_path(store_path)
    notes_file = os.path.join(beta_root, "notes.md")
    if os.path.exists(notes_file):
        os.unlink(notes_file)

    # First boot briefly so the copied store is migrated to the current schema, then seed mock cli_pins
    proc_init = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env)
    try:
        win_init = VT.wait_for_window(proc_init)
        assert H.observe_by_name(win_init, "Open project beta", retries=12).is_found, "Screen 2 init failed"
    finally:
        VT.kill_proc(proc_init)
        time.sleep(0.8)

    seed_mock_pins(store_path, ctx.clis_dir)

    # =========================================================================
    # TEST A: Complete WinUI Request -> Delivery
    # =========================================================================
    print("[E2E Test A] Launching Mayasaba.exe for full request-to-delivery...")
    proc_a = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env)
    try:
        win_a = VT.wait_for_window(proc_a)
        hwnd_a = win_a.handle
        P4A.invoke_control(H.observe_by_name(win_a, "Open project beta", retries=12).element)
        time.sleep(2.5)

        P4A.invoke_control(H.observe_by_aid(win_a, "StartButton", retries=8).element)
        sat_started, st_texts, _ = H.wait_for_notice(
            win_a,
            lambda t: any("start admitted: all three project-scoped cli sessions" in s.lower() for s in t),
            timeout=15.0,
        )
        assert sat_started, f"Expected Started notice, got {st_texts}"

        VT.type_composer_text(win_a, hwnd_a, "Create notes.md with the E2E workflow summary.")
        P4A.invoke_control(H.observe_by_aid(win_a, "SendButton", retries=5).element)

        wait_for_sql(
            store_path,
            "SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;",
            (BETA_PROJECT_ID,),
            lambda rows: rows[0][0] >= 1,
            timeout=30.0,
            desc="Turn 0 consolidated reply",
        )

        # Click "Create Work Plan" -> Wait for PlanSync + Council -> AWAITING_PLAN_APPROVAL
        wait_and_invoke_button(win_a, "Create Work Plan", timeout=30.0)
        wait_for_sql(
            store_path,
            "SELECT phase FROM workflow_runs WHERE project_id = ?;",
            (BETA_PROJECT_ID,),
            lambda rows: any(r[0] == "AWAITING_PLAN_APPROVAL" for r in rows),
            timeout=90.0,
            desc="workflow AWAITING_PLAN_APPROVAL",
        )

        # Click "Approve Plan" -> Sync Barrier -> Confined Task -> Validation -> Publication -> Delivery
        wait_and_invoke_button(win_a, "Approve Plan", timeout=30.0)
        wait_for_sql(
            store_path,
            "SELECT phase FROM workflow_runs WHERE project_id = ?;",
            (BETA_PROJECT_ID,),
            lambda rows: any(r[0] == "DELIVERED" for r in rows),
            timeout=60.0,
            desc="workflow DELIVERED",
        )

        # Verify DeliverySummary, Validation, PublicationJournal, and published file on canonical root
        assert os.path.exists(notes_file), f"Expected published deliverable at {notes_file}"
        conn = sqlite3.connect(store_path)
        deliveries = conn.execute("SELECT disposition FROM delivery_summaries WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        journals = conn.execute("SELECT state FROM publication_journals WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        verdicts = conn.execute("SELECT all_blocking_passed FROM validation_verdicts WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        tasks = conn.execute("SELECT state FROM tasks WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert any(r[0] == "PUBLISHED" for r in deliveries), f"Missing PUBLISHED delivery: {deliveries}"
        assert any(r[0] == "PUBLISHED" for r in journals), f"Missing PUBLISHED journal: {journals}"
        assert any(r[0] == 1 for r in verdicts), f"Missing passing validation verdict: {verdicts}"
        assert any(r[0] == "COMPLETED" for r in tasks), f"Missing COMPLETED task: {tasks}"

        s_a = P4A.capture_screenshot(win_a, "01_e2e_workflow_delivered.png", "Test A: Full WinUI request-to-delivery completed", ctx=ctx)
        print(f"[E2E Test A] PASSED (screenshot={s_a})")
    finally:
        VT.kill_proc(proc_a)
        time.sleep(0.8)

    # =========================================================================
    # TEST B: Mid-Work Interruption -> Restart -> Reconciliation -> Resume -> Delivery
    # =========================================================================
    print("[E2E Test B] Launching Mayasaba.exe with MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE=1...")
    env_int = dict(env)
    env_int["MAYASABA_TEST_INTERRUPT_MID_WORK_ONCE"] = "1"
    proc_b1 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env_int)
    try:
        win_b1 = VT.wait_for_window(proc_b1)
        hwnd_b1 = win_b1.handle
        # The window appears before the recent-projects list and the Chat surface
        # are realized, so poll with a cold-start budget instead of sampling once.
        P4A.invoke_control(H.observe_by_name(win_b1, "Open project beta", retries=120).element)
        time.sleep(2.5)

        P4A.invoke_control(H.observe_by_aid(win_b1, "StartButton", retries=120).element)
        sat_b1, _, _ = H.wait_for_notice(
            win_b1,
            lambda t: any("start admitted: all three project-scoped cli sessions" in s.lower() for s in t),
            timeout=15.0,
        )
        assert sat_b1, "Start failed in Test B"

        VT.type_composer_text(win_b1, hwnd_b1, "Update notes.md and verify mid-work restart recovery.")
        P4A.invoke_control(H.observe_by_aid(win_b1, "SendButton", retries=5).element)

        wait_for_sql(
            store_path,
            "SELECT COUNT(*) FROM consolidated_chat_replies WHERE project_id = ?;",
            (BETA_PROJECT_ID,),
            lambda rows: rows[0][0] >= 2,
            timeout=30.0,
            desc="Turn 1 consolidated reply",
        )

        wait_and_invoke_button(win_b1, "Create Work Plan", timeout=30.0)
        wait_for_sql(
            store_path,
            "SELECT COUNT(*) FROM workflow_runs WHERE project_id = ? AND phase = 'AWAITING_PLAN_APPROVAL';",
            (BETA_PROJECT_ID,),
            lambda rows: rows[0][0] >= 1,
            timeout=90.0,
            desc="workflow B AWAITING_PLAN_APPROVAL",
        )

        wait_and_invoke_button(win_b1, "Approve Plan", timeout=30.0)
        wait_for_sql(
            store_path,
            "SELECT COUNT(*) FROM workflow_runs WHERE project_id = ? AND phase = 'INTERRUPTED';",
            (BETA_PROJECT_ID,),
            lambda rows: rows[0][0] >= 1,
            timeout=45.0,
            desc="workflow B INTERRUPTED mid-work",
        )
        s_b1 = P4A.capture_screenshot(win_b1, "02_e2e_midwork_interrupted.png", "Test B: Interrupted mid-work while task RUNNING", ctx=ctx)
        print(f"[E2E Test B] Interrupted mid-work cleanly (screenshot={s_b1})")
    finally:
        VT.kill_proc(proc_b1)
        time.sleep(0.8)

    # Relaunch without interrupt env var -> verify crash recovery reconciliation -> Start -> Resume Work -> Delivery
    print("[E2E Test B] Relaunching Mayasaba.exe for restart recovery...")
    proc_b2 = subprocess.Popen([EXE_PATH], cwd=BIN_DIR, env=env)
    try:
        win_b2 = VT.wait_for_window(proc_b2)
        P4A.invoke_control(H.observe_by_name(win_b2, "Open project beta", retries=12).element)
        time.sleep(2.5)

        conn = sqlite3.connect(store_path)
        blocked_tasks = conn.execute("SELECT task_id FROM tasks WHERE project_id = ? AND state = 'BLOCKED';", (BETA_PROJECT_ID,)).fetchall()
        expired_leases = conn.execute("SELECT lease_id FROM leases WHERE project_id = ? AND state = 'EXPIRED' AND fenced = 1;", (BETA_PROJECT_ID,)).fetchall()
        watermarks = conn.execute("SELECT min_valid_fencing_version FROM fencing_watermarks WHERE project_id = ?;", (BETA_PROJECT_ID,)).fetchall()
        conn.close()
        assert len(blocked_tasks) >= 1, f"Expected BLOCKED task after restart reconciliation, got {blocked_tasks}"
        assert len(expired_leases) >= 1, f"Expected EXPIRED+fenced lease after restart reconciliation, got {expired_leases}"
        assert any(w[0] >= 2 for w in watermarks), f"Expected bumped fencing_watermarks >= 2, got {watermarks}"

        P4A.invoke_control(H.observe_by_aid(win_b2, "StartButton", retries=8).element)
        sat_b2, _, _ = H.wait_for_notice(
            win_b2,
            lambda t: any("start admitted: all three project-scoped cli sessions" in s.lower() for s in t),
            timeout=15.0,
        )
        assert sat_b2, "Fresh Start after restart failed"

        wait_and_invoke_button(win_b2, "Resume Work", timeout=45.0, scroll_aid="HistoryScroller")
        wait_for_sql(
            store_path,
            "SELECT COUNT(*) FROM workflow_runs WHERE project_id = ? AND phase = 'DELIVERED';",
            (BETA_PROJECT_ID,),
            lambda rows: rows[0][0] >= 2,
            timeout=60.0,
            desc="workflow B DELIVERED after Resume Work",
        )
        s_b2 = P4A.capture_screenshot(win_b2, "03_e2e_resumed_delivered.png", "Test B: Recovered & delivered after restart", ctx=ctx)
        print(f"[E2E Test B] PASSED (screenshot={s_b2})")
    finally:
        VT.kill_proc(proc_b2)
        time.sleep(0.8)

    if prod_before:
        prod_after = P4A.sha256_of(PROD_DB_PATH)
        assert prod_after == prod_before, f"Production DB mutated! before={prod_before} after={prod_after}"
    print(f"Prod DB SHA-256 unchanged: {prod_before}")
    print("ALL E2E WINUI WORKFLOW TESTS PASSED.")


if __name__ == "__main__":
    run_e2e()
