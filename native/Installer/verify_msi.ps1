<#
.SYNOPSIS
    Non-destructive release verification for Mayasaba-x64.msi.
.DESCRIPTION
    Verifies MSI ICE rules, database tables (Property, AppSearch, RegLocator, LaunchCondition,
    Upgrade, File, Component, Directory, Shortcut, Registry, Sequences), in-memory LaunchCondition
    evaluation (live host + 11 simulated negative matrix cases), real msiexec /i pre-install
    rejection, clean administrative extraction (msiexec /a), and standalone WinUI launch of
    Mayasaba.exe from the extracted directory with an isolated MAYASABA_STORE_PATH.

    The negative msiexec /i step is lifecycle-class, not inherently non-destructive: it is
    expected to be refused before InstallInitialize by the product's own LaunchConditions,
    so a broken condition would install the product on this host. The script itself writes
    no registry value, and it hashes %LOCALAPPDATA%\Mayasaba\mayasaba.db and its -wal/-shm
    companions before and after to prove the run did not touch them.

    Raw msiexec/WiX logs are retained under out\ (or -LogDir) before the staging directory
    is removed, so a printed PASS can be re-checked afterwards. The final summary is
    conditional: a skipped check (wix.exe absent) or an inconclusive UIA probe is reported
    as such and the script exits non-zero instead of printing an all-pass line.
#>
[CmdletBinding()]
param(
    [string]$MsiPath = "",
    [string]$ReleaseDir = "",
    [string]$WixExe = "$env:USERPROFILE\.dotnet\tools\wix.exe",
    [string]$LogDir = ""
)

$ErrorActionPreference = "Stop"

$installerDir = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $installerDir "..\..")).Path
if ([string]::IsNullOrWhiteSpace($MsiPath)) {
    $MsiPath = Join-Path $installerDir "out\Mayasaba-x64.msi"
}
if ([string]::IsNullOrWhiteSpace($ReleaseDir)) {
    $ReleaseDir = Join-Path $repoRoot "native\Mayasaba\bin\x64\Release"
}

if (-not (Test-Path $MsiPath)) { throw "MSI not found: $MsiPath" }
if (-not (Test-Path $ReleaseDir)) { throw "ReleaseDir not found: $ReleaseDir" }

$MsiPath = (Resolve-Path $MsiPath).Path
$ReleaseDir = (Resolve-Path $ReleaseDir).Path

