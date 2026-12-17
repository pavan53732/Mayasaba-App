<#
.SYNOPSIS
    Packaging lifecycle, upgrade/downgrade transition, and signed-update verification for Mayasaba MSI.
.DESCRIPTION
    Tests signed-update Authenticode / WinVerifyTrust enforcement, MajorUpgrade (1.0.0.0 -> 1.0.1.0)
    and downgrade (1.0.1.0 -> 1.0.0.0) table/condition behavior, silent unattended upgrade rejection,
    explicitly approved upgrade pre-install admission, real msiexec /i pre-install rejection logs,
    administrative layout extraction (msiexec /a) + isolated smoke launch of 1.0.1.0, and optional
    elevated live per-machine install/repair/upgrade/uninstall lifecycle (-ExecuteLiveInstall).

    Never bypasses UAC, never prompts interactively, never installs untrusted certs, and never
    modifies %LOCALAPPDATA%\Mayasaba\mayasaba.db (asserts SHA-256 unchanged before and after).
#>
[CmdletBinding()]
param(
    [string]$PayloadDir = "",
    [string]$BaselineMsiPath = "",
    [string]$UpgradeMsiPath = "",
    [string]$WixExe = "$env:USERPROFILE\.dotnet\tools\wix.exe",
    [string]$LogDir = "",
    [switch]$ExecuteLiveInstall
)

$ErrorActionPreference = "Stop"

