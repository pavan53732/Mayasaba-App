# Mayasaba MSI: check classification, lifecycle test plan and evidence audit

Assignment CB-20, agent A10, 2026-12-16. Repository state for this revision of the
document: `main` at `f4eaf4d`, clean working tree. The audit itself first ran at
`e40fba8` plus concurrent uncommitted edits by other agents; this audit touched none of
them. Every artifact identity below is a per-run observation and is never carried from
one artifact to another (AGENTS.md section 13).

This document does three things:

1. classifies every check in `verify_msi.ps1` and `verify_msi_lifecycle.ps1` as
   non-destructive observation/extraction or actual installation lifecycle;
2. states the lifecycle test plan for an isolated environment, with prerequisites and
   pass criteria;
3. records the audit corrections found against the current artifacts and the retained
   evidence.

It is not acceptance evidence for the product. Nothing here was installed, repaired,
upgraded or uninstalled on this machine, and no GUI script was run.

## 1. Safety rules for this plan

- Never install, repair, upgrade or uninstall on the machine holding the active
  installation or the developer's `%LOCALAPPDATA%\Mayasaba` store. Lifecycle runs happen
  only on a disposable Windows 11 25H2 x64 VM with a clean snapshot.
- A negative `msiexec /i` invocation is still an invocation of the installer engine. Its
  safety depends on the product's own `LaunchConditions` being correct, so it is a
  lifecycle-class check and belongs in the VM too, never on the active installation.
- Every administrative extraction (`msiexec /a`) goes to a fresh temporary directory and
  is deleted afterwards.
- No production database and no user project folder is an input to any check.
- Record the artifact identity per run (MSI SHA-256, `Mayasaba.exe` SHA-256,
  `MainWindow.xbf` SHA-256). Never carry an observation from one artifact to another.
- Retain raw logs outside the staging directory: both verification scripts delete their
  staging root in `finally` (`verify_msi.ps1` line 370, `verify_msi_lifecycle.ps1`
  line 639), so a PASS line that was not copied out leaves no evidence to recheck.

## 2. Classification of every check

