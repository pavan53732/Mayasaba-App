# Mayasaba WiX 6 MSI Installer

Standalone per-machine x64 MSI installer for **Mayasaba** using WiX Toolset `6.0.2`.

## Target Platform Matrix (W-01) & Exact LaunchCondition Logic

Per `AGENTS.md` §3 and `docs/Mayasaba — Complete System Description (for AI agents).md` (W-01), the initial release strictly targets **Windows 11 version 25H2 (build 26200), native x64 Home/Pro/Education/Enterprise desktop editions outside S mode**. Support is NOT inferred from Windows App SDK compatibility or ARM64 x64 emulation, and builds are checked against **exact** `26200` / `25H2` (not `>= 26200`).

All checks run in `LaunchConditions` **before** `InstallInitialize`, preventing partial installation:

| Gate | Windows Installer / 64-bit Registry Source | Exact Condition (`Installed OR ...`) |
| --- | --- | --- |
| Native x64 architecture | `VersionNT64`, `Msix64`, `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Environment\PROCESSOR_ARCHITECTURE` | `VersionNT64 AND Msix64 AND (WIN_PROC_ARCH ~= "AMD64")` (rejects x86 and ARM64 even under x64 emulation) |
| Client Desktop OS | `MsiNTProductType`, `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\InstallationType` | `(MsiNTProductType = 1) AND (WIN_INSTALLATION_TYPE ~= "Client")` (rejects Windows Server / Domain Controllers) |
| Windows 11 25H2 build 26200 | `WindowsBuild`, `HKLM\...\CurrentVersion\CurrentBuildNumber`, `DisplayVersion` | `(WindowsBuild = 26200) AND (WIN_CURRENT_BUILD = "26200") AND (WIN_DISPLAY_VERSION ~= "25H2")` (rejects Win10, Win11 24H2/26H2, etc.) |
| Outside S mode | `HKLM\SYSTEM\CurrentControlSet\Control\CI\Policy\SkuPolicyRequired`, `EmodePolicyRequired` | `(WIN_SKU_POLICY_REQUIRED <> "#1") AND (WIN_EMODE_POLICY_REQUIRED <> "#1")` |
| Desktop Editions | `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\EditionID` | `WIN_EDITION_ID ~<< "Core"` or `Professional[N]` or `Education[N]` or `Enterprise[N]` (excludes `EnterpriseS`, `Server*`, etc.) |
| Governed Update Policy | `MAYASABA_AUTO_UPDATE`, `MAYASABA_SIGNED_ACTIVATION_REQUIRED`, `MAYASABA_UPDATE_POLICY`, `MAYASABA_ALLOW_UNVERIFIED_UPDATE` | `(MAYASABA_AUTO_UPDATE = "0") AND (MAYASABA_SIGNED_ACTIVATION_REQUIRED = "1") AND (MAYASABA_UPDATE_POLICY = "ExplicitSignedActivationOnly") AND (NOT MAYASABA_ALLOW_UNVERIFIED_UPDATE)` |
| Explicit Update Activation | `WIX_UPGRADE_DETECTED`, `UILevel`, `MAYASABA_EXPLICIT_UPDATE_APPROVED` | `Installed OR (NOT WIX_UPGRADE_DETECTED) OR (UILevel > 2) OR (MAYASABA_EXPLICIT_UPDATE_APPROVED = "1")` |

Note: `ProductName` in `HKLM\...\CurrentVersion` is intentionally NOT checked because Microsoft retains `"Windows 10 ..."` there on Windows 11 systems.

## User Data Preservation & Update Governance

- Binaries install per-machine to `[ProgramFiles64Folder]Mayasaba`.
- Start Menu shortcut installs to `[ProgramMenuFolder]Mayasaba\Mayasaba.lnk`.
- Policy metadata writes to `HKLM\Software\Mayasaba` (`UpdatePolicy=ExplicitSignedActivationOnly`, `AutoUpdateEnabled=0`, `RequireSignedActivation=1`).
- `%LOCALAPPDATA%\Mayasaba` (SQLite database, WAL/SHM, backups, drafts, attachments) and user project folders are never owned, modified, or removed by the MSI across repair, `MajorUpgrade`, or uninstall.

