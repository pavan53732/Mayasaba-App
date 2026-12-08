# Mayasaba — real native Windows implementation

> **2026-10-15 project-selector amendment:** [Approved Screen 2 contract](../docs/PROJECT-SELECTION.md) replaces automatic last-project Chat startup with explicit selection on later launches, adds recent projects and explicit empty-folder creation, and routes File → Switch Project through the selector.
>
> **2026-10-16 three-screen refinement:** the Welcome, Project selection and Chat screens and their presentation wiring have native implementation and recorded local observations — see [the validation record](LOCAL-VALIDATION.md) for the artifacts, observations and UX-01–UX-32 matrix, including incomplete theme, accessibility, size/DPI and performance checks. The [three-screen guide](../docs/THREE-SCREEN-UX-IMPLEMENTATION.md) defines the required scope; source presence or fixture rendering does not close every criterion. New native units: `Motion.*` (motion and elevation), `RichText.*` (bounded reply renderer), `Timeline.*` (typed projections and the virtualized timeline), `Fixtures.*` (opt-in test fixture harness). `tests/seed_store.*` seeds an isolated store for UI verification and refuses the production store path.

**Implementation status: NATIVE SLICE IMPLEMENTED, NOT CERTIFIED.** This directory contains a **real native C++20 / C++/WinRT / WinUI 3 unpackaged application**, not a renamed browser preview. Windows App SDK 2.5.1 and Microsoft.Windows.CppWinRT 3.0.260818.1 are pinned in the `.vcxproj`. Initial x64 support targets the previously approved Windows 11 system class. A local Release x64 build and native Welcome/Open Folder launch were verified on 2026-10-14 using VS 18 Enterprise with the v145 toolset. See [local validation](LOCAL-VALIDATION.md) for commands, evidence and outstanding runtime checks. This does not establish full application acceptance.

## What's implemented in this slice