The `Lines` column gives line ranges in the scripts at base revision `f4eaf4d`, where
this classification was made. Later corrections in this document shifted some of them
(the scripts' own comments now say where the logs are deleted), so use the check IDs,
not the ranges, to locate a check.

Class codes:

- `ND-S` non-destructive static: ICE validation or read-only MSI database inspection.
- `ND-E` non-destructive evaluation: in-memory `OpenPackage` condition evaluation.
- `ND-X` non-destructive extraction: `msiexec /a` into a temporary directory.
- `ND-L` non-destructive launch: running the extracted `Mayasaba.exe` with an isolated
  store (a GUI run, not an installation).
- `IL-N` installation invocation expected to be refused before `InstallInitialize`.
- `IL` installation lifecycle: install, repair, upgrade, downgrade attempt, uninstall.

`ND-*` are the "non-destructive extraction/observation" family; `IL-N` and `IL` are the
"actual installation lifecycle" family.

### 2.1 `verify_msi.ps1`

| ID | Lines | Check | Class | Executed in this audit |
|---|---|---|---|---|
| V1 | 50-59 | `wix msi validate` on the MSI | ND-S | Yes |
| V2 | 83-98 | Required Property rows, language 1033, policy defaults, `SecureCustomProperties` | ND-S | Yes |
| V3 | 100-105 | `LaunchCondition` rows exist | ND-S | Yes |
| V4 | 107-113 | `Upgrade` rows exist and `UpgradeCode` matches | ND-S | Yes |
| V5 | 115-121 | Every `RegLocator` uses the 64-bit registry bit | ND-S | Yes |
| V6 | 123-134 | `FindRelatedProducts`/`AppSearch` < `LaunchConditions` < `InstallInitialize` | ND-S | Yes |
| V7 | 136-146 | UI sequence `AppSearch` < `LaunchConditions` < `ExecuteAction` | ND-S | Yes |
| V8 | 148-174 | No `LocalAppData` or `mayasaba.db` reference in Directory/Registry/RemoveFile | ND-S | Yes |
| V9 | 180-191 | Required runtime files present; PDB/LIB/EXP excluded | ND-S | Yes |
| V10 | 195-206 | Live-host `AppSearch` + `LaunchConditions` in an in-memory session | ND-E | Yes |
| V11 | 207-245 | 11 negative platform/update vectors in memory | ND-E | Yes |
| V12 | 251-268 | Real `msiexec /i MAYASABA_AUTO_UPDATE=1`: exit 1603, log shows `LaunchConditions` and no `InstallInitialize` | IL-N | No |
| V13 | 270-295 | `msiexec /a` extraction, file count equals File rows, hash parity on six files | ND-X | Yes (existing MSI and a fresh current-payload MSI) |
| V14 | 297-359 | Launch extracted `Mayasaba.exe`, require HWND, isolated store DB, UIA summary | ND-L | No |
| V15 | 38-39, 361-368 | Production DB SHA-256 unchanged before/after | ND-S guard | Not as a script run |

### 2.2 `verify_msi_lifecycle.ps1`

| ID | Lines | Check | Class | Executed in this audit |
|---|---|---|---|---|
| L1 | 264-289 | Build/ICE-validate baseline 1.0.0.0 and upgrade 1.0.1.0 MSIs | ND-S | Partially (equivalent WiX builds into temp, exit 0; no `build_msi.ps1` invocation) |
| L2 | 291-303 | `.sha256` sidecar matches the MSI; actual hash is not all zeros | ND-S | Yes for the existing MSI (sidecar matches); tamper case does not exist in the script |
| L3 | 306-314 | Positive control `Microsoft.ui.xaml.dll` is trusted | ND-S | Yes (`Valid`, Microsoft signer, `signtool /pa` exit 0) |
| L4 | 316-320 | Unsigned baseline MSI is `NotSigned` / `0x800B0100` | ND-S | Partially (`NotSigned`, `signtool` exit 1; exact HR not re-measured) |
| L5 | 322-326 | Unsigned upgrade MSI is `NotSigned` / `0x800B0100` | ND-S | Partially (same) |
| L6 | 328-332 | Unsigned `Mayasaba.exe` is `NotSigned` / `0x800B0100` | ND-S | Partially (same) |
| L7 | 341-351 | Version, UpgradeCode equality, ProductCode inequality, version order | ND-S | Yes, from the MSI Property table |
| L8 | 353-362 | 1.0.1.0 Upgrade and Downgrade rows | ND-S | Partially (rows read on the 1.0.0.0 MSI; the 1.0.1.0 rows were not printed) |
| L9 | 364-375 | 1.0.1.0 sequence order including `RemoveExistingProducts` after `InstallInitialize` | ND-S | Partially (sequence read on the 1.0.0.0 MSI; the 1.0.1.0 sequence was not printed) |
| L10 | 377-380 | 1.0.1.0 has no user-data references | ND-S | Yes (same source; checked on the 1.0.0.0 artifact) |
| L11 | 382-390 | 1.0.1.0 fresh-host `LaunchConditions` in memory | ND-E | Yes |
| L12 | 392-410 | Five upgrade vectors (silent reject, approved admit, interactive admit, auto flag reject, policy override reject) | ND-E | Yes |
| L13 | 416-437 | Downgrade 1.0.1.0 -> 1.0.0.0 rejected in memory | ND-E | Yes |
| L14 | 440-481 | Three real `msiexec /i` rejections (silent upgrade, downgrade, policy override) | IL-N | No |
| L15 | 483-535 | `msiexec /a` of 1.0.1.0, file count and exe hash parity, isolated launch | ND-X then ND-L | No (neither leg) |
| L16 | 543-596 | Live per-machine install -> `/fa` -> silent upgrade rejected -> approved upgrade -> downgrade rejected -> `/x` | IL | No |
| L17 | 74-86, 615-624 | Production DB/WAL/SHM hashes unchanged | ND-S guard | Not as a script run |
| L18 | 42-72, 597-608 | Elevation, certificate and target-host prerequisites reported honestly | Prerequisite reporting | Yes (read; no cert, not elevated) |

## 3. What was executed in this audit

All commands below were run against the current working tree on 2026-12-16. No
installation action was taken.

### 3.1 Artifact identity

```
sha256sum native/Installer/out/Mayasaba-x64.msi \
          native/Mayasaba/bin/x64/Release/Mayasaba.exe \
          native/Mayasaba/bin/x64/Release/MainWindow.xbf
b73bceb9828769e405e784cb587962a2c52ee79ac46899d2235f6d5234677e91  Mayasaba-x64.msi  (matches its .sha256 sidecar)
624b9710f07a305c34aaccd0f033ff954d90d957d7f966da1eeb107fbfd01416  Mayasaba.exe
4fd24b99aae5a7cb1b2ee3c62af4715e0b6aa17eabbdc2826d4cfd6f7f1a295a  MainWindow.xbf
```

Base revision `f4eaf4d`. The MSI is the stale 02:57 artifact; the payload executable was
rebuilt at 17:31 and the XBF at 13:59. The current executable/XBF identity is the one
recorded in LOCAL-VALIDATION section 56 (ten-agent integration pass, line 8209). It is
neither section 53's identity (`76AC81D7...`/`C4F85672...`) nor section 55's
(`A7B0A0C3...`/`4FD24B99...`, the research findings sheet); all three describe different
artifacts and none may stand for another.

### 3.2 Administrative extraction of the existing MSI

```
msiexec /a native\Installer\out\Mayasaba-x64.msi TARGETDIR=<temp>\layout /qn /l*v <temp>\admin.log
exit 0
extracted_files=124
extracted Mayasaba.exe  = 76AC81D7...
extracted MainWindow.xbf = C4F85672...
```

This reproduces section 53's identity from the packaged MSI: the MSI contains the
76AC/C4F8 build, not the current working-tree build (624B/4FD2). The MSI's SHA-256 was
re-read in this pass and is unchanged (`b73bceb9...`), so the recorded extraction still
describes this MSI; it was not re-run here because that would invoke `msiexec`.

### 3.3 ICE validation of the existing MSI

```
wix.exe msi validate native\Installer\out\Mayasaba-x64.msi
exit 0
WIX1076 ICE03 File.Language overflow: Microsoft.ui.xaml.dll, Microsoft.UI.Xaml.Phone.dll (430 chars)
```

The README's ICE note is confirmed, including which two files cause it (resolved from
their File keys) and the 430-character Language value.