## Build & Verify

1. Build `Mayasaba.vcxproj` (`Release|x64`, `PlatformToolset=v145`).
2. Build the MSI:
   ```powershell
   powershell -ExecutionPolicy Bypass -File native\Installer\build_msi.ps1
   ```
   Output: `native\Installer\out\Mayasaba-x64.msi` and `.sha256` (gitignored via `native\Installer\.gitignore`).
3. Run non-destructive verification:
   ```powershell
   powershell -ExecutionPolicy Bypass -File native\Installer\verify_msi.ps1
   ```
4. Run packaging lifecycle, upgrade (`1.0.0.0` → `1.0.1.0`), and signed-update (`WinVerifyTrust`) verification:
   ```powershell
   powershell -ExecutionPolicy Bypass -File native\Installer\verify_msi_lifecycle.ps1
   ```
   Pass `-ExecuteLiveInstall` from an elevated Administrator shell to execute full per-machine `msiexec /i` → `/fa` → `1.0.1.0` upgrade → `/x` uninstall verification.

Both verification scripts retain their raw `msiexec`/WiX logs under `native\Installer\out\verify-msi-<timestamp>-*` and `out\lifecycle-<timestamp>-*` before deleting their staging tree (override the parent directory with `-LogDir <path>`), so a printed PASS can be re-checked afterwards. The packaged payload excludes `*.pdb`, `*.lib`, `*.exp` and `*.map`. `verify_msi.ps1` prints its all-pass line only when every check actually ran: if `wix.exe` is absent (ICE validation `NOT_RUN`) or the UI Automation probe is `INCONCLUSIVE`, it reports those states explicitly and exits non-zero.

## ICE Validation Note

- `wix msi validate` exits `0` with `0` ICE errors. Two `WIX1076` `ICE03` warnings (`Table: File, Column: Language`) appear for `Microsoft.ui.xaml.dll` and `Microsoft.UI.Xaml.Phone.dll` because those signed Microsoft Windows App SDK binaries embed 86 LCIDs (430 characters) in `VarFileInfo\Translation`. Those signed DLLs are intentionally left unmodified and `ICE03` is not globally suppressed.

## Scope Limits

- Non-destructive verification (`verify_msi.ps1` and `verify_msi_lifecycle.ps1`) tests ICE rules, MSI tables, SHA-256 sidecar binding, Authenticode / `WinVerifyTrust` rejection of unsigned MSIs (`0x800B0100`, `NotSigned`) alongside a Microsoft-signed control DLL (`0x00000000`, `Valid`), in-memory `OpenPackage` condition logic across 11 negative matrix vectors and `1.0.0.0 ↔ 1.0.1.0` upgrade/downgrade vectors, real `msiexec /i` pre-install rejections, clean `msiexec /a` layout extraction, and standalone `Mayasaba.exe` launch in an isolated temp store.
- Live interactive UAC/elevation install, repair, major upgrade, and uninstall in `ProgramFiles64Folder` require an elevated Administrator shell (`-ExecuteLiveInstall`), and real negative installs on unsupported OS/SKU/architecture targets require separate physical/VM hosts (Win10, Win11 24H2/26H2, Server, S-mode, ARM64).
- Authenticode signing (`signtool.exe`) of `Mayasaba.exe` and `Mayasaba-x64.msi` requires a trusted CA code-signing certificate provisioned outside this developer environment.

## Open Verification Items

- `MajorUpgrade` scheduling is unresolved: the package currently uses `Schedule="afterInstallInitialize"` (`Package.wxs`), not `beforeInstall`. Which schedule is correct needs full lifecycle testing (install → repair → upgrade → downgrade rejection → uninstall) on a disposable VM. It is deliberately unchanged here.
- The Start Menu shortcut component (`MayasabaStartMenuShortcut`) uses an `HKCU\Software\Mayasaba` keypath inside a per-machine package. That satisfies ICE38/ICE43/ICE57, but keys the component's installed state to one user hive (see `INSTALLER-TEST-PLAN.md` O3). Multi-user repair and uninstall of the all-users shortcut need an explicit lifecycle test before the keypath is considered settled.