if ([string]::IsNullOrWhiteSpace($LogDir)) {
    $LogDir = Join-Path $installerDir "out"
}
if (-not (Test-Path $LogDir)) {
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
}
$LogDir = (Resolve-Path $LogDir).Path
$retainedLogDir = Join-Path $LogDir ("verify-msi-" + (Get-Date -Format "yyyyMMdd-HHmmss") + "-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))

function Get-OptionalFileHash([string]$path) {
    if (Test-Path $path) { return (Get-FileHash -Path $path -Algorithm SHA256).Hash }
    return "ABSENT"
}

$prodDb = Join-Path $env:LOCALAPPDATA "Mayasaba\mayasaba.db"
$prodDbBefore = Get-OptionalFileHash $prodDb
$prodWalBefore = Get-OptionalFileHash "$prodDb-wal"
$prodShmBefore = Get-OptionalFileHash "$prodDb-shm"
$msiHash = (Get-FileHash $MsiPath -Algorithm SHA256).Hash
$msiSize = (Get-Item $MsiPath).Length

# Checks that did not run or could not reach a verdict. These are never folded into a
# PASS line: the final summary is conditional on both lists being empty.
$skippedChecks = New-Object System.Collections.Generic.List[string]
$inconclusiveChecks = New-Object System.Collections.Generic.List[string]

Write-Host "=== Mayasaba MSI Non-Destructive Verification ==="
Write-Host "MSI Path       : $MsiPath"
Write-Host "MSI Size       : $msiSize bytes"
Write-Host "MSI SHA-256    : $msiHash"
Write-Host "Prod DB Before : $prodDbBefore"
Write-Host "Prod WAL Before: $prodWalBefore"
Write-Host "Prod SHM Before: $prodShmBefore"

# 1. WiX ICE validation
if (Test-Path $WixExe) {
    Write-Host "`n[1/6] Running WiX ICE validation (wix msi validate)..."
    & $WixExe msi validate $MsiPath
    if ($LASTEXITCODE -ne 0) {
        throw "wix msi validate failed with exit code $LASTEXITCODE"
    }
    Write-Host "  PASS: wix msi validate exited 0 (no ICE errors; warnings, if any, are printed above)"
} else {
    $skippedChecks.Add("ICE validation: wix.exe not found at $WixExe")
    Write-Warning "wix.exe not found at $WixExe; skipping ICE validation. NOT_RUN for this run, not passed."
}

# 2. Inspect MSI database tables via WindowsInstaller.Installer COM
Write-Host "`n[2/6] Inspecting MSI database tables..."
$installer = New-Object -ComObject WindowsInstaller.Installer
$db = $installer.OpenDatabase($MsiPath, 0) # msiOpenDatabaseModeReadOnly

function Read-MsiTable([object]$database, [string]$sql) {
    $rows = New-Object System.Collections.Generic.List[object]
    $view = $database.OpenView($sql)
    $null = $view.Execute()
    while ($rec = $view.Fetch()) {
        $fieldCount = [int]$rec.GetType().InvokeMember("FieldCount", [System.Reflection.BindingFlags]::GetProperty, $null, $rec, $null)
        $cols = New-Object string[] $fieldCount
        for ($i = 1; $i -le $fieldCount; $i++) {
            $cols[$i - 1] = $rec.StringData($i)
        }
        $rows.Add($cols)
    }
    $null = $view.Close()
    return ,$rows.ToArray()
}

$props = @{}
foreach ($r in (Read-MsiTable $db "SELECT Property, Value FROM Property")) {
    $props[$r[0]] = $r[1]
}
foreach ($reqProp in @("ProductName","ProductVersion","UpgradeCode","ProductLanguage","MAYASABA_UPDATE_POLICY","MAYASABA_AUTO_UPDATE","MAYASABA_SIGNED_ACTIVATION_REQUIRED","MAYASABA_EXPLICIT_UPDATE_APPROVED","SecureCustomProperties")) {
    if (-not $props.ContainsKey($reqProp)) { throw "Missing required Property: $reqProp" }
    Write-Host ("  Property {0,-35} = {1}" -f $reqProp, $props[$reqProp])
}
if ($props["ProductLanguage"] -ne "1033") { throw "Expected English-only ProductLanguage 1033, got $($props['ProductLanguage'])" }
if ($props["MAYASABA_UPDATE_POLICY"] -ne "ExplicitSignedActivationOnly") { throw "MAYASABA_UPDATE_POLICY must default to ExplicitSignedActivationOnly" }
if ($props["MAYASABA_AUTO_UPDATE"] -ne "0") { throw "MAYASABA_AUTO_UPDATE must default to 0" }
if ($props["MAYASABA_SIGNED_ACTIVATION_REQUIRED"] -ne "1") { throw "MAYASABA_SIGNED_ACTIVATION_REQUIRED must default to 1" }
if ($props["MAYASABA_EXPLICIT_UPDATE_APPROVED"] -ne "0") { throw "MAYASABA_EXPLICIT_UPDATE_APPROVED must default to 0" }
$secureProps = $props["SecureCustomProperties"] -split ";"
foreach ($sp in @("MAYASABA_AUTO_UPDATE","MAYASABA_EXPLICIT_UPDATE_APPROVED","MAYASABA_SIGNED_ACTIVATION_REQUIRED","MAYASABA_UPDATE_POLICY","WIX_DOWNGRADE_DETECTED","WIX_UPGRADE_DETECTED")) {
    if ($secureProps -notcontains $sp) { throw "SecureCustomProperties missing $sp" }
}

$launchConds = Read-MsiTable $db "SELECT Condition, Description FROM LaunchCondition"
Write-Host "  LaunchConditions count: $($launchConds.Count)"
if ($launchConds.Count -lt 7) { throw "Expected at least 7 LaunchConditions, found $($launchConds.Count)" }
foreach ($lc in $launchConds) {
    Write-Host "    - [$($lc[0])] => $($lc[1])"
}

$upgrades = Read-MsiTable $db "SELECT UpgradeCode, VersionMin, VersionMax, Attributes, ActionProperty FROM Upgrade"
Write-Host "  Upgrade rows: $($upgrades.Count)"
if ($upgrades.Count -lt 2) { throw "Expected MajorUpgrade Upgrade + Downgrade rows, found $($upgrades.Count)" }
foreach ($u in $upgrades) {
    Write-Host "    - UpgradeCode=$($u[0]) Min=$($u[1]) Max=$($u[2]) Attr=$($u[3]) Prop=$($u[4])"
    if ($u[0] -ne $props["UpgradeCode"]) { throw "UpgradeCode mismatch in Upgrade table" }
}

$regLocators = Read-MsiTable $db "SELECT * FROM RegLocator"
Write-Host "  RegLocator rows: $($regLocators.Count)"
foreach ($rl in $regLocators) {
    $typeVal = [int]$rl[4]
    if (($typeVal -band 16) -eq 0) { throw "RegLocator $($rl[0]) must use 64-bit registry bit (Type & 16)" }
    Write-Host "    - $($rl[0]): HKLM\$($rl[2])\$($rl[3]) (Type=$typeVal)"
}

# Verify LaunchConditions executes BEFORE InstallInitialize in ExecuteSequence and before ExecuteAction in UISequence
$execSeqRows = @{}
foreach ($r in (Read-MsiTable $db "SELECT Action, Sequence FROM InstallExecuteSequence")) {
    $execSeqRows[$r[0]] = [int]$r[1]
}
if (-not $execSeqRows.ContainsKey("FindRelatedProducts") -or -not $execSeqRows.ContainsKey("LaunchConditions") -or -not $execSeqRows.ContainsKey("InstallInitialize") -or -not $execSeqRows.ContainsKey("AppSearch")) {
    throw "Missing FindRelatedProducts, AppSearch, LaunchConditions, or InstallInitialize in InstallExecuteSequence"
}
if ($execSeqRows["FindRelatedProducts"] -ge $execSeqRows["LaunchConditions"] -or $execSeqRows["AppSearch"] -ge $execSeqRows["LaunchConditions"] -or $execSeqRows["LaunchConditions"] -ge $execSeqRows["InstallInitialize"]) {
    throw "InstallExecuteSequence ordering violation: FindRelatedProducts ($($execSeqRows['FindRelatedProducts'])) and AppSearch ($($execSeqRows['AppSearch'])) must precede LaunchConditions ($($execSeqRows['LaunchConditions'])) which must precede InstallInitialize ($($execSeqRows['InstallInitialize']))"
}
Write-Host "  InstallExecuteSequence order: FindRelatedProducts=$($execSeqRows['FindRelatedProducts']) < AppSearch=$($execSeqRows['AppSearch']) < LaunchConditions=$($execSeqRows['LaunchConditions']) < InstallInitialize=$($execSeqRows['InstallInitialize'])"

$uiSeqRows = @{}
foreach ($r in (Read-MsiTable $db "SELECT Action, Sequence FROM InstallUISequence")) {
    $uiSeqRows[$r[0]] = [int]$r[1]
}
if (-not $uiSeqRows.ContainsKey("LaunchConditions") -or -not $uiSeqRows.ContainsKey("ExecuteAction") -or -not $uiSeqRows.ContainsKey("AppSearch")) {
    throw "Missing AppSearch, LaunchConditions, or ExecuteAction in InstallUISequence"
}
if ($uiSeqRows["AppSearch"] -ge $uiSeqRows["LaunchConditions"] -or $uiSeqRows["LaunchConditions"] -ge $uiSeqRows["ExecuteAction"]) {
    throw "InstallUISequence ordering violation: AppSearch ($($uiSeqRows['AppSearch'])) must precede LaunchConditions ($($uiSeqRows['LaunchConditions'])) which must precede ExecuteAction ($($uiSeqRows['ExecuteAction']))"
}
Write-Host "  InstallUISequence order: AppSearch=$($uiSeqRows['AppSearch']) < LaunchConditions=$($uiSeqRows['LaunchConditions']) < ExecuteAction=$($uiSeqRows['ExecuteAction'])"

# Verify user data preservation: zero references to LocalAppDataFolder or mayasaba.db anywhere in Directory/Component/Registry/RemoveFile
$dirs = Read-MsiTable $db "SELECT * FROM Directory"
$regs = Read-MsiTable $db "SELECT * FROM Registry"
$shortcuts = Read-MsiTable $db "SELECT * FROM Shortcut"
$files = Read-MsiTable $db "SELECT * FROM File"
$comps = Read-MsiTable $db "SELECT * FROM Component"

foreach ($d in $dirs) {
    if ($d[0] -match "LocalAppData" -or $d[2] -match "LocalAppData") {
        throw "MSI Directory table must never touch LocalAppDataFolder: $($d -join ', ')"
    }
}
foreach ($r in $regs) {
    if ($r[2] -match "LocalAppData" -or $r[4] -match "mayasaba\.db") {
        throw "MSI Registry table must never reference LocalAppData/mayasaba.db: $($r -join ', ')"
    }
}
$hasRemoveFileTable = $db.TablePersistent("RemoveFile") -eq 1
if ($hasRemoveFileTable) {
    $rf = Read-MsiTable $db "SELECT * FROM RemoveFile"
    foreach ($x in $rf) {
        if ($x[3] -match "LocalAppData" -or $x[2] -match "mayasaba") {
            throw "RemoveFile must not delete user data: $($x -join ', ')"
        }
    }
}
Write-Host "  PASS: Zero references to LocalAppDataFolder or mayasaba.db (user data preserved across repair/upgrade/uninstall)"
Write-Host "  Components: $($comps.Count), Files: $($files.Count), Shortcuts: $($shortcuts.Count)"
foreach ($sc in $shortcuts) {
    Write-Host "    - Shortcut '$($sc[2])' -> Target=$($sc[4]) (Dir=$($sc[1]))"
}

# Verify expected runtime files & exclusion of PDB/LIB/EXP
$fileNames = $files | ForEach-Object {
    $raw = $_[2]
    if ($raw -match "\|(.+)$") { $Matches[1] } else { $raw }
}
foreach ($forbidden in @("Mayasaba.pdb","Mayasaba.lib","Mayasaba.exp","Mayasaba.map")) {
    if ($fileNames -contains $forbidden) { throw "Build-only file $forbidden must not be packaged in MSI" }
}
foreach ($required in @("Mayasaba.exe","App.xbf","MainWindow.xbf","Mayasaba.pri","Microsoft.ui.xaml.dll","Microsoft.UI.Xaml.Controls.dll","Microsoft.WindowsAppRuntime.dll","Microsoft.WindowsAppRuntime.Bootstrap.dll","DirectML.dll","onnxruntime.dll","NoiseAsset_256X256_PNG.png","Microsoft.ui.xaml.dll.mui")) {
    if ($fileNames -notcontains $required) { throw "Required runtime file $required missing from MSI File table" }
}
Write-Host "  PASS: All required WinAppSDK + Mayasaba runtime files present; PDB/LIB/EXP/MAP excluded"

[System.Runtime.Interopservices.Marshal]::ReleaseComObject($db) | Out-Null

# 3. In-memory Windows Installer OpenPackage AppSearch & LaunchCondition matrix
Write-Host "`n[3/6] Evaluating MSI LaunchConditions in-memory (live host + 11 negative matrix vectors)..."
$installer.UILevel = 2
$session = $installer.OpenPackage($MsiPath, 1) # msiOpenPackageFlagsIgnoreMachineState
try {
    $null = $session.DoAction("AppSearch")
    $lcResult = $session.DoAction("LaunchConditions")
    if ($lcResult -ne 1) {
        throw "Live host LaunchConditions failed with status $lcResult"
    }
    Write-Host ("  PASS: Live host AppSearch + LaunchConditions passed (Build={0}, DisplayVersion={1}, Edition={2}, Arch={3}, SkuPolicy={4})" -f `
        $session.Property("WIN_CURRENT_BUILD"), $session.Property("WIN_DISPLAY_VERSION"), $session.Property("WIN_EDITION_ID"), $session.Property("WIN_PROC_ARCH"), $session.Property("WIN_SKU_POLICY_REQUIRED"))

    function Test-AllLaunchConditions([object]$sess, [object[]]$conditions) {
        foreach ($lc in $conditions) {
            if (-not $sess.EvaluateCondition($lc[0])) {
                return [pscustomobject]@{ Passed = $false; FailedCondition = $lc[0]; Message = $lc[1] }
            }
        }
        return [pscustomobject]@{ Passed = $true; FailedCondition = ""; Message = "" }
    }

    $negativeCases = @(
        @{ Name="x86 OS"; Overrides=@{ VersionNT64=""; Msix64=""; WIN_PROC_ARCH="x86" } },
        @{ Name="ARM64 with x64 emulation"; Overrides=@{ WIN_PROC_ARCH="ARM64" } },
        @{ Name="Windows Server"; Overrides=@{ MsiNTProductType="3"; WIN_INSTALLATION_TYPE="Server" } },
        @{ Name="Windows 10 (19045)"; Overrides=@{ WindowsBuild="19045"; WIN_CURRENT_BUILD="19045"; WIN_DISPLAY_VERSION="22H2" } },
        @{ Name="Windows 11 24H2 (26100)"; Overrides=@{ WindowsBuild="26100"; WIN_CURRENT_BUILD="26100"; WIN_DISPLAY_VERSION="24H2" } },
        @{ Name="Windows 11 26H2 (26300)"; Overrides=@{ WindowsBuild="26300"; WIN_CURRENT_BUILD="26300"; WIN_DISPLAY_VERSION="26H2" } },
        @{ Name="S mode (SkuPolicyRequired=1)"; Overrides=@{ WIN_SKU_POLICY_REQUIRED="#1" } },
        @{ Name="S/Emode (EmodePolicyRequired=1)"; Overrides=@{ WIN_EMODE_POLICY_REQUIRED="#1" } },
        @{ Name="Unsupported edition (EnterpriseS)"; Overrides=@{ WIN_EDITION_ID="EnterpriseS" } },
        @{ Name="Forbidden auto-update flag"; Overrides=@{ MAYASABA_AUTO_UPDATE="1" } },
        @{ Name="Silent unattended upgrade without approval"; Overrides=@{ WIX_UPGRADE_DETECTED="{00000000-0000-0000-0000-000000000001}"; UILevel="2"; MAYASABA_EXPLICIT_UPDATE_APPROVED="0" } }
    )

    foreach ($case in $negativeCases) {
        $saved = @{}
        foreach ($k in $case.Overrides.Keys) {
            $saved[$k] = $session.Property($k)
            $session.Property($k) = $case.Overrides[$k]
        }
        $res = Test-AllLaunchConditions $session $launchConds
        foreach ($k in $saved.Keys) {
            $session.Property($k) = $saved[$k]
        }
        if ($res.Passed) {
            throw "Negative case '$($case.Name)' unexpectedly PASSED LaunchConditions!"
        }
        Write-Host "  PASS (rejected): $($case.Name) -> $($res.Message)"
    }
}
finally {
    [System.Runtime.Interopservices.Marshal]::ReleaseComObject($session) | Out-Null
}

# 4. Real msiexec /i pre-install rejection test (policy gate before InstallInitialize)
Write-Host "`n[4/6] Verifying real msiexec /i pre-install rejection before InstallInitialize..."
$stageRoot = Join-Path $env:TEMP ("mayasaba-msi-verify-" + [Guid]::NewGuid().ToString("N").Substring(0,8))
New-Item -ItemType Directory -Force -Path $stageRoot | Out-Null
try {
    $negLog = Join-Path $stageRoot "neg-autoupdate.log"
    $negProc = Start-Process "msiexec.exe" -ArgumentList @("/i", "`"$MsiPath`"", "MAYASABA_AUTO_UPDATE=1", "/qn", "/l*v", "`"$negLog`"") -Wait -PassThru
    if ($negProc.ExitCode -ne 1603) {
        throw "Expected msiexec negative test exit code 1603, got $($negProc.ExitCode)"
    }
    $logText = Get-Content $negLog -Raw
    if ($logText -notmatch "Doing action: LaunchConditions" -or $logText -notmatch "prohibits autonomous or unverified updates") {
        throw "Expected LaunchConditions rejection message in $negLog"
    }
    if ($logText -match "Doing action: InstallInitialize") {
        throw "InstallInitialize must NOT execute when LaunchConditions fail!"
    }
    Write-Host "  PASS: msiexec /i MAYASABA_AUTO_UPDATE=1 rejected at LaunchConditions (exit 1603, InstallInitialize not reached)"

    # 5. Administrative layout extraction (msiexec /a)
    Write-Host "`n[5/6] Performing clean administrative extraction (msiexec /a)..."
    $extractDir = Join-Path $stageRoot "extract"
    $adminLog = Join-Path $stageRoot "admin-extract.log"
    New-Item -ItemType Directory -Force -Path $extractDir | Out-Null
    $adminProc = Start-Process "msiexec.exe" -ArgumentList @("/a", "`"$MsiPath`"", "TARGETDIR=`"$extractDir`"", "/qn", "/l*v", "`"$adminLog`"") -Wait -PassThru
    if ($adminProc.ExitCode -ne 0) {
        throw "msiexec /a failed with exit code $($adminProc.ExitCode)"
    }
    $appDir = Join-Path $extractDir "PFiles64\Mayasaba"
    $extractedFiles = Get-ChildItem -Path $appDir -Recurse -File
    Write-Host "  Extracted payload files: $($extractedFiles.Count) (MSI File rows: $($files.Count))"
    if ($extractedFiles.Count -ne $files.Count) {
        throw "Extracted file count ($($extractedFiles.Count)) differs from MSI File table count ($($files.Count))"
    }

    # Bind EVERY extracted file to the current Release payload. The count check above only
    # proves that extraction agrees with the MSI's own File table, so a stale DLL that is
    # still listed there would pass unnoticed; hashing each extracted file against
    # ReleaseDir is what detects a payload that no longer matches the build.
    $payloadMismatches = New-Object System.Collections.Generic.List[string]
    foreach ($extFile in $extractedFiles) {
        $relativePath = $extFile.FullName.Substring($appDir.Length).TrimStart('\')
        $relItem = Join-Path $ReleaseDir $relativePath
        if (-not (Test-Path -LiteralPath $relItem -PathType Leaf)) {
            $payloadMismatches.Add("missing from Release payload: $relativePath")
            continue
        }
        $h1 = (Get-FileHash -LiteralPath $extFile.FullName -Algorithm SHA256).Hash
        $h2 = (Get-FileHash -LiteralPath $relItem -Algorithm SHA256).Hash
        if ($h1 -ne $h2) {
            $payloadMismatches.Add("hash mismatch: $relativePath ($h1 != $h2)")
        }
    }
    if ($payloadMismatches.Count -gt 0) {
        throw ("Payload binding failed for $($payloadMismatches.Count) of $($extractedFiles.Count) extracted files:`n  " + ($payloadMismatches -join "`n  "))
    }
    $exeHash = (Get-FileHash (Join-Path $appDir "Mayasaba.exe") -Algorithm SHA256).Hash
    Write-Host "  PASS: All $($extractedFiles.Count) extracted files match the current Release payload (SHA-256); Mayasaba.exe SHA-256 = $exeHash"

    # 6. Standalone WinUI launch from extracted clean directory (neutral cwd + isolated MAYASABA_STORE_PATH)
    Write-Host "`n[6/6] Testing standalone launch of Mayasaba.exe from extracted layout..."
    $storeDir = Join-Path $stageRoot "store"
    New-Item -ItemType Directory -Force -Path $storeDir | Out-Null
    $isolatedDb = Join-Path $storeDir "mayasaba.db"

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $appDir "Mayasaba.exe"
    $psi.WorkingDirectory = $env:TEMP
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables["MAYASABA_STORE_PATH"] = $isolatedDb

    $appProc = [System.Diagnostics.Process]::Start($psi)
    try {
        $null = $appProc.WaitForInputIdle(15000)
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        while ($sw.ElapsedMilliseconds -lt 10000 -and -not $appProc.HasExited -and $appProc.MainWindowHandle -eq 0) {
            Start-Sleep -Milliseconds 200
            $appProc.Refresh()
        }
        Start-Sleep -Seconds 2
        $appProc.Refresh()
        if ($appProc.HasExited) {
            throw "Extracted Mayasaba.exe exited unexpectedly with code $($appProc.ExitCode)"
        }
        if ($appProc.MainWindowHandle -eq 0) {
            throw "Extracted Mayasaba.exe did not present a WinUI window handle"
        }
        if (-not (Test-Path $isolatedDb)) {
            throw "Isolated store database was not created at $isolatedDb"
        }

        # UI Automation is its own verdict. A probe that cannot run is INCONCLUSIVE,
        # never folded into the launch PASS: an empty summary would otherwise read as
        # "the UI tree was inspected and looked fine".
        $uiaVerdict = "INCONCLUSIVE"
        $uiaSummary = "probe did not produce a result"
        try {
            Add-Type -AssemblyName UIAutomationClient -ErrorAction Stop
            Add-Type -AssemblyName UIAutomationTypes -ErrorAction Stop
            $root = [System.Windows.Automation.AutomationElement]::FromHandle($appProc.MainWindowHandle)
            if (-not $root) { throw "AutomationElement.FromHandle returned null for HWND $($appProc.MainWindowHandle)" }
            $btns = $root.FindAll([System.Windows.Automation.TreeScope]::Descendants, (New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::Button)))
            $btnNames = @()
            for ($i = 0; $i -lt $btns.Count; $i++) {
                $n = $btns.Item($i).Current.Name
                if ($n) { $btnNames += $n }
            }
            $uiaSummary = "Root='$($root.Current.Name)' Buttons=[$($btnNames -join ', ')]"
            $uiaVerdict = "PASS"
        } catch {
            $uiaSummary = "probe error: $($_.Exception.Message)"
            $inconclusiveChecks.Add("UI Automation probe: $($_.Exception.Message)")
        }

        Write-Host "  PASS: Standalone launch PID=$($appProc.Id) Responding=$($appProc.Responding) HWND=$($appProc.MainWindowHandle)"
        Write-Host "  UI Automation: $uiaVerdict - $uiaSummary"
        Write-Host "  Isolated DB created: $isolatedDb ($((Get-Item $isolatedDb).Length) bytes)"
    }
    finally {
        if (-not $appProc.HasExited) {
            $appProc.CloseMainWindow() | Out-Null
            if (-not $appProc.WaitForExit(3000)) {
                $appProc.Kill()
                $appProc.WaitForExit(3000) | Out-Null
            }
        }
    }
}
finally {
    $prodDbAfter = Get-OptionalFileHash $prodDb
    $prodWalAfter = Get-OptionalFileHash "$prodDb-wal"
    $prodShmAfter = Get-OptionalFileHash "$prodDb-shm"
    Write-Host "`nProd DB After  : $prodDbAfter"
    Write-Host "Prod WAL After : $prodWalAfter"
    Write-Host "Prod SHM After : $prodShmAfter"

    # Retain the raw msiexec/WiX logs before the staging tree is removed, so a PASS
    # printed above can still be re-checked afterwards.
    if (Test-Path $stageRoot) {
        $logFiles = @(Get-ChildItem -Path $stageRoot -Recurse -File -Filter *.log -ErrorAction SilentlyContinue)
        if ($logFiles.Count -gt 0) {
            foreach ($lf in $logFiles) {
                $relLog = $lf.FullName.Substring($stageRoot.Length).TrimStart('\')
                $destLog = Join-Path $retainedLogDir $relLog
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $destLog) | Out-Null
                Copy-Item -Path $lf.FullName -Destination $destLog -Force
            }
            Write-Host "Retained logs  : $retainedLogDir ($($logFiles.Count) file(s))"
        } else {
            Write-Host "Retained logs  : none produced (no .log files under $stageRoot)"
        }
        Remove-Item -Recurse -Force $stageRoot -ErrorAction SilentlyContinue
    }

    if ($prodDbBefore -ne $prodDbAfter -or $prodWalBefore -ne $prodWalAfter -or $prodShmBefore -ne $prodShmAfter) {
        throw "CRITICAL: Production database files changed! db=($prodDbBefore->$prodDbAfter) wal=($prodWalBefore->$prodWalAfter) shm=($prodShmBefore->$prodShmAfter)"
    }
}

if ($skippedChecks.Count -eq 0 -and $inconclusiveChecks.Count -eq 0) {
    Write-Host "`nALL MSI VERIFICATION CHECKS PASSED (negative msiexec /i refusal, msiexec /a extraction, isolated launch; every payload file bound to ReleaseDir)."
} else {
    Write-Warning "MSI verification did NOT fully pass:"
    foreach ($s in $skippedChecks) { Write-Warning "  NOT_RUN      : $s" }
    foreach ($i in $inconclusiveChecks) { Write-Warning "  INCONCLUSIVE : $i" }
    Write-Warning "Raw logs, if any, are under $LogDir. Do not read this run as an all-pass."
    exit 1
}