### 3.4 Read-only MSI table inspection (existing MSI)

- `ProductVersion=1.0.0.0`, `ProductCode={EE1E66E9-...}`, `UpgradeCode={8B6A9C3E-...}`,
  `ProductLanguage=1033`.
- Policy defaults `ExplicitSignedActivationOnly` / `0` / `1` / `0` as required; both
  `WIX_UPGRADE_DETECTED` and `WIX_DOWNGRADE_DETECTED` are secure.
- File rows 124, Component rows 126, Shortcut rows 1; every required runtime file is
  present and no PDB/LIB/EXP is packaged.
- 8 `LaunchCondition` rows; 2 `Upgrade` rows (upgrade `Max=1.0.0.0 Attr=1`, downgrade
  `Min=1.0.0.0 Attr=2`); 7 `RegLocator` rows, all Type 18 (64-bit).
- Execute sequence: 25 < 50 < 100 < 1500 < 1501 (`RemoveExistingProducts`).
  UI sequence: 50 < 100 < 1300.
- No `LocalAppData` reference in Directory/Registry; the only `RemoveFile` row removes
  the Start Menu folder on uninstall.

### 3.5 In-memory condition matrix (existing MSI)

`OpenPackage($msi, 1)` (ignore machine state), `AppSearch`, then `LaunchConditions`:

- Live host: status 1 (pass). Host reads `Build=26200`, `DisplayVersion=25H2`,
  `Edition=Professional`, `Arch=AMD64`, `WindowsBuild=26200`, `VersionNT64=1000`.
- All 11 negative vectors were rejected: x86, ARM64 emulation, Server, Windows 10
  19045, 24H2, 26H2, S mode, Emode, EnterpriseS, auto-update flag, silent unapproved
  upgrade.

