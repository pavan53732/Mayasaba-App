# Mayasaba completion backlog

Base revision: `cb4d98d` (branch `main`, equal to `origin/main` at start).
Source of remaining gaps: [LOCAL-VALIDATION §53.3](../native/LOCAL-VALIDATION.md), [AGENTS.md §17.26](../AGENTS.md) and the [implementation-readiness audit](IMPLEMENTATION-READINESS-AUDIT.md).
Authority order for every item: user instruction > [complete system description](Mayasaba%20%E2%80%94%20Complete%20System%20Description%20%28for%20AI%20agents%29.md) > AGENTS.md > derived docs > code.

This is a working backlog, not an acceptance record. Evidence status is updated only from executed results; acceptance evidence stays in `native/LOCAL-VALIDATION.md`.

## Status legend

- `OPEN` — not started.
- `PARTIAL` — some scope delivered and native-verified; acceptance evidence (GUI, live CLI, MSI, certification) still pending.
- `ACTIVE` — an owner is working it.
- `BLOCKED` — a named external prerequisite is missing; the reason and recovery action are recorded.
- `DONE` — implemented and verified; the evidence location is named.

## Workstreams

| ID | Work | Owner files (disjoint where possible) | Depends on | Acceptance criteria | Evidence status |
|---|---|---|---|---|---|
| W1 | Read-only contract/integration audit: layer owners, state machines, production vs test-only paths, conflicts, unsupported claims | none (read-only) | — | Backlog refined with exact source locations; conflicts between §53, AGENTS and the spec resolved by the documented hierarchy | DONE: findings recorded below (CB-01..CB-20); no build, test or GUI was executed by the audit |
| W2 | Context Synchronizer coverage: derive coverage from validated controller-owned manifest; no default `COMPLETE`; preserve `PARTIAL`/`UNKNOWN`; mutant test | `ContextSynchronizer.h/.cpp`, focused tests | W1 (caller contract) | Missing/stale/malformed manifest blocks any complete-context gate; a mutant restoring the old default fails a production-linked test | DONE (source-level): 4 linked suites pass, both mutations fail the test; reference comparison at the gate limited by the SQLite projection. Evidence: LOCAL-VALIDATION §54 |
| W3 | MCF-v2 product drivers: replay, expiry, supersede; C09 classes and bounds; restart recovery | `McfDispatcher.h/.cpp`, `mcf_tests.cpp` | W1 | Product path (not only Storage APIs) exercises replay/expiry/supersede safely; fresh authority for material effects; restart-safe | PARTIAL (see integration note) |
| W4 | R05 operational log/diagnostic retention (30-day completed window) with scheduler/owner integration | `RetentionPolicy.h/.cpp`, Storage retention entry points, `storage_tests.cpp` | W1 | Evaluation separate from deletion; reference recheck; bounded batches; restart recovery; protected evidence retained | PARTIAL (see integration note) |
| W5 | R05 staging grace, unreferenced-blob grace, three verified backups, optional 365-day history | Same Storage/Retention area as W4 (integrator resolves overlap) | W4 interface | Crash-safe intent before irreversible removal; object identity; durable outcomes; never deletes user files/protected drafts | PARTIAL (see integration note) |
| W6 | Per-CLI web-tool capability observation (tool events, permissions, results; VERIFIED only from controller-observed fetch) | `CliAdapters.h/.cpp`, `AgentGateway` tool-event parts, gateway/research tests | W1 | Search snippets distinguished from fetched content; no config changes; blocked with precise missing observation if tools cannot initialize | PARTIAL (see integration note) |
| W7 | Execution containment and policy gates per operation profile (pre-effect mediation or enforced OS boundary; negative canary tests) | `WorkspaceManager`, `PolicyEngine`, `ExecutionKernel`, their suites | W1 | Prohibited reads/writes/network/descendant effects proven absent; unsupported profiles stay blocked | PARTIAL (see integration note) |
| W8 | Start, sessions, project switching A→B→A (project-scoped permission and identity, revalidation, fresh Start after Stop/restart) | `MainWindow` session UI, `TurnOrchestrator`, `AgentGateway` session parts, `ProjectService` | W7 for live runs | No agent launch on folder open; actual session outcomes shown; B inherits nothing; live agent invocation only if confinement is proven | PARTIAL (see integration note) |
| W9 | End-to-end recovery/failure integration tests (contribution commit/receipt loss, reply persistence, restart, switching, Stop, replacement, unknown outcomes) | test projects only | W8 for live parts | Exactly one contribution and one final projection after post-commit receipt-loss reconciliation with the same submission identity | PARTIAL (see integration note) |
| W10 | Installer test plan and independent evidence audit (non-destructive extraction vs lifecycle; clean install/repair/upgrade/uninstall; audit every claim against raw logs) | `native/Installer/*`, audit report | final tree | Each MSI check classified; unavailable checks `NOT_RUN` with prerequisite; no product code edits | PARTIAL (see integration note) |

