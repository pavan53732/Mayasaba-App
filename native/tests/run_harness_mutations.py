"""Run the historical and Phase 4A harness/C++ mutations in an isolated committed snapshot."""

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import uuid


@dataclass(frozen=True)
class Mutation:
    name: str
    path: str
    content: bytes
    test: str
    expected: str
    kind: str = "python"


def replace_once(data, needle, replacement):
    count = data.count(needle)
    if count != 1:
        raise ValueError(f"Mutation anchor must occur once; found {count}: {needle!r}")
    return data.replace(needle, replacement, 1)


def normalize_eol(data, anchor):
    if b"\r\n" in data:
        return anchor.replace(b"\n", b"\r\n")
    return anchor


def mutations(original):
    acceptance = "native/tests/test_full_ui_acceptance.py"
    cpp = "native/Mayasaba/MainWindow.xaml.cpp"
    storage = "native/Mayasaba/Storage.cpp"
    xaml = "native/Mayasaba/App.xaml"
    guard = b"if returned or not (paging_bound or selection_attempted):"
    branch = normalize_eol(
        original[cpp],
        b"if (selectorContext_ == SelectorContext::FirstRun)\n"
        b"        {\n            ShowWelcome();\n            e.Handled(true);\n"
        b"            return;\n        }",
    )
    switching = normalize_eol(
        original[cpp],
        b"if (selectorContext_ == SelectorContext::Switching && !activeProject_.empty())\n"
        b"        {\n            OnCancelSwitch(nullptr, nullptr);\n"
        b"            e.Handled(true);\n            return;\n        }",
    )
    first_run_removed = replace_once(original[cpp], branch, b"// mutation: remove FirstRun Escape")
    swapped = replace_once(
        original[cpp], switching,
        switching.replace(b"OnCancelSwitch(nullptr, nullptr);", b"ShowWelcome();"),
    )
    swapped = replace_once(
        swapped, branch, branch.replace(b"ShowWelcome();", b"OnCancelSwitch(nullptr, nullptr);"),
    )
    key = b'x:Key="MayasabaPrimaryAction"'
    if original[xaml].count(key) != 1:
        raise ValueError("Primary action style must have one declaration")
    key_at = original[xaml].index(key)
    start = original[xaml].rfind(b"<Style", 0, key_at)
    end = original[xaml].index(b"</Style>", key_at) + len(b"</Style>")
    style = original[xaml][start:end]
    disabled = re.compile(rb'<VisualState x:Name="Disabled">.*?</VisualState>', re.DOTALL)
    if len(disabled.findall(style)) != 1:
        raise ValueError("Primary action style must have exactly one Disabled block")
    changed_style = disabled.sub(b"<!-- mutation: omit Disabled state -->", style, count=1)

    # Phase 4A mutations
    refusal_anchor = normalize_eol(
        original[cpp],
        b"pendingAttemptId_ = submission; pendingAttemptProject_ = id; pendingAttemptBody_ = text;\n"
        b"            ComposerBox().IsReadOnly(true);\n"
        b"            UpdateComposerState();",
    )
    premature_dock = replace_once(
        original[cpp],
        refusal_anchor,
        refusal_anchor + normalize_eol(original[cpp], b"\n            ShowChat();"),
    )

    # `submission_id` is declared UNIQUE in both the contributions DDL and the
    # chat_turns DDL (chat_turns gained its own column in the integrated schema).
    # The oracle this mutation targets reads the contributions DDL only
    # (`test_harness_oracles.test_ux10_ux29_lost_receipt_idempotent_reconciliation`
    # parses from "CREATE TABLE IF NOT EXISTS contributions(" to the next `");`),
    # so the anchor carries the following column to name that constraint exactly
    # rather than whichever UNIQUE declaration happens to come first.
    unique_anchor = b"submission_id TEXT NOT NULL UNIQUE, body TEXT NOT NULL,"
    schema_non_unique = replace_once(
        original[storage],
        unique_anchor,
        b"submission_id TEXT NOT NULL, body TEXT NOT NULL,",
    )

    ready_anchor = normalize_eol(
        original[cpp],
        b"if (att.status != mayasaba::AttachmentStatus::Ready)\n"
        b"            {\n"
        b"                ShowNotice(L\"Cannot send: one or more attachments require attention",
    )
    bypass_ready = replace_once(
        original[cpp],
        ready_anchor,
        ready_anchor.replace(b"if (att.status != mayasaba::AttachmentStatus::Ready)",
                             b"if (false && att.status != mayasaba::AttachmentStatus::Ready)"),
    )

    draft_guard_anchor = b"if (ComposerBox().Text() != targetDraft)"
    bypass_draft_guard = replace_once(
        original[cpp],
        draft_guard_anchor,
        b"if (true || ComposerBox().Text() != targetDraft)",
    )

    already_committed_anchor = normalize_eol(
        original[storage],
        b"if (alreadyCommitted)\n"
        b"            {\n"
        b"                if (storedProject!=id || storedBody!=body)",
    )
    bypass_already_committed = replace_once(
        original[storage],
        already_committed_anchor,
        already_committed_anchor.replace(b"if (alreadyCommitted)", b"if (false && alreadyCommitted)"),
    )

    return [
        Mutation("selection_attempt", acceptance,
                 replace_once(original[acceptance], guard, b"if returned or not paging_bound:"),
                 "test_phase3b_selection_attempt_unconfirmed_restoration_failure_preserves_rows",
                 "dependent phases must be stopped when restoration fails after selection attempt"),
        Mutation("return_to_alpha", acceptance,
                 replace_once(original[acceptance], guard, b"if True:"),
                 "test_phase3b_cleanup_releases_held_load_and_preserves_rows_on_alpha_failure",
                 "dependent phases must be stopped when alpha return failed"),
        Mutation("first_run_escape", cpp, first_run_removed,
                 "test_ux_journey_semantics_and_escape_preservation",
                 "Must have exactly 1 FirstRun branch"),
        Mutation("primary_disabled_state", xaml,
                 original[xaml][:start] + changed_style + original[xaml][end:],
                 "test_ux_shared_button_styles_and_focus_visuals",
                 "'MayasabaPrimaryAction' CommonStates missing required state 'Disabled'"),
        Mutation("escape_dispatch", cpp, swapped,
                 "test_ux_journey_semantics_and_escape_preservation",
                 "FirstRun Escape must call ShowWelcome()"),
        Mutation("phase4a_premature_dock", cpp, premature_dock,
                 "test_ux10_refused_first_save_preserves_centered_composer_and_draft",
                 "ShowChat must never be called in refusal path"),
        Mutation("phase4a_schema_unique", storage, schema_non_unique,
                 "test_ux10_ux29_lost_receipt_idempotent_reconciliation",
                 "Storage.cpp must enforce UNIQUE constraint on submission_id in production DDL"),
        Mutation("phase4a_attachment_admission", cpp, bypass_ready,
                 "test_ux23_attachment_preparation_holds_whole_submission",
                 "SendCurrent must check AttachmentStatus::Ready"),
        Mutation("phase4a_draft_guard", cpp, bypass_draft_guard,
                 "test_ux11_draft_and_caret_preservation_across_switch_and_restart",
                 "Production guard 'if (ComposerBox().Text() != targetDraft)' missing from LoadChatAsync"),
        Mutation("phase4a_cpp_storage_lost_receipt", storage, bypass_already_committed,
                 "storage_tests",
                 "116. Refused first-save and post-commit lost-receipt recovery (UX-10, UX-29)",
                 kind="cpp"),
    ]


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run_target(snapshot, output, case, phase, timeout):
    if case.kind == "cpp":
        build_wrapper = r"C:\Users\pavan\bin\mayasaba-build.cmd"
        proj = snapshot / "native/tests/storage_tests.vcxproj"
        exe = snapshot / "native/tests/bin/storage_tests.exe"
        try:
            build_proc = subprocess.run(
                [build_wrapper, str(proj), "/p:Configuration=Release", "/p:Platform=x64"],
                cwd=snapshot, capture_output=True, text=True, timeout=timeout,
            )
            build_log = build_proc.stdout + build_proc.stderr
            if build_proc.returncode != 0:
                (output / f"{phase}.log").write_text(build_log, encoding="utf-8")
                return {"build_exit_code": build_proc.returncode, "exit_code": None, "timed_out": False}, build_log
            run_proc = subprocess.run(
                [str(exe), "--only-116"], cwd=snapshot / "native/tests",
                capture_output=True, text=True, timeout=timeout,
            )
            result = {"build_exit_code": build_proc.returncode, "exit_code": run_proc.returncode, "timed_out": False}
            log = build_log + "\n--- TEST OUTPUT ---\n" + run_proc.stdout + run_proc.stderr
        except subprocess.TimeoutExpired as exc:
            result = {"build_exit_code": None, "exit_code": None, "timed_out": True}
            log = f"C++ build/test exceeded {timeout} seconds.\n{exc}"
        (output / f"{phase}.log").write_text(log, encoding="utf-8")
        return result, log

    environment = os.environ.copy()
    environment.pop("PYTHONOPTIMIZE", None)
    environment["PYTHONDONTWRITEBYTECODE"] = "1"
    # Unique lookup prefixes prevent same-size mutations from reusing stale pyc.
    environment["PYTHONPYCACHEPREFIX"] = str(output / "unused-cache" / uuid.uuid4().hex)
    code = f"import test_harness_oracles as T; T.{case.test}()"
    try:
        process = subprocess.run(
            [sys.executable, "-B", "-c", code], cwd=snapshot / "native/tests",
            env=environment, capture_output=True, text=True, timeout=timeout,
        )
        result = {"exit_code": process.returncode, "timed_out": False}
        log = process.stdout + process.stderr
    except subprocess.TimeoutExpired as exc:
        result = {"exit_code": None, "timed_out": True}
        log = f"Test exceeded {timeout} seconds.\n{exc}"
    (output / f"{phase}.log").write_text(log, encoding="utf-8")
    return result, log