### 3.6 Payload-at-that-time packaging and extraction (temporary, deleted afterwards)

Built directly with WiX (no MSBuild, no shared output touched):

```
wix.exe build native\Installer\Package.wxs -arch x64 -culture en-US -ext <UI ext> \
  -d ProductVersion=1.0.0.0 -d PayloadDir=native\Mayasaba\bin\x64\Release \
  -intermediatefolder <temp>\obj -o <temp>\Mayasaba-current.msi
exit 0
wix msi validate <temp>\Mayasaba-current.msi
exit 0 (same two ICE03 warnings)
msiexec /a <temp>\Mayasaba-current.msi TARGETDIR=<temp>\layout /qn
exit 0; extracted_files=124
extracted Mayasaba.exe  = a7b0a0c3...  (equals payload)
extracted MainWindow.xbf = 4fd24b99... (equals payload)
```

These values describe the then-current A7B0/4FD2 payload, not today's 624B/4FD2 one. The
run shows that a current MSI can be built from a current payload and the non-destructive
extraction checks run against it; the existing checked-in output MSI is simply stale. It
was not repeated in this pass, which requires a WiX build and `msiexec`.

### 3.7 Upgrade/downgrade transition vectors (temporary 1.0.1.0 build)

A second temporary MSI was built with `ProductVersion=1.0.1.0` (exit 0) and evaluated in
memory with the same vectors the lifecycle script uses:

| Vector | Expected | Observed |
|---|---|---|
| Silent upgrade, `EXPLICIT=0` | reject | reject |
| Approved silent upgrade, `EXPLICIT=1` | admit | admit |
| Interactive upgrade, `UILevel=5` | admit | admit |
| Autonomous flag with `EXPLICIT=1` | reject | reject |
| Policy override with `EXPLICIT=1` | reject | reject |
| Downgrade 1.0.1.0 -> 1.0.0.0 | reject | reject ("Downgrade is blocked...") |

The two temporary builds had different ProductCodes (`{37A18097-...}` and
`{80B03916-...}`), which is expected because Package.wxs does not pin ProductCode. A
consequence to remember: MSI byte hashes and sidecars are per-build, not reproducible.

### 3.8 Signature state

- `Mayasaba-x64.msi`: `NotSigned`; `signtool verify /pa` exit 1 ("No signature found").
  The MSI is unchanged, so this recorded observation still applies; it was not
  re-measured in this pass.
- `Mayasaba.exe` (current artifact `624b9710...`): `NotSigned`, re-measured with
  `Get-AuthenticodeSignature` in this pass.
- `Microsoft.ui.xaml.dll`: `Valid`, signer `CN=Microsoft Corporation...`; `signtool`
  exit 0.
- Code-signing certificates with a private key in the user or machine store: 0.

The exact `WinVerifyTrust` HRESULT (`0x800B0100`) was not independently re-measured; the
statuses above are consistent with it, and the script's own P/Invoke would produce it.

## 4. Checks NOT_RUN in this environment, and why

| Check | Status | Prerequisite |
|---|---|---|
| V12, L14 real `msiexec /i` negative gates | NOT_RUN | Disposable VM; must not run on the active installation |
| V14, L15 launch smoke | NOT_RUN | GUI run; prohibited in this audit, and needs a desktop session |
| L16 live lifecycle | NOT_RUN | Administrator elevation plus a clean disposable VM; never on the active installation |
| Real-host platform rejections | NOT_RUN | VMs for Win10, 24H2, 26H2, Server, S mode, ARM64/x64 emulation, x86, unsupported editions |
| Positive signed-MSI acceptance | NOT_RUN | Trusted CA code-signing certificate (none provisioned) |
| Multi-user shortcut repair/uninstall | NOT_RUN | Lifecycle VM (see observation O6) |

## 5. Lifecycle test plan for an isolated environment

Run on a disposable Windows 11 25H2 (26200) x64 VM, Home/Pro/Education/Enterprise,
outside S mode, elevated administrator, with a snapshot taken before T1. Use the MSIs
whose SHA-256 is recorded for the run. Keep every log.

### T0 Preparation