## End-to-end journey (integration target)

| Step | What must be shown | Status |
|---|---|---|
| J1 | Bind an isolated project; verify the three actual executable identities | PARTIAL (see integration note) |
| J2 | Press Start; record all three actual session outcomes | PARTIAL (see integration note) |
| J3 | Send through the production composer; contribution durable before dispatch | PARTIAL (see integration note) |
| J4 | Three independent responses before peer disclosure | PARTIAL (see integration note) |
| J5 | Rotating writer draft; both peers review the exact digest | PARTIAL (see integration note) |
| J6 | One consolidated reply persisted/displayed with participants and reviews | PARTIAL (see integration note) |
| J7 | Three turns show Hermes → Kilo Code → Claude Code rotation | PARTIAL (see integration note) |
| J8 | Active Stop, fresh Start, restart recovery, A→B→A isolation | PARTIAL (see integration note) |
| J9 | Authorized sample task: requirements, FULL council with six critiques, plan, all-three context barrier | PARTIAL (see integration note) |
| J10 | Authorized-profile execution, validation, repair, journal publication, byte verification, delivery | PARTIAL (see integration note) |

## Environment-gated (blocked, with prerequisite)

- Live three-CLI turns and live research: installed CLIs cannot initialize under the required confinement and no web tools are admitted. Prerequisite: a proven confinement profile and CLI-native web tools, both observed by the controller.
- OLE drag-drop criteria 11/12: the synthetic-input helper fails identically against a known-good control target. Prerequisite: a launcher session that already owns the foreground.
- Real display scale, signed/live MSI lifecycle, I8 release matrix, C10 I3 per-profile containment certification: prerequisites are a clean test VM, signing identity and elevation.

## Policy decisions reserved to the user

- Restore-and-migrate for pre-v8 backups.
- Staging-grace anchor (the specification governs where it states one).
- What observation could earn `VERIFIED` for a research citation.
- Automated versus explicit dead-letter replay.
- Whether a research assignment is single-use.

**Integration status (2026-12-16):** W3-W10 were implemented in the ten-agent integration pass and verified at the native suite level ([LOCAL-VALIDATION §56](../native/LOCAL-VALIDATION.md)). The app builds and every native suite passes. GUI acceptance, live three-CLI turns, MSI lifecycle and per-profile containment certification remain unverified, so no workstream is marked `DONE` beyond W1/W2.

## Audit findings (W1, read-only, 2026-12-16)

Dependency-ordered source gaps from the contract/integration audit. Each is OPEN unless noted. Locations are `file:line` in the repository.