- Native XAML Welcome → required Open Folder → Chat. Welcome contains **no composer**, and neither does the Open Folder screen: the single composer appears in Chat once a project root is bound. The pre-binding draft composer was removed on 2026-10-17 at the user's direction.
- Real Windows folder-picker API, initialized with the native window handle, used for first selection and `File → Switch Project` (outside Chat). Cancellation never changes the active project.
- Local fixed-drive ordinary-directory root validation, native volume/file identity and canonical path, with no file scan, Git operation or provider invocation from binding.
- Windows per-user SQLite store using the OS `winsqlite3` library, a single-writer instance mutex, WAL and `synchronous=FULL`. Project identity and version-guarded closed/reopened flag, per-project unsent drafts, and immutable keyed contributions are persisted.
- Exactly one native Chat composer moves from the empty center to a docked position once history is confirmed. Restoration shows project-specific history; no invented agent reply is displayed.
- Screen 2 Recent Projects filtering (`RecentProjectsFilterBox`, `RecentProjectsClearFilterButton`, `RecentProjectsStatusFilter`: All / Open / Closed) executing pre-pagination parameterized queries across the full recorded registry (`Storage::QueryRecentProjects`) with literal `%` and `_` escaping, out-of-order query generation protection (`recentQueryGeneration_`), and full-path inspection.
- Screen 3 Current-Project Saved-Message Search (`Ctrl+F` and `SearchMessagesButton`) providing an overlay search panel (`MessageSearchPanel`), parameterized pre-pagination queries (`Storage::SearchUserMessages`), a neutral English provenance label for every result (`[Saved user message — select to open in conversation]`), with original text available only in its permitted conversation/history view, and BringIntoView navigation to matching timeline messages by durable submission identity with visual elevation highlight.
- Persistent Start/Pause/Stop header controls with truthful, measured readiness projections from Layer 4 Agent Gateway detection and bounded `--version` probes via Local Execution Kernel (Layer 9), displaying each detected CLI status (`READY`, `CHECKING`, `MISSING`, `UNSUPPORTED`, `PROBE_FAILED`) without fabricating simulated work. Exact standalone slash controls are recognized but **not dispatched** until the adapters are proven safe.
- Dimensional presentation across all three screens: three-plate sculpted mark at negative Z under a 900-depth perspective, face light and contact shadows, a raised composer plate, and the ten named motions from `Motion.h`. Motion lifecycle is hardened with generation counters (`tiltGeneration_`, `hoverGeneration_`) and eviction stopping in `MotionController::Track` to prevent storyboard leaks during rapid pointer interaction. Depth, elevation and ambient loops are presentation only; they never carry status, authority or domain state. See [LOCAL-VALIDATION.md](LOCAL-VALIDATION.md#dimensional-visual-system--native-implementation-and-verification-2026-10-18) for the criterion verdicts and evidence.

### Fixture harness

`MAYASABA_UI_FIXTURES=mixed` (with an isolated `MAYASABA_STORE_PATH`) renders the reply, running-task, blocked and unknown presentation states so the renderer can be exercised without any agent runtime. The cards carry a visible fixture banner, are inserted above restored history (so in a project with history they sit at the top of the timeline), are never written to the store, and are never read by ordinary startup. A fixture proves the renderer and its controls only; it is not evidence of live agent work.

## Remaining proof obligations

The native application implements the thirteen layers and the end-to-end workflow (see [LOCAL-VALIDATION.md](LOCAL-VALIDATION.md) §37–§38), but it is not certified. What genuinely remains:

- MCF-v2 fabric: `DeliveryContract.*` implements the envelope, receipt, retry, idempotency and sequence contracts, and `Storage.h` declares the extended MCF API beside its schema-v6 tables, but none of those Storage methods is defined or called, no transport or dispatcher exists, and the adapters are still invoked directly. Only the base outbox/inbox/receipt path (`CommitCommand`, `AdmitInboxEnvelope`) is implemented and tested.
- A dedicated Context Synchronizer owner class: the plan-sync path now writes the owning snapshot/application records and readiness consults the barrier through `PlanSyncService.*` and `Storage.*`, but no separate `ContextSynchronizer` type exists; the responsibility is split across those two files.
- Retention scheduling: the R05 retention classes and the startup/changed-day/80 % evaluation loop are not implemented (declared gaps in the validation record).
- Pre-effect confinement proof for every admitted execution profile. `execution_tests` exercises AppContainer, RestrictedLowIntegrity and WorkspaceWrite boundaries, but C10 Gate I3 remains an evidence question; a Job Object is lifecycle ownership, not containment.
- Live three-CLI evidence on this machine: the installed CLIs are in the documented D-11 tie / missing-pin state, and the product truthfully refuses Start instead of fabricating replies.
- A signed MSI and a live per-machine install/repair/upgrade/uninstall run: these need administrator elevation and a trusted code-signing certificate, which this machine does not provide.
- Complete accessibility/Narrator acceptance, the supported-Windows system matrix, and I8 release certification.

## Windows build

On an eligible Windows x64 developer machine, install VS 2022 Desktop development with C++, WinUI 3/Windows application tooling and Windows SDK 10.0.26100.0. From a VS Developer PowerShell:

```powershell
msbuild native/Mayasaba/Mayasaba.vcxproj /restore /p:Configuration=Release /p:Platform=x64
```

The local VS 2022 BuildTools installation has v143 but lacks the Windows/XAML targets. On this machine, use VS 18 Enterprise MSBuild with `/p:PlatformToolset=v145`; this is an explicit build override and leaves the project default at v143. Do not remove `ApplicationType` to bypass missing targets: doing so skips required XAML compilation. Deployment of this unpackaged self-contained app is packaged by the WiX MSI under `native/Installer` (`Package.wxs`, built as `out/Mayasaba-x64.msi`); a signed release and a live per-machine install remain outstanding.

Verified working invocation on this machine (Git Bash; `MSYS2_ARG_CONV_EXCL='*'` keeps the `/p:` switches intact, and the lowercase `*_proxy` duplicates must be unset because Windows environment keys are case-insensitive and CL.exe then fails with `MSB6001`):

```bash
export MSYS2_ARG_CONV_EXCL='*' && unset https_proxy http_proxy
mb=(/c/Program\ Files/Microsoft\ Visual\ Studio/18/Enterprise/M*/Current/Bin/M*.exe)
"${mb[0]}" native/Mayasaba/Mayasaba.vcxproj /restore /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v145 /v:quiet /nologo "/flp:logfile=native-build.log;verbosity=normal"
```

Last build from this command: exit 0, 0 warnings, 0 errors, Release x64, output `native/Mayasaba/bin/x64/Release/Mayasaba.exe`. See [local validation](LOCAL-VALIDATION.md) for executable hashes and runtime evidence.

## Source-of-truth and safety

Read [AGENTS.md](../AGENTS.md), [the complete system description](../docs/Mayasaba%20%E2%80%94%20Complete%20System%20Description%20%28for%20AI%20agents%29.md), [C06 decisions](../docs/contracts/C06-BINDING-PRODUCT-DECISIONS.md) and [C10 entry gate](../docs/contracts/C10-IMPLEMENTATION-ENTRY-GATE.md). Existing 13 layers and 12 authoritative state machines remain binding. Native implementation code does not override their safety rules or permit unproven action.

**Correctness caveats still to resolve:** The current UI implementation synchronously accesses local SQLite and so has not proven nonblocking behavior under a five-second busy limit; interrupted/unknown command identity reconciliation has not been integrated end-to-end; project root alias and shared-service isolation require adversarial Windows proof. Treat those as blockers, not as completed invariants.