- Confirm no existing installation: `HKLM\Software\Mayasaba` absent,
  `%ProgramFiles%\Mayasaba` absent, Start Menu shortcut absent, `%LOCALAPPDATA%\Mayasaba`
  absent.
- Record OS build/edition/architecture, MSI/exe/XBF SHA-256, and the VM snapshot id.
- Have the 1.0.0.0 and 1.0.1.0 MSIs built from the same payload.
- Optional: a VM without the three external CLIs for T10.

### T1 Clean install

```
msiexec /i Mayasaba-x64.msi /qn /l*v T1-install.log
```

Expect exit 0. Verify `%ProgramFiles%\Mayasaba\Mayasaba.exe`, the Start Menu shortcut,
`HKLM\Software\Mayasaba` values (`ProductVersion`, `InstallPath`, `UpdatePolicy`,
`AutoUpdateEnabled=0`, `RequireSignedActivation=1`, `TargetPlatform`), and one ARP
entry. Verify the MSI did **not** create `%LOCALAPPDATA%\Mayasaba`.

### T2 Launch

Start the installed application. Expect the first-run welcome, then project
selection, then Chat after binding a test project folder. Record the window title,
visible controls and any UIA evidence. This is a GUI step; in this audit it is plan
only.

### T3 Repair

```
msiexec /fa Mayasaba-x64.msi /qn /l*v T3-repair.log
```

Expect exit 0, files and shortcut intact, user data untouched.

### T4 Upgrade 1.0.0.0 -> 1.0.1.0

Before T4, seed user data under `%LOCALAPPDATA%\Mayasaba` (store, a draft, one
attachment) and a test project folder; close the application and hash every file.

```
msiexec /i Mayasaba-1010.msi MAYASABA_EXPLICIT_UPDATE_APPROVED=1 /qn /l*v T4-upgrade.log
```

Expect exit 0, `HKLM\...\ProductVersion=1.0.1.0`, exactly one ARP entry, and every
seeded user-data hash unchanged.

### T5 Silent upgrade rejection

With 1.0.0.0 installed:

```
msiexec /i Mayasaba-1010.msi /qn /l*v T5-silent-reject.log
```

Expect exit 1603, log shows `LaunchConditions` and no `InstallInitialize`,
`ProductVersion` still 1.0.0.0, and the application still launches.

### T6 Downgrade rejection

With 1.0.1.0 installed, run the 1.0.0.0 MSI silently. Expect 1603, the downgrade
message, and 1.0.1.0 intact.

### T7 Failed-upgrade recovery

With 1.0.0.0 installed and the application closed, make one target file un-replaceable
(for example hold `Mayasaba.exe` open with a no-share handle), then run the approved
1.0.1.0 upgrade. Expect a non-zero exit and a rollback. Afterwards verify: ProductVersion
is still 1.0.0.0, the application still launches, user data is unchanged, and no
half-upgraded file set remains. Release the handle, retry the upgrade, and expect
success. Record the exact failure code and the rollback evidence in the log.

### T8 User-data preservation

Hash `mayasaba.db`, `-wal`, `-shm`, drafts, attachments and a test project tree before
and after T3, T4, T6, T7 and T9. All must be byte-identical (the application must be
closed while hashing). The MSI's structural guarantee is the absence of any reference
to those paths; this test is the behavioral check of that guarantee.

### T9 Uninstall

```
msiexec /x Mayasaba-1010.msi /qn /l*v T9-uninstall.log
```

Expect exit 0, `%ProgramFiles%\Mayasaba` gone, `HKLM\Software\Mayasaba` gone, shortcut
gone, ARP entry gone. `%LOCALAPPDATA%\Mayasaba` and the test project must still exist
(the MSI never owns them).

### T10 Missing external CLIs

On a VM without Hermes Agent, Kilo Code and Claude Code on PATH, install and launch.
Expect three `MISSING` readiness entries with inline problem cards (Locate executable,
Recheck), Chat still opens after binding a folder, and a Send still persists one
contribution. No CLI status may gate Chat or folder selection.

### T11 Platform rejection (separate VMs or snapshots)