$installerDir = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $installerDir "..\..")).Path
if ([string]::IsNullOrWhiteSpace($LogDir)) {
    $LogDir = Join-Path $installerDir "out"
}
if (-not (Test-Path $LogDir)) {
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
}
$LogDir = (Resolve-Path $LogDir).Path
$retainedLogDir = Join-Path $LogDir ("lifecycle-" + (Get-Date -Format "yyyyMMdd-HHmmss") + "-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
if ([string]::IsNullOrWhiteSpace($PayloadDir)) {
    $PayloadDir = Join-Path $repoRoot "native\Mayasaba\bin\x64\Release"
}
if (-not (Test-Path (Join-Path $PayloadDir "Mayasaba.exe"))) {
    throw "PayloadDir missing Mayasaba.exe at: $PayloadDir. Build Release|x64 or pass -PayloadDir."
}
$PayloadDir = (Resolve-Path $PayloadDir).Path

if ([string]::IsNullOrWhiteSpace($BaselineMsiPath)) {
    $BaselineMsiPath = Join-Path $installerDir "out\Mayasaba-x64.msi"
}

$buildScript = Join-Path $installerDir "build_msi.ps1"
if (-not (Test-Path $buildScript)) { throw "Missing build_msi.ps1 at $buildScript" }

# Check elevation and code-signing certificate availability honestly (never bypass UAC)
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

$trustedCodeSignCerts = @()
foreach ($storePath in @("Cert:\CurrentUser\My", "Cert:\LocalMachine\My")) {
    $certs = Get-ChildItem -Path $storePath -CodeSigningCert -ErrorAction SilentlyContinue
    foreach ($c in $certs) {
        if ($c.NotAfter -gt (Get-Date) -and $c.HasPrivateKey) {
            $chain = New-Object System.Security.Cryptography.X509Certificates.X509Chain
            $chain.ChainPolicy.VerificationFlags = [System.Security.Cryptography.X509Certificates.X509VerificationFlags]::NoFlag
            if ($chain.Build($c)) {
                $trustedCodeSignCerts += [pscustomobject]@{
                    Store = $storePath
                    Subject = $c.Subject
                    Thumbprint = $c.Thumbprint
                    NotAfter = $c.NotAfter
                }
            }
        }
    }
}
$hasTrustedCert = ($trustedCodeSignCerts.Count -gt 0)

$signToolExe = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending |
    Select-Object -First 1 -ExpandProperty FullName

if ($ExecuteLiveInstall -and -not $isAdmin) {
    throw "Administrator elevation is required for -ExecuteLiveInstall (per-machine ALLUSERS=1 install/repair/upgrade/uninstall into ProgramFiles64Folder). Re-run from an elevated shell; UAC bypass is prohibited."
}

# Snapshot production DB & WAL/SHM hashes before any verification runs
function Get-OptionalFileHash([string]$path) {
    if (Test-Path $path) { return (Get-FileHash -Path $path -Algorithm SHA256).Hash }
    return "ABSENT"
}

$localAppDataMayasaba = Join-Path $env:LOCALAPPDATA "Mayasaba"
$prodDb = Join-Path $localAppDataMayasaba "mayasaba.db"
$prodWal = Join-Path $localAppDataMayasaba "mayasaba.db-wal"
$prodShm = Join-Path $localAppDataMayasaba "mayasaba.db-shm"
$prodDbBefore = Get-OptionalFileHash $prodDb
$prodWalBefore = Get-OptionalFileHash $prodWal
$prodShmBefore = Get-OptionalFileHash $prodShm

Write-Host "=== Mayasaba Packaging Lifecycle & Signed-Update Verification ==="
Write-Host "PayloadDir       : $PayloadDir"
Write-Host "IsAdmin          : $isAdmin"
Write-Host "TrustedCodeCert  : $hasTrustedCert (count=$($trustedCodeSignCerts.Count))"
Write-Host "SignTool         : $(if ($signToolExe) { $signToolExe } else { 'NOT FOUND' })"
Write-Host "Prod DB Before   : $prodDbBefore"

# Native WinVerifyTrust P/Invoke for Authenticode verification (WTD_CHOICE_FILE + WINTRUST_ACTION_GENERIC_VERIFY_V2)
if (-not ("MayasabaTrustVerifier" -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class MayasabaTrustVerifier {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct WINTRUST_FILE_INFO {
        public uint cbStruct;
        public string pcwszFilePath;
        public IntPtr hFile;
        public IntPtr pgKnownSubject;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct WINTRUST_DATA {
        public uint cbStruct;
        public IntPtr pPolicyCallbackData;
        public IntPtr pSIPClientData;
        public uint dwUIChoice;
        public uint fdwRevocationChecks;
        public uint dwUnionChoice;
        public IntPtr pFile;
        public uint dwStateAction;
        public IntPtr hWVTStateData;
        public IntPtr pwszURLReference;
        public uint dwProvFlags;
        public uint dwUIContext;
        public IntPtr pSignatureSettings;
    }

    [DllImport("wintrust.dll", ExactSpelling = true, SetLastError = false, CharSet = CharSet.Unicode)]
    static extern int WinVerifyTrust(IntPtr hwnd, [MarshalAs(UnmanagedType.LPStruct)] Guid pgActionID, ref WINTRUST_DATA pWVTData);

    public static int VerifyFile(string path) {
        Guid action = new Guid("{00AAC56B-CD44-11d0-8CC2-00C04FC295EE}");
        var fi = new WINTRUST_FILE_INFO {
            cbStruct = (uint)Marshal.SizeOf(typeof(WINTRUST_FILE_INFO)),
            pcwszFilePath = path,
            hFile = IntPtr.Zero,
            pgKnownSubject = IntPtr.Zero
        };
        IntPtr pFi = Marshal.AllocHGlobal(Marshal.SizeOf(fi));
        try {
            Marshal.StructureToPtr(fi, pFi, false);
            var wtd = new WINTRUST_DATA {
                cbStruct = (uint)Marshal.SizeOf(typeof(WINTRUST_DATA)),
                dwUIChoice = 2,          // WTD_UI_NONE
                fdwRevocationChecks = 0, // WTD_REVOKE_NONE
                dwUnionChoice = 1,       // WTD_CHOICE_FILE
                pFile = pFi,
                dwStateAction = 1,       // WTD_STATEACTION_VERIFY
                // 0x10 is WTD_REVOCATION_CHECK_NONE, not WTD_SAFER_FLAG (0x100). Kept
                // deliberately: the check verifies local Authenticode trust and must not
                // depend on network revocation availability; fdwRevocationChecks is
                // already WTD_REVOKE_NONE above.
                dwProvFlags = 0x00000010
            };
            int hr = WinVerifyTrust(IntPtr.Zero, action, ref wtd);
            wtd.dwStateAction = 2; // WTD_STATEACTION_CLOSE
            WinVerifyTrust(IntPtr.Zero, action, ref wtd);
            return hr;
        } finally {
            Marshal.FreeHGlobal(pFi);
        }
    }
}
"@
}

function Invoke-SignedUpdateTrustCheck([string]$filePath) {
    $resolved = (Resolve-Path $filePath).Path
    $wvtHr = [MayasabaTrustVerifier]::VerifyFile($resolved)
    $wvtHex = ("0x{0:X8}" -f $wvtHr)
    $authSig = Get-AuthenticodeSignature -FilePath $resolved
    $sigToolExit = $null
    $sigToolOut = ""
    if ($signToolExe) {
        $stPsi = New-Object System.Diagnostics.ProcessStartInfo
        $stPsi.FileName = $signToolExe
        $stPsi.Arguments = "verify /pa `"$resolved`""
        $stPsi.UseShellExecute = $false
        $stPsi.RedirectStandardOutput = $true
        $stPsi.RedirectStandardError = $true
        $stPsi.CreateNoWindow = $true
        $stProc = [System.Diagnostics.Process]::Start($stPsi)
        $stOut = $stProc.StandardOutput.ReadToEnd()
        $stErr = $stProc.StandardError.ReadToEnd()
        $stProc.WaitForExit()
        $sigToolExit = $stProc.ExitCode
        $sigToolOut = ($stOut + "`n" + $stErr).Trim()
    }
    $trusted = ($wvtHr -eq 0) -and ($authSig.Status -eq [System.Management.Automation.SignatureStatus]::Valid) -and (($null -eq $sigToolExit) -or ($sigToolExit -eq 0))
    return [pscustomobject]@{
        FilePath = $resolved
        Trusted = $trusted
        WinVerifyTrustHr = $wvtHex
        AuthenticodeStatus = $authSig.Status.ToString()
        SignerSubject = if ($authSig.SignerCertificate) { $authSig.SignerCertificate.Subject } else { "" }
        SignToolExitCode = $sigToolExit
        SignToolOutput = $sigToolOut
    }
}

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

function Get-MsiMetadata([object]$installer, [string]$msiFile) {
    $db = $installer.OpenDatabase($msiFile, 0)
    try {
        $props = @{}
        foreach ($r in (Read-MsiTable $db "SELECT Property, Value FROM Property")) {
            $props[$r[0]] = $r[1]
        }
        $upgrades = Read-MsiTable $db "SELECT UpgradeCode, VersionMin, VersionMax, Attributes, ActionProperty FROM Upgrade"
        $launchConds = Read-MsiTable $db "SELECT Condition, Description FROM LaunchCondition"
        $execSeq = @{}
        foreach ($r in (Read-MsiTable $db "SELECT Action, Sequence FROM InstallExecuteSequence")) {
            $execSeq[$r[0]] = [int]$r[1]
        }
        $dirs = Read-MsiTable $db "SELECT * FROM Directory"
        $regs = Read-MsiTable $db "SELECT * FROM Registry"
        $files = Read-MsiTable $db "SELECT * FROM File"
        $removeFiles = @()
        if ($db.TablePersistent("RemoveFile") -eq 1) {
            $removeFiles = Read-MsiTable $db "SELECT * FROM RemoveFile"
        }
        return [pscustomobject]@{
            Props = $props
            Upgrades = $upgrades
            LaunchConds = $launchConds
            ExecSeq = $execSeq
            Dirs = $dirs
            Regs = $regs
            Files = $files
            RemoveFiles = $removeFiles
        }
    }
    finally {
        [System.Runtime.Interopservices.Marshal]::ReleaseComObject($db) | Out-Null
    }
}

function Test-AllLaunchConditions([object]$sess, [object[]]$conditions) {
    foreach ($lc in $conditions) {
        if (-not $sess.EvaluateCondition($lc[0])) {
            return [pscustomobject]@{ Passed = $false; FailedCondition = $lc[0]; Message = $lc[1] }
        }
    }
    return [pscustomobject]@{ Passed = $true; FailedCondition = ""; Message = "" }
}

$stageRoot = Join-Path $env:TEMP ("mayasaba-lifecycle-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $stageRoot | Out-Null

$verifiedChecks = New-Object System.Collections.Generic.List[string]
$externalPrereqs = New-Object System.Collections.Generic.List[string]

try {
    # [1/6] Build baseline (if absent) and upgrade (1.0.1.0) MSIs via build_msi.ps1 + ICE validate + SHA-256 binding
    Write-Host "`n[1/6] Building & ICE-validating baseline (1.0.0.0) and upgrade (1.0.1.0) MSIs..."
    $baselineNote = "baseline 1.0.0.0"
    if (-not (Test-Path $BaselineMsiPath)) {
        $baseDir = Split-Path -Parent $BaselineMsiPath
        $baseName = Split-Path -Leaf $BaselineMsiPath
        & $buildScript -ProductVersion "1.0.0.0" -PayloadDir $PayloadDir -OutputDir $baseDir -MsiFileName $baseName -WixExe $WixExe
        $baselineNote += " built"
    } else {
        Write-Host "  Using existing baseline MSI: $BaselineMsiPath"
        $baselineNote += " reused"
        if (Test-Path $WixExe) {
            & $WixExe msi validate $BaselineMsiPath
            if ($LASTEXITCODE -ne 0) { throw "Baseline wix msi validate failed ($LASTEXITCODE)" }
            $baselineNote += ", ICE validated"
        } else {
            $baselineNote += ", ICE NOT RUN (wix.exe absent)"
        }
    }
    $BaselineMsiPath = (Resolve-Path $BaselineMsiPath).Path

    $upgradeNote = "upgrade 1.0.1.0"
    if ([string]::IsNullOrWhiteSpace($UpgradeMsiPath)) {
        $upgradeOutDir = Join-Path $stageRoot "upgrade-out"
        & $buildScript -ProductVersion "1.0.1.0" -PayloadDir $PayloadDir -OutputDir $upgradeOutDir -MsiFileName "Mayasaba-x64-1.0.1.0.msi" -WixExe $WixExe
        $UpgradeMsiPath = Join-Path $upgradeOutDir "Mayasaba-x64-1.0.1.0.msi"
        $upgradeNote += " built"
    } else {
        $upgradeNote += " supplied"
        if (Test-Path $WixExe) {
            & $WixExe msi validate $UpgradeMsiPath
            if ($LASTEXITCODE -ne 0) { throw "Upgrade wix msi validate failed ($LASTEXITCODE)" }
            $upgradeNote += ", ICE validated"
        } else {
            $upgradeNote += ", ICE NOT RUN (wix.exe absent)"
        }
    }
    $UpgradeMsiPath = (Resolve-Path $UpgradeMsiPath).Path

    # Verify each MSI's SHA-256 against its .sha256 sidecar and reject an all-zero hash.
    # No tampered-digest case is implemented here: nothing writes a tampered sidecar and
    # no refusal is observed, so this is a binding check, not a rejection test. A real
    # rejection test must do both.
    foreach ($msiFile in @($BaselineMsiPath, $UpgradeMsiPath)) {
        $actualHash = (Get-FileHash -Path $msiFile -Algorithm SHA256).Hash
        $shaFile = "$msiFile.sha256"
        if (-not (Test-Path $shaFile)) { throw "Missing .sha256 sidecar for $msiFile" }
        $recordedHash = ((Get-Content $shaFile -Raw).Trim() -split '\s+')[0]
        if ($actualHash -ne $recordedHash) {
            throw "SHA-256 mismatch for $msiFile ($actualHash != $recordedHash)"
        }
        $allZeroHash = "0" * 64
        if ($actualHash -eq $allZeroHash) { throw "Unexpected all-zero SHA-256 for $msiFile" }
        Write-Host "  PASS: $(Split-Path -Leaf $msiFile) SHA-256 sidecar verified ($actualHash)"
    }
    $verifiedChecks.Add("MSI pair prepared ($baselineNote; $upgradeNote) with SHA-256 sidecar binding verified")

    # [2/6] Authenticode / WinVerifyTrust Signed-Update Gate Verification
    Write-Host "`n[2/6] Verifying Authenticode / WinVerifyTrust signed-update enforcement..."
    $signedControlPath = Join-Path $PayloadDir "Microsoft.ui.xaml.dll"
    if (-not (Test-Path $signedControlPath)) { throw "Missing positive control DLL: $signedControlPath" }
    $ctrlTrust = Invoke-SignedUpdateTrustCheck $signedControlPath
    if (-not $ctrlTrust.Trusted) {
        throw "Positive control Microsoft.ui.xaml.dll unexpectedly failed WinVerifyTrust: $($ctrlTrust | ConvertTo-Json -Compress)"
    }
    Write-Host "  PASS (positive control): Microsoft.ui.xaml.dll trusted (WinVerifyTrust=$($ctrlTrust.WinVerifyTrustHr), Status=$($ctrlTrust.AuthenticodeStatus), Signer=$($ctrlTrust.SignerSubject))"

    $msi1000Trust = Invoke-SignedUpdateTrustCheck $BaselineMsiPath
    if ($msi1000Trust.Trusted -or $msi1000Trust.AuthenticodeStatus -ne "NotSigned" -or $msi1000Trust.WinVerifyTrustHr -ne "0x800B0100") {
        throw "Unsigned baseline MSI 1.0.0.0 MUST fail WinVerifyTrust as NotSigned (0x800B0100), got: $($msi1000Trust | ConvertTo-Json -Compress)"
    }
    Write-Host "  PASS (rejected unsigned MSI 1.0.0.0): WinVerifyTrust=$($msi1000Trust.WinVerifyTrustHr) Status=$($msi1000Trust.AuthenticodeStatus) SignToolExit=$($msi1000Trust.SignToolExitCode)"

    $msi1010Trust = Invoke-SignedUpdateTrustCheck $UpgradeMsiPath
    if ($msi1010Trust.Trusted -or $msi1010Trust.AuthenticodeStatus -ne "NotSigned" -or $msi1010Trust.WinVerifyTrustHr -ne "0x800B0100") {
        throw "Unsigned upgrade MSI 1.0.1.0 MUST fail WinVerifyTrust as NotSigned (0x800B0100), got: $($msi1010Trust | ConvertTo-Json -Compress)"
    }
    Write-Host "  PASS (rejected unsigned MSI 1.0.1.0): WinVerifyTrust=$($msi1010Trust.WinVerifyTrustHr) Status=$($msi1010Trust.AuthenticodeStatus) SignToolExit=$($msi1010Trust.SignToolExitCode)"

    $exeTrust = Invoke-SignedUpdateTrustCheck (Join-Path $PayloadDir "Mayasaba.exe")
    if ($exeTrust.Trusted -or $exeTrust.AuthenticodeStatus -ne "NotSigned" -or $exeTrust.WinVerifyTrustHr -ne "0x800B0100") {
        throw "Unsigned Mayasaba.exe MUST fail WinVerifyTrust as NotSigned (0x800B0100), got: $($exeTrust | ConvertTo-Json -Compress)"
    }
    Write-Host "  PASS (rejected unsigned Mayasaba.exe): WinVerifyTrust=$($exeTrust.WinVerifyTrustHr) Status=$($exeTrust.AuthenticodeStatus) SignToolExit=$($exeTrust.SignToolExitCode)"
    $verifiedChecks.Add("WinVerifyTrust + Get-AuthenticodeSignature + signtool /pa verified: positive control (Microsoft.ui.xaml.dll) passes 0x00000000; unsigned 1.0.0.0 MSI, 1.0.1.0 MSI, and Mayasaba.exe all fail with 0x800B0100 (NotSigned)")

    # [3/6] Upgrade/Downgrade Table Inspection & In-Memory COM Transition Simulation
    Write-Host "`n[3/6] Inspecting 1.0.0.0 vs 1.0.1.0 Upgrade tables & simulating transitions via WindowsInstaller.Installer COM..."
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $meta1000 = Get-MsiMetadata $installer $BaselineMsiPath
    $meta1010 = Get-MsiMetadata $installer $UpgradeMsiPath

    if ($meta1000.Props["ProductVersion"] -ne "1.0.0.0") { throw "Expected baseline ProductVersion 1.0.0.0, got $($meta1000.Props['ProductVersion'])" }
    if ($meta1010.Props["ProductVersion"] -ne "1.0.1.0") { throw "Expected upgrade ProductVersion 1.0.1.0, got $($meta1010.Props['ProductVersion'])" }
    if ($meta1000.Props["UpgradeCode"] -ne "{8B6A9C3E-5A7F-4D62-9D1C-4E7B6A83F210}") { throw "Unexpected baseline UpgradeCode" }
    if ($meta1010.Props["UpgradeCode"] -ne $meta1000.Props["UpgradeCode"]) { throw "UpgradeCode mismatch between 1.0.0.0 and 1.0.1.0" }
    if ($meta1000.Props["ProductCode"] -eq $meta1010.Props["ProductCode"]) { throw "ProductCode must differ between 1.0.0.0 and 1.0.1.0 for MajorUpgrade" }
    if ([version]$meta1010.Props["ProductVersion"] -le [version]$meta1000.Props["ProductVersion"]) { throw "Upgrade version must exceed baseline version" }

    $pc1000 = $meta1000.Props["ProductCode"]
    $pc1010 = $meta1010.Props["ProductCode"]
    Write-Host "  1.0.0.0 ProductCode=$pc1000, UpgradeCode=$($meta1000.Props['UpgradeCode'])"
    Write-Host "  1.0.1.0 ProductCode=$pc1010, UpgradeCode=$($meta1010.Props['UpgradeCode'])"

    # Verify Upgrade table rows for 1.0.1.0
    $upRow1010 = $meta1010.Upgrades | Where-Object { $_[4] -eq "WIX_UPGRADE_DETECTED" }
    $dnRow1010 = $meta1010.Upgrades | Where-Object { $_[4] -eq "WIX_DOWNGRADE_DETECTED" }
    if (-not $upRow1010 -or $upRow1010[2] -ne "1.0.1.0" -or $upRow1010[3] -ne "1") {
        throw "1.0.1.0 Upgrade row invalid: $($upRow1010 -join ', ')"
    }
    if (-not $dnRow1010 -or $dnRow1010[1] -ne "1.0.1.0" -or $dnRow1010[3] -ne "2") {
        throw "1.0.1.0 Downgrade row invalid: $($dnRow1010 -join ', ')"
    }
    Write-Host "  1.0.1.0 Upgrade table: WIX_UPGRADE_DETECTED(Max=$($upRow1010[2]), Attr=$($upRow1010[3])), WIX_DOWNGRADE_DETECTED(Min=$($dnRow1010[1]), Attr=$($dnRow1010[3]))"

    # Verify sequence ordering for rollback safety (MajorUpgrade Schedule="afterInstallInitialize")
    foreach ($reqAction in @("FindRelatedProducts","AppSearch","LaunchConditions","InstallInitialize","RemoveExistingProducts")) {
        if (-not $meta1010.ExecSeq.ContainsKey($reqAction)) { throw "Missing $reqAction in 1.0.1.0 InstallExecuteSequence" }
    }
    if ($meta1010.ExecSeq["FindRelatedProducts"] -ge $meta1010.ExecSeq["LaunchConditions"] -or
        $meta1010.ExecSeq["AppSearch"] -ge $meta1010.ExecSeq["LaunchConditions"] -or
        $meta1010.ExecSeq["LaunchConditions"] -ge $meta1010.ExecSeq["InstallInitialize"] -or
        $meta1010.ExecSeq["RemoveExistingProducts"] -le $meta1010.ExecSeq["InstallInitialize"]) {
        throw "Invalid 1.0.1.0 InstallExecuteSequence order"
    }
    Write-Host ("  1.0.1.0 ExecSeq order: FindRelatedProducts={0} < AppSearch={1} < LaunchConditions={2} < InstallInitialize={3} < RemoveExistingProducts={4}" -f `
        $meta1010.ExecSeq["FindRelatedProducts"], $meta1010.ExecSeq["AppSearch"], $meta1010.ExecSeq["LaunchConditions"], $meta1010.ExecSeq["InstallInitialize"], $meta1010.ExecSeq["RemoveExistingProducts"])

    # Verify zero LocalAppData / mayasaba.db references in 1.0.1.0
    foreach ($d in $meta1010.Dirs) { if ($d[0] -match "LocalAppData" -or $d[2] -match "LocalAppData") { throw "1.0.1.0 Directory touches LocalAppData" } }
    foreach ($r in $meta1010.Regs) { if ($r[2] -match "LocalAppData" -or $r[4] -match "mayasaba\.db") { throw "1.0.1.0 Registry touches user DB" } }
    foreach ($rf in $meta1010.RemoveFiles) { if ($rf[3] -match "LocalAppData" -or $rf[2] -match "mayasaba") { throw "1.0.1.0 RemoveFile touches user DB" } }

    # In-memory simulation on 1.0.1.0 (upgrade target)
    $installer.UILevel = 2
    $sess1010 = $installer.OpenPackage($UpgradeMsiPath, 1)
    try {
        $null = $sess1010.DoAction("AppSearch")
        $baseCheck = Test-AllLaunchConditions $sess1010 $meta1010.LaunchConds
        if (-not $baseCheck.Passed) {
            throw "1.0.1.0 fresh-host LaunchConditions failed unexpectedly: $($baseCheck.Message)"
        }

        $upgradeVectors = @(
            @{ Name="1.0.0.0 -> 1.0.1.0 silent unattended upgrade (UILevel=2, EXPLICIT=0)"; ExpectPass=$false; Props=@{ WIX_UPGRADE_DETECTED=$pc1000; UILevel="2"; MAYASABA_EXPLICIT_UPDATE_APPROVED="0" } },
            @{ Name="1.0.0.0 -> 1.0.1.0 explicit approved silent upgrade (UILevel=2, EXPLICIT=1)"; ExpectPass=$true; Props=@{ WIX_UPGRADE_DETECTED=$pc1000; UILevel="2"; MAYASABA_EXPLICIT_UPDATE_APPROVED="1" } },
            @{ Name="1.0.0.0 -> 1.0.1.0 interactive upgrade (UILevel=5, EXPLICIT=0)"; ExpectPass=$true; Props=@{ WIX_UPGRADE_DETECTED=$pc1000; UILevel="5"; MAYASABA_EXPLICIT_UPDATE_APPROVED="0" } },
            @{ Name="1.0.0.0 -> 1.0.1.0 autonomous update flag even with EXPLICIT=1"; ExpectPass=$false; Props=@{ WIX_UPGRADE_DETECTED=$pc1000; UILevel="2"; MAYASABA_EXPLICIT_UPDATE_APPROVED="1"; MAYASABA_AUTO_UPDATE="1" } },
            @{ Name="1.0.0.0 -> 1.0.1.0 policy override even with EXPLICIT=1"; ExpectPass=$false; Props=@{ WIX_UPGRADE_DETECTED=$pc1000; UILevel="2"; MAYASABA_EXPLICIT_UPDATE_APPROVED="1"; MAYASABA_UPDATE_POLICY="Autonomous" } }
        )

        foreach ($v in $upgradeVectors) {
            $saved = @{}
            foreach ($k in $v.Props.Keys) { $saved[$k] = $sess1010.Property($k); $sess1010.Property($k) = $v.Props[$k] }
            $res = Test-AllLaunchConditions $sess1010 $meta1010.LaunchConds
            foreach ($k in $saved.Keys) { $sess1010.Property($k) = $saved[$k] }
            if ($res.Passed -ne $v.ExpectPass) {
                throw "Vector '$($v.Name)' expected Pass=$($v.ExpectPass), got Pass=$($res.Passed) ($($res.Message))"
            }
            $label = if ($v.ExpectPass) { "PASS (admitted)" } else { "PASS (rejected)" }
            Write-Host "  $label : $($v.Name)"
        }
    }
    finally {
        [System.Runtime.Interopservices.Marshal]::ReleaseComObject($sess1010) | Out-Null
    }

    # In-memory simulation on 1.0.0.0 (downgrade attempt when 1.0.1.0 is present)
    $sess1000 = $installer.OpenPackage($BaselineMsiPath, 1)
    try {
        $null = $sess1000.DoAction("AppSearch")
        $savedDn = $sess1000.Property("WIX_DOWNGRADE_DETECTED")
        $savedUi = $sess1000.Property("UILevel")
        $savedExp = $sess1000.Property("MAYASABA_EXPLICIT_UPDATE_APPROVED")
        $sess1000.Property("WIX_DOWNGRADE_DETECTED") = $pc1010
        $sess1000.Property("UILevel") = "5"
        $sess1000.Property("MAYASABA_EXPLICIT_UPDATE_APPROVED") = "1"
        $dnRes = Test-AllLaunchConditions $sess1000 $meta1000.LaunchConds
        $sess1000.Property("WIX_DOWNGRADE_DETECTED") = $savedDn
        $sess1000.Property("UILevel") = $savedUi
        $sess1000.Property("MAYASABA_EXPLICIT_UPDATE_APPROVED") = $savedExp
        if ($dnRes.Passed) {
            throw "Downgrade 1.0.1.0 -> 1.0.0.0 unexpectedly PASSED!"
        }
        Write-Host "  PASS (rejected): 1.0.1.0 -> 1.0.0.0 downgrade blocked -> $($dnRes.Message)"
    }
    finally {
        [System.Runtime.Interopservices.Marshal]::ReleaseComObject($sess1000) | Out-Null
    }
    $verifiedChecks.Add("Upgrade table + in-memory COM evaluation across 1.0.0.0 <-> 1.0.1.0 (silent upgrade rejected, explicit/interactive upgrade admitted, downgrade rejected, auto/policy tampering rejected)")

    # [4/6] Real msiexec /i Pre-Install Rejection Logs (silent upgrade, downgrade, policy override)
    Write-Host "`n[4/6] Running real msiexec /i pre-install rejection checks..."
    $msiexecRejectCases = @(
        @{
            Name = "Silent unattended upgrade (UILevel=2, MAYASABA_EXPLICIT_UPDATE_APPROVED=0)"
            Msi = $UpgradeMsiPath
            Args = @("WIX_UPGRADE_DETECTED=`"$pc1000`"", "MAYASABA_EXPLICIT_UPDATE_APPROVED=0")
            Log = Join-Path $stageRoot "reject-silent-upgrade.log"
            ExpectedMsg = "Silent unattended upgrades of Mayasaba are disabled"
        },
        @{
            Name = "Downgrade 1.0.1.0 -> 1.0.0.0"
            Msi = $BaselineMsiPath
            Args = @("WIX_DOWNGRADE_DETECTED=`"$pc1010`"")
            Log = Join-Path $stageRoot "reject-downgrade.log"
            ExpectedMsg = "Downgrade is blocked"
        },
        @{
            Name = "Update policy override (MAYASABA_UPDATE_POLICY=Autonomous)"
            Msi = $UpgradeMsiPath
            Args = @("MAYASABA_UPDATE_POLICY=Autonomous")
            Log = Join-Path $stageRoot "reject-policy-override.log"
            ExpectedMsg = "prohibits autonomous or unverified updates"
        }
    )

    foreach ($rc in $msiexecRejectCases) {
        $argList = @("/i", "`"$($rc.Msi)`"") + $rc.Args + @("/qn", "/l*v", "`"$($rc.Log)`"")
        $proc = Start-Process "msiexec.exe" -ArgumentList $argList -Wait -PassThru
        if ($proc.ExitCode -ne 1603) {
            throw "Expected exit 1603 for '$($rc.Name)', got $($proc.ExitCode)"
        }
        $logTxt = Get-Content $rc.Log -Raw
        if ($logTxt -notmatch "Doing action: LaunchConditions" -or $logTxt -notmatch [regex]::Escape($rc.ExpectedMsg)) {
            throw "Expected LaunchConditions message '$($rc.ExpectedMsg)' missing from $($rc.Log)"
        }
        if ($logTxt -match "Doing action: InstallInitialize") {
            throw "InstallInitialize must NOT execute for '$($rc.Name)'!"
        }
        Write-Host "  PASS (msiexec exit 1603 before InstallInitialize): $($rc.Name)"
    }
    $verifiedChecks.Add("Real msiexec /i pre-install rejections (exit 1603 before InstallInitialize) for silent upgrade, downgrade, and policy override")

    # [5/6] Clean administrative extraction (msiexec /a) & isolated launch of 1.0.1.0
    Write-Host "`n[5/6] Verifying clean administrative extraction (msiexec /a) & isolated launch of 1.0.1.0..."
    $extract1010 = Join-Path $stageRoot "extract-1010"
    New-Item -ItemType Directory -Force -Path $extract1010 | Out-Null
    $adminLog1010 = Join-Path $stageRoot "admin-1010.log"
    $adminProc = Start-Process "msiexec.exe" -ArgumentList @("/a", "`"$UpgradeMsiPath`"", "TARGETDIR=`"$extract1010`"", "/qn", "/l*v", "`"$adminLog1010`"") -Wait -PassThru
    if ($adminProc.ExitCode -ne 0) {
        throw "msiexec /a on 1.0.1.0 failed with exit $($adminProc.ExitCode)"
    }
    $appDir1010 = Join-Path $extract1010 "PFiles64\Mayasaba"
    $extFiles1010 = Get-ChildItem -Path $appDir1010 -Recurse -File
    if ($extFiles1010.Count -ne $meta1010.Files.Count) {
        throw "1.0.1.0 extracted file count ($($extFiles1010.Count)) != MSI File rows ($($meta1010.Files.Count))"
    }
    $extExeHash = (Get-FileHash (Join-Path $appDir1010 "Mayasaba.exe") -Algorithm SHA256).Hash
    $relExeHash = (Get-FileHash (Join-Path $PayloadDir "Mayasaba.exe") -Algorithm SHA256).Hash
    if ($extExeHash -ne $relExeHash) {
        throw "1.0.1.0 extracted Mayasaba.exe SHA-256 mismatch"
    }

    $store1010 = Join-Path $stageRoot "store-1010"
    New-Item -ItemType Directory -Force -Path $store1010 | Out-Null
    $isoDb1010 = Join-Path $store1010 "mayasaba.db"
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $appDir1010 "Mayasaba.exe"
    $psi.WorkingDirectory = $env:TEMP
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables["MAYASABA_STORE_PATH"] = $isoDb1010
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
        if ($appProc.HasExited) { throw "1.0.1.0 extracted Mayasaba.exe exited unexpectedly ($($appProc.ExitCode))" }
        if ($appProc.MainWindowHandle -eq 0) { throw "1.0.1.0 extracted Mayasaba.exe presented no HWND" }
        if (-not (Test-Path $isoDb1010)) { throw "1.0.1.0 isolated store DB not created" }
        Write-Host "  PASS: 1.0.1.0 msiexec /a ($($extFiles1010.Count) files) & standalone launch (PID=$($appProc.Id), HWND=$($appProc.MainWindowHandle))"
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
    $verifiedChecks.Add("Clean msiexec /a extraction of 1.0.1.0 ($($extFiles1010.Count) files, SHA-256 parity) & isolated MAYASABA_STORE_PATH WinUI launch")

    # [6/6] Live Per-Machine Lifecycle (when -ExecuteLiveInstall and elevated) OR Honest Prerequisite Report
    Write-Host "`n[6/6] Evaluating live per-machine install/repair/upgrade/uninstall status..."
    $installFolder = Join-Path ${env:ProgramFiles} "Mayasaba"
    $regKeyPath = "HKLM:\Software\Mayasaba"
    $shortcutPath = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\Mayasaba\Mayasaba.lnk"

    if ($ExecuteLiveInstall -and $isAdmin) {
        if (Test-Path $regKeyPath) {
            throw "Refusing live lifecycle test because $regKeyPath already exists. Uninstall existing Mayasaba first."
        }

        Write-Host "  [Live 1/6] Installing baseline 1.0.0.0..."
        $l1 = Join-Path $stageRoot "live-install-1000.log"
        $p1 = Start-Process "msiexec.exe" -ArgumentList @("/i", "`"$BaselineMsiPath`"", "/qn", "/l*v", "`"$l1`"") -Wait -PassThru
        if ($p1.ExitCode -ne 0) { throw "Live 1.0.0.0 install failed ($($p1.ExitCode))" }
        if (-not (Test-Path (Join-Path $installFolder "Mayasaba.exe"))) { throw "Installed Mayasaba.exe missing" }
        if (-not (Test-Path $shortcutPath)) { throw "Start Menu shortcut missing at $shortcutPath" }
        $rk1 = Get-ItemProperty $regKeyPath
        if ($rk1.ProductVersion -ne "1.0.0.0") { throw "Expected HKLM ProductVersion 1.0.0.0, got $($rk1.ProductVersion)" }
        Write-Host "    PASS: 1.0.0.0 installed cleanly"

        Write-Host "  [Live 2/6] Repairing 1.0.0.0 (msiexec /fa)..."
        $l2 = Join-Path $stageRoot "live-repair-1000.log"
        $p2 = Start-Process "msiexec.exe" -ArgumentList @("/fa", "`"$BaselineMsiPath`"", "/qn", "/l*v", "`"$l2`"") -Wait -PassThru
        if ($p2.ExitCode -ne 0) { throw "Live 1.0.0.0 repair failed ($($p2.ExitCode))" }
        if (-not (Test-Path (Join-Path $installFolder "Mayasaba.exe")) -or -not (Test-Path $shortcutPath)) { throw "Post-repair artifacts missing" }
        Write-Host "    PASS: 1.0.0.0 repair exited 0"

        Write-Host "  [Live 3/6] Verifying live silent unattended upgrade (1.0.0.0 -> 1.0.1.0, EXPLICIT=0) is rejected..."
        $l3 = Join-Path $stageRoot "live-upgrade-silent-reject.log"
        $p3 = Start-Process "msiexec.exe" -ArgumentList @("/i", "`"$UpgradeMsiPath`"", "/qn", "/l*v", "`"$l3`"") -Wait -PassThru
        if ($p3.ExitCode -ne 1603) { throw "Live silent upgrade expected 1603, got $($p3.ExitCode)" }
        if ((Get-ItemProperty $regKeyPath).ProductVersion -ne "1.0.0.0") { throw "Rejected silent upgrade modified ProductVersion!" }
        Write-Host "    PASS: Live silent upgrade rejected (1603); 1.0.0.0 intact"

        Write-Host "  [Live 4/6] Upgrading 1.0.0.0 -> 1.0.1.0 with MAYASABA_EXPLICIT_UPDATE_APPROVED=1..."
        $l4 = Join-Path $stageRoot "live-upgrade-1010.log"
        $p4 = Start-Process "msiexec.exe" -ArgumentList @("/i", "`"$UpgradeMsiPath`"", "MAYASABA_EXPLICIT_UPDATE_APPROVED=1", "/qn", "/l*v", "`"$l4`"") -Wait -PassThru
        if ($p4.ExitCode -ne 0) { throw "Live approved 1.0.1.0 upgrade failed ($($p4.ExitCode))" }
        if ((Get-ItemProperty $regKeyPath).ProductVersion -ne "1.0.1.0") { throw "Expected HKLM ProductVersion 1.0.1.0 after upgrade" }
        Write-Host "    PASS: Upgraded cleanly to 1.0.1.0"

        Write-Host "  [Live 5/6] Verifying live downgrade (1.0.1.0 -> 1.0.0.0) is rejected..."
        $l5 = Join-Path $stageRoot "live-downgrade-reject.log"
        $p5 = Start-Process "msiexec.exe" -ArgumentList @("/i", "`"$BaselineMsiPath`"", "/qn", "/l*v", "`"$l5`"") -Wait -PassThru
        if ($p5.ExitCode -ne 1603) { throw "Live downgrade expected 1603, got $($p5.ExitCode)" }
        if ((Get-ItemProperty $regKeyPath).ProductVersion -ne "1.0.1.0") { throw "Rejected downgrade modified ProductVersion!" }
        Write-Host "    PASS: Live downgrade rejected (1603); 1.0.1.0 intact"

        Write-Host "  [Live 6/6] Uninstalling 1.0.1.0 (msiexec /x)..."
        $l6 = Join-Path $stageRoot "live-uninstall-1010.log"
        $p6 = Start-Process "msiexec.exe" -ArgumentList @("/x", "`"$UpgradeMsiPath`"", "/qn", "/l*v", "`"$l6`"") -Wait -PassThru
        if ($p6.ExitCode -ne 0) { throw "Live uninstall failed ($($p6.ExitCode))" }
        if (Test-Path $installFolder) { throw "Install folder $installFolder still exists after uninstall" }
        if (Test-Path $regKeyPath) { throw "Registry key $regKeyPath still exists after uninstall" }
        if (Test-Path $shortcutPath) { throw "Start Menu shortcut $shortcutPath still exists after uninstall" }
        Write-Host "    PASS: Cleanly uninstalled 1.0.1.0"

        $verifiedChecks.Add("Live elevated per-machine lifecycle: 1.0.0.0 install -> /fa repair -> silent upgrade rejected -> approved 1.0.1.0 upgrade -> downgrade rejected -> /x clean uninstall")
    }
    else {
        if (-not $isAdmin) {
            $externalPrereqs.Add("Administrator elevation required for per-machine ALLUSERS=1 install/repair/upgrade/uninstall in ProgramFiles64Folder")
        } else {
            $externalPrereqs.Add("Live per-machine install/repair/upgrade/uninstall requires passing -ExecuteLiveInstall explicitly")
        }
    }

    if (-not $hasTrustedCert) {
        $externalPrereqs.Add("Authenticode code-signing certificate from trusted CA not provisioned (needed to sign Mayasaba.exe and Mayasaba-x64.msi for positive MSI WinVerifyTrust acceptance)")
    }
    $externalPrereqs.Add("Target matrix physical/VM hosts required for Win10, Win11 24H2/26H2, Server, S-mode, and ARM64 real-host negative installs")

    Write-Host "`n--- Verified Checks ---"
    foreach ($vc in $verifiedChecks) { Write-Host "  [VERIFIED] $vc" }
    Write-Host "`n--- Genuine External Prerequisites ---"
    foreach ($ep in $externalPrereqs) { Write-Host "  [PREREQ]   $ep" }
}
finally {
    $prodDbAfter = Get-OptionalFileHash $prodDb
    $prodWalAfter = Get-OptionalFileHash $prodWal
    $prodShmAfter = Get-OptionalFileHash $prodShm
    Write-Host "`nProd DB After    : $prodDbAfter"

    # Retain every raw msiexec/WiX log (including live-install logs when
    # -ExecuteLiveInstall was used) before the staging tree is removed, so a PASS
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
            Write-Host "Retained logs    : $retainedLogDir ($($logFiles.Count) file(s))"
        } else {
            Write-Host "Retained logs    : none produced (no .log files under $stageRoot)"
        }
        Remove-Item -Recurse -Force $stageRoot -ErrorAction SilentlyContinue
    }

    if ($prodDbBefore -ne $prodDbAfter -or $prodWalBefore -ne $prodWalAfter -or $prodShmBefore -ne $prodShmAfter) {
        throw "CRITICAL: Production database files changed! db=($prodDbBefore->$prodDbAfter) wal=($prodWalBefore->$prodWalAfter) shm=($prodShmBefore->$prodShmAfter)"
    }
}

Write-Host "`nLIFECYCLE & SIGNED-UPDATE VERIFICATION COMPLETE."