def run(source, revision, output, timeout):
    root = Path(subprocess.check_output(
        ["git", "-C", str(source), "rev-parse", "--show-toplevel"], text=True,
    ).strip()).resolve()
    if root != source:
        raise ValueError("--source-root must name the repository root")
    commit = subprocess.check_output(
        ["git", "-C", str(root), "rev-parse", "--verify", "--end-of-options", f"{revision}^{{commit}}"],
        text=True,
    ).strip()
    if output == root or output.is_relative_to(root / ".git"):
        raise ValueError("Choose a dedicated evidence directory outside .git")
    output.mkdir(parents=True, exist_ok=False)  # Never overwrite a prior run.
    snapshot = output / "snapshot"
    snapshot.mkdir()
    archive = output / "source.tar"
    subprocess.run(
        ["git", "-C", str(root), "archive", "--format=tar", f"--output={archive}", commit],
        check=True,
    )
    with tarfile.open(archive) as handle:
        handle.extractall(snapshot, filter="data")
    paths = ["native/tests/test_full_ui_acceptance.py", "native/Mayasaba/MainWindow.xaml.cpp",
             "native/Mayasaba/Storage.cpp", "native/Mayasaba/App.xaml"]
    original = {name: (snapshot / name).read_bytes() for name in paths}
    worktree_before = {name: sha256((root / name).read_bytes()) for name in paths}
    report = {
        "source_commit": commit, "source_root": str(root), "python": sys.executable,
        "runner_sha256": sha256(Path(__file__).read_bytes()),
        "python_version": sys.version, "snapshot": str(snapshot),
        "source_hashes": {name: sha256(data) for name, data in original.items()},
        "scope": "Historical harness discriminations plus Phase 4A production-linked Python and rebuilt C++ runtime storage_tests discriminations",
        "cases": [], "complete": False,
    }
    try:
        cases = mutations(original)  # Validate all anchors before any mutation.
        for case in cases:
            case_output = output / case.name
            case_output.mkdir()
            print(f"Checking {case.name}...", flush=True)
            clean_result, _ = run_target(snapshot, case_output, case, "clean", timeout)
            if clean_result["exit_code"] != 0:
                raise RuntimeError(f"Clean target failed: {case.name}; see {case_output / 'clean.log'}")
            try:
                (snapshot / case.path).write_bytes(case.content)
                mutant_result, mutant_log = run_target(snapshot, case_output, case, "mutant", timeout)
            finally:
                (snapshot / case.path).write_bytes(original[case.path])
            restored_result, _ = run_target(snapshot, case_output, case, "restored", timeout)
            restored = all((snapshot / name).read_bytes() == data for name, data in original.items())
            if case.kind == "cpp":
                discriminates = (mutant_result.get("build_exit_code") == 0 and mutant_result["exit_code"] == 1
                                 and "Assertion failed" in mutant_log and case.expected in mutant_log)
            else:
                discriminates = (mutant_result["exit_code"] == 1 and "AssertionError" in mutant_log
                                 and case.expected in mutant_log)
            failing_lines = [line.strip() for line in mutant_log.splitlines()
                             if "AssertionError" in line or "Assertion failed" in line or "in group:" in line]
            passed = discriminates and restored_result["exit_code"] == 0 and restored
            report["cases"].append({
                "name": case.name, "kind": case.kind, "target": case.test, "path": case.path,
                "expected_assertion": case.expected,
                "observed_failure": failing_lines[-3:] if failing_lines else [],
                "clean": clean_result,
                "mutant": mutant_result, "restored": restored_result,
                "byte_identical_restore": restored, "passed": passed,
            })
            print(f"  {'PASS' if passed else 'FAIL'}: {case.name}", flush=True)
        report["complete"] = len(report["cases"]) == len(cases) and all(c["passed"] for c in report["cases"])
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
    finally:
        for name, data in original.items():
            (snapshot / name).write_bytes(data)
        report["snapshot_restored"] = all((snapshot / name).read_bytes() == data for name, data in original.items())
        report["working_tree_hashes_unchanged"] = all(
            sha256((root / name).read_bytes()) == digest for name, digest in worktree_before.items()
        )
        (output / "summary.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    passed = report["complete"] and report["snapshot_restored"]
    print(f"{'PASS' if passed else 'FAIL'}: {sum(c['passed'] for c in report['cases'])}/{len(report['cases'])} mutations discriminated")
    print(f"Evidence: {output / 'summary.json'}")
    return 0 if passed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--revision", default="HEAD", help="Committed revision; uncommitted changes are excluded")
    parser.add_argument("--output-dir", type=Path, required=True, help="New evidence directory; existing paths are refused")
    parser.add_argument("--timeout", type=float, default=120, help="Seconds per targeted test")
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("These harness targets require Windows and an interpreter with pywinauto/Pillow")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        return run(args.source_root.resolve(), args.revision, args.output_dir.resolve(), args.timeout)
    except Exception as exc:
        print(f"FAIL: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