For each unsupported target (Windows 10, 24H2, 26H2, Server, S mode, ARM64 with x64
emulation, x86, EnterpriseS), attempt both an interactive and a silent install. Expect
1603 with the matching specific message, and no files, registry key or shortcut
created (no partial installation). Each target row is its own VM; none was run here.

### T12 Explicit signed-update activation

Prerequisite: a trusted CA code-signing certificate. Sign `Mayasaba.exe` and both MSIs;
verify with `signtool /pa` and `WinVerifyTrust` (expect 0). Then:

- signed 1.0.1.0 with `MAYASABA_EXPLICIT_UPDATE_APPROVED=1`: expect success;
- signed 1.0.1.0 silently without approval: expect 1603 (signature is necessary, not
  sufficient);
- unsigned 1.0.1.0: expect refusal (`0x800B0100`);
- MSI modified after signing: expect refusal.

None of this was run: no certificate exists here.

### T13 Evidence retention

For each scenario retain the msiexec log, the artifact-identity record (MSI/exe/XBF
hashes), the before/after user-data hashes, and any UIA capture. Write the verdict per
criterion as PASS/FAIL/INCONCLUSIVE/BLOCKED/NOT_APPLICABLE; never convert a NOT_RUN into
a PASS.

## 6. Audit corrections

**A1. Every LOCAL-VALIDATION artifact identity is per-artifact, and the current tree's
is none of the recorded ones.** Section 53 (lines 8094-8095) records `76AC81D7...` /
`C4F85672...`; section 55 (research findings sheet, lines 8157-8158) records
`A7B0A0C3...` / `4FD24B99...`; section 56 (ten-agent integration, line 8209) records the
current `624b9710...` / `4fd24b99...`. The current values were measured directly in this
pass, and the 02:57 MSI still contains 76AC/C4F8 (confirmed earlier by extraction). None
of these may be carried onto another artifact (AGENTS.md section 13).

**A2. The checked-in `out\Mayasaba-x64.msi` no longer matches the payload.**
It was built at 02:57 from the 76AC/C4F8 payload; the payload is now 624B/4FD2. Running
`verify_msi.ps1` as-is would fail at V13's hash-parity check (extracted 76AC vs release
624B), independently of the product. A current MSI can be built (section 3.6), so the
fix is to rebuild before checking, not to reinterpret the failure. `out/` is generated
and gitignored.

**A3. LOCAL-VALIDATION's duplicate section-54 numbering: resolved, this correction is
closed.** When this audit was written, two sections were both numbered 54. The file now
runs 53, 54 (Context Synchronizer), 55 (research findings sheet) and 56 (ten-agent
integration). Earlier references in this document to "section 54" for the research
sheet have been corrected to section 55.

**A4. The retained negative-install log does not demonstrate the auto-update gate.**
`native/Installer/out/test-neg.log` (dated 01-12-2026 as the log writes it, i.e.
1 December 2026) has
`MAYASABA_AUTO_UPDATE=1` on the command line, but the condition that actually failed is
the OS-version one: the log records
"Mayasaba requires Windows 11 version 25H2 (build 26200)...", with
`WindowsBuild=9600` and `VersionNT64=603` while `WIN_CURRENT_BUILD=26200` and
`WIN_DISPLAY_VERSION=25H2`. It does prove a pre-install refusal (exit 1603, no
`InstallInitialize`), which is useful, but the auto-update rejection log is not retained.
Note that Package.wxs line 119 accepts `WindowsBuild = 9600` as an alternative when the
registry searches confirm 26200/25H2, which is consistent with this host historically
reporting 9600 to the installer engine. Correction: attribute the log to the OS gate, and
do not cite it for V12.

**A5. `verify_msi_lifecycle.ps1` claimed a tampered-digest test it does not perform
(corrected).**
The comment in step `[1/6]` said "SHA-256 sidecar & tampered-digest rejection (C06 D10)",
but the loop that followed only compared the actual hash with the sidecar and asserted
the hash is not all zeros. No tampered sidecar was written and no refusal was observed. Corrected in
this pass: the comment now says exactly that, the misleading `$tamperedExpected`
variable is renamed `$allZeroHash`, and the per-MSI success line no longer says
"ICE valid" when ICE validation may have been skipped (`wix.exe` absent) or the
baseline MSI reused rather than built. The tamper case is still not implemented; a
future implementation must write a tampered sidecar and observe the refusal.