| ID | Gap | Location | Acceptance criterion |
|---|---|---|---|
| CB-01 | Confinement asserted, not observed | `CliAdapters.cpp:421`, `WorkflowCoordinator.cpp:1723`, `PolicyEngine.cpp:326` | No path sets `confinementProven=true` without recorded proof; unproven profile refused; test proves it |
| CB-02 | Dual lease authority | `TaskDagEngine.h:227`, `WorkflowCoordinator.cpp`, `Storage.cpp` | CLOSED at source & native-test level: `AdmitSingleLeaseForAttempt` + `SyncAdmittedLease` + `W-3`/`CB-02 & CB-03` (`LOCAL-VALIDATION` §68) |
| CB-03 | Handoff #9 not durable/wired | `HandoffManager.h`, `WorkflowCoordinator.cpp`, `Storage.cpp` | CLOSED at source & native-test level: durable `HandoffStorageRecord` + `SchedulingHoldRecord` + `RestoreHandoff` (`LOCAL-VALIDATION` §68) |
| CB-04 | Execution outcomes not durable | `ExecutionKernel.h`, `WorkflowCoordinator.cpp`, `Storage.cpp` | CLOSED at source & native-test level: `execution_records` table (`INTENDED`/`LAUNCHED`/`UNKNOWN`), crash reconciliation (`LOCAL-VALIDATION` §68) |
| CB-05 | Repair loop unwired | `ValidationRepairEngine.cpp`, `WorkflowCoordinator.cpp`, `Storage.cpp` | CLOSED at source & native-test level: `RunBoundedRepairLoop` (`maxIdenticalSignatures = 3`) + `SaveRepairAttempt` (`LOCAL-VALIDATION` §68) |
| CB-06 | Epoch/version conflated | `TurnOrchestrator.cpp`, `Storage.cpp` | CLOSED at source & native-test level: uses `ProjectRecord.approvedEpoch`; `T-11a/b/c` (`LOCAL-VALIDATION` §68) |
| CB-07 | Start claims IDLE unobserved | `TurnOrchestrator.cpp:480-482,508` | An IDLE session has an observed handshake, or a distinct "admitted, not launched" state |
| CB-08 | Context coverage default | `ContextSynchronizer.h:39` | Closed at source level: see W2 row and LOCAL-VALIDATION §54 |
| CB-09 | MCF product drivers absent | `Storage.cpp:6220,6268,6739` | Explicit controller replay creates a linked envelope; disposable expiry only; supersede restart-safe |
| CB-10 | Research bypasses MCF; no web-tool events | `ResearchCliDispatcher.cpp:105-117`, `CliAdapters.cpp:537` | Prompt persisted/receipted before dispatch; native tool events captured; VERIFIED only from observed fetch |

| ID | Gap | Location | Acceptance criterion |
|---|---|---|---|
| CB-11 | Project lifecycle phase machine absent | `Storage.h`, `TurnOrchestrator.cpp` | CLOSED at source & native-test level: `ProjectLifecyclePhase` + `TransitionProjectLifecycle` + `AdvanceApprovedEpoch` (`LOCAL-VALIDATION` §68) |
| CB-12 | RepositoryManifest absent | `RepositoryManifest.h/.cpp`, `WorkflowCoordinator.cpp` | CLOSED at source & native-test level: `RepositoryManifestBuilder` + `FreezeAllThreeAssignments` (`LOCAL-VALIDATION` §68) |
| CB-13 | R05 retention classes | `Storage.cpp:3142-3146` | Evaluation separate from deletion; reference recheck; durable intent; restart recovery |
| CB-14 | Runtime schema conformance absent | `RuntimeSchemaValidator.h/.cpp`, `WorkflowCoordinator.cpp` | CLOSED at source & native-test level: closed-shape v1 validator wired & tested in `validation_pub_tests` & `W-3` (`LOCAL-VALIDATION` §68) |
| CB-15 | Pre-v8 backup restore (policy) | `Storage.cpp:16880,17038` | User decision |
| CB-16 | ResearchAssignment never consumed (policy) | `Storage.cpp:13211` | User decision |
| CB-17 | E2E recovery tests | tests | Exactly one contribution and one final projection after post-commit receipt loss |
| CB-18 | Live three-CLI journey | `ExecutionKernel.cpp` | PARTIAL / BLOCKED: `LogonSid`+`Users`+`World` eliminates `0xC0000142` (`Claude Code CLI` passes `C-6` & live `ChatReadOnly` under `il=4096`), `Hermes` (`hermes_bootstrap`) & `KiloCode` (`lstat EPERM`) blocked under Low-IL |
| CB-19 | OLE drag-drop criteria 11/12 | — | BLOCKED: foreground-owning launcher session |
| CB-20 | MSI lifecycle/signing/I8, I3 certification | — | BLOCKED: elevation, signing identity, clean VM |

The audit also confirmed §53's artifact identity is stale for the current `Mayasaba.exe` (working-tree binary hash differs while the XBF matches), consistent with the documented non-reproducible relink; no §53 observation may be carried onto the current binary.

## Working rules for parallel agents

- Agents do not push, do not edit `native/LOCAL-VALIDATION.md`, do not modify shared working files, and do not run GUI acceptance sessions.
- Each agent commits in its own worktree/branch and returns commits, test output, evidence paths, artifact hashes and limitations.
- Overlapping ownership is coordinated at the interface first; the integrator resolves the merge.
- Unreviewed work is not merged to complete a parallel run.