**A6. Both verification scripts delete their raw logs.**
`verify_msi.ps1` line 370 and `verify_msi_lifecycle.ps1` line 639 remove the staging root
in `finally`. A PASS claim from a past run therefore cannot be re-checked from retained
evidence; only the console summary (not retained) would show it. Lifecycle runs should
copy logs out before cleanup. Both scripts now carry an inline note at the deletion
point, and the staged logs are the only record of the `msiexec` invocations.

**A7. Cross-build criterion-20 status differs between report sections, and neither
describes the current artifact.**
Section 53 records `test_full_ui_acceptance.py` as 21 PASS, 2 INCONCLUSIVE (criteria
11/12). Section 55 (research findings sheet) records 20 PASS, 3 INCONCLUSIVE (criteria
11/12 and criterion 20, reduced-motion setting not observed). The binaries differ, so
this is not a contradiction, but a reader must not use either section's criterion-20
PASS for the current binary: the current artifact is `624b9710...`, and section 56.4
records that no GUI acceptance harness was run for it.

**A8. Confirmed claims.**
Section 53's "124 payload files", "31 .vcxproj" (tracked projects; the extra 14 found by
a filesystem search are mutation-copy evidence trees), the SHA-256 sidecar binding, the
ICE exit 0 with exactly two documented warnings, and the unsigned-MSI/unsigned-exe versus
Microsoft-signed control-DLL status were all independently reproduced.

## 7. Observations and remaining limits

- **O1** The MSI's `ProductCode` is regenerated on every build, so MSI hashes and
  `.sha256` sidecars are per-artifact only. Any upgrade test must read the installed
  ProductCode rather than hard-code one.
- **O2** `MAYASABA_ALLOW_UNVERIFIED_UPDATE` is referenced by the update LaunchCondition
  (Package.wxs line 128) but is neither declared nor secure. In an elevated install it is
  therefore always empty, and `NOT <empty>` is true: fail-closed. That is safe, but it is
  not a usable switch and should be documented as such rather than treated as
  configurable.
- **O3** The shortcut component's keypath is `HKCU\Software\Mayasaba` while the package
  is per-machine (Package.wxs lines 190-203). ICE38/43/57 are satisfied, but the
  component's installed state is keyed to one user's hive. Multi-user repair and
  uninstall of the all-users shortcut is therefore worth an explicit lifecycle test
  (T-item, not run).
- **O4** The live lifecycle path (L16) never launches the installed application and never
  seeds or checks user data. It asserts that the developer's database is untouched, which
  is a different claim from preserving user data across repair/upgrade/uninstall. Plan
  items T2 and T8 cover the gap.
- **O5** The live lifecycle path has no failed-upgrade rollback scenario. Plan item T7
  covers it.
- **O6** The positive signed-MSI path is not tested anywhere today; only the refusal of
  unsigned artifacts is. Plan item T12 covers it once a certificate exists.
- **O7** The exact `WinVerifyTrust` HRESULT was not re-measured in this audit; Authenticode
  status and signtool were. The script's own P/Invoke produces the HR when run. The
  current `Mayasaba.exe` was re-checked as `NotSigned` in this pass; that is the status,
  not the HRESULT.
- **O8** No GUI script was run, so the launch smoke tests and all UI assertions remain
  unexecuted here. The lifecycle plan above is a plan, not evidence.
- **O9** `verify_msi.ps1` skips ICE validation with a warning when `wix.exe` is absent
  (line 61) and still prints its final PASS summary. Such a run has V1 NOT_RUN, not
  passed; the warning now says so. Do not read the summary line as covering a skipped
  step.
- **O10** The negative `msiexec /i` step is non-destructive only while the product's
  `LaunchConditions` are correct. The script header previously claimed it "never installs
  into Program Files"; that was corrected, because a broken condition would install the
  product on this host. It is a lifecycle-class check (section 1).
