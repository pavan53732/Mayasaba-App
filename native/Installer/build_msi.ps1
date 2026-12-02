<#
.SYNOPSIS
    Repeatable WiX 6 MSI build script for Mayasaba (Release x64).
.DESCRIPTION
    Packages the self-contained Release x64 WinUI 3 payload from native\Mayasaba\bin\x64\Release
    into native\Installer\out\Mayasaba-x64.msi using WiX Toolset 6.0.2, runs ICE validation,
    and writes a matching .sha256 digest file.

    Automatically maps a temporary subst drive when the repository path is long enough to
    trigger Windows MAX_PATH failures in WiX native cabinet compression (wixnative.exe).
#>
[CmdletBinding()]
param(
    [string]$ProductVersion = "1.0.0.0",
    [string]$WixExe = "$env:USERPROFILE\.dotnet\tools\wix.exe",
    [string]$UiExtensionDll = "$env:USERPROFILE\.nuget\packages\wixtoolset.ui.wixext\6.0.2\wixext6\WixToolset.UI.wixext.dll",
    [string]$PayloadDir = "",
    [string]$OutputDir = "",
    [string]$MsiFileName = "Mayasaba-x64.msi",
    [switch]$SkipValidate
)

$ErrorActionPreference = "Stop"

if ($ProductVersion -notmatch '^\d+\.\d+\.\d+\.\d+$') {
    throw "ProductVersion must be a four-part numeric version (e.g. 1.0.0.0 or 1.0.1.0), got: $ProductVersion"
}
if ([string]::IsNullOrWhiteSpace($MsiFileName) -or -not $MsiFileName.EndsWith(".msi", [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "MsiFileName must end with .msi, got: $MsiFileName"
}

$installerDir = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $installerDir "..\..")).Path
if ([string]::IsNullOrWhiteSpace($PayloadDir)) {
    $PayloadDir = Join-Path $repoRoot "native\Mayasaba\bin\x64\Release"
}
if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $OutputDir = Join-Path $installerDir "out"
}

if (-not (Test-Path $WixExe)) {
    throw "WiX CLI not found at: $WixExe"
}
if (-not (Test-Path $UiExtensionDll)) {
    throw "WixToolset.UI.wixext.dll not found at: $UiExtensionDll"
}
if (-not (Test-Path (Join-Path $PayloadDir "Mayasaba.exe"))) {
    throw "Release payload missing Mayasaba.exe at: $PayloadDir. Build Mayasaba Release|x64 first."
}

New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$objDir = Join-Path $installerDir "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

# Pick an unused drive letter for subst when repo path is long (>120 chars) so wixnative.exe stays under MAX_PATH.
$substDrive = $null
$workRoot = $repoRoot
if ($repoRoot.Length -gt 120) {
    $usedLetters = (Get-PSDrive -PSProvider FileSystem).Name
    foreach ($candidate in @('W','V','U','T','S','R','Q','P','N','M','Z','Y','X')) {
        if ($usedLetters -notcontains $candidate) {
            $substDrive = "${candidate}:"
            break
        }
    }
    if (-not $substDrive) {
        throw "No free drive letter available for temporary subst short-path mapping."
    }
    cmd /c "subst $substDrive `"$repoRoot`"" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to map temporary subst drive $substDrive -> $repoRoot"
    }
    $workRoot = "$substDrive\"
}

try {
    function Convert-ToWorkPath([string]$absPath) {
        if ($substDrive -and $absPath.StartsWith($repoRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
            $rel = $absPath.Substring($repoRoot.Length).TrimStart('\')
            return (Join-Path $workRoot $rel)
        }
        return $absPath
    }

    $wxsPath = Convert-ToWorkPath (Join-Path $installerDir "Package.wxs")
    $workPayload = Convert-ToWorkPath (Resolve-Path $PayloadDir).Path
    $workObj = Convert-ToWorkPath (Resolve-Path $objDir).Path
    $outMsiAbs = Join-Path (Resolve-Path $OutputDir).Path $MsiFileName
    $workOutMsi = Convert-ToWorkPath $outMsiAbs

    if (Test-Path $outMsiAbs) { Remove-Item -Force $outMsiAbs }
    $outPdbAbs = [System.IO.Path]::ChangeExtension($outMsiAbs, ".wixpdb")
    if (Test-Path $outPdbAbs) { Remove-Item -Force $outPdbAbs }

    $wixVer = (& $WixExe --version).Trim()
    Write-Host "Building Mayasaba MSI using WiX $wixVer"
    Write-Host "  ProductVersion : $ProductVersion"
    Write-Host "  PayloadDir     : $workPayload"
    Write-Host "  OutputMsi      : $outMsiAbs"

    & $WixExe build $wxsPath `
        -arch x64 `
        -culture en-US `
        -ext $UiExtensionDll `
        -d "ProductVersion=$ProductVersion" `
        -d "PayloadDir=$workPayload" `
        -intermediatefolder $workObj `
        -o $workOutMsi

    if ($LASTEXITCODE -ne 0) {
        throw "wix build failed with exit code $LASTEXITCODE"
    }

    if (-not $SkipValidate) {
        Write-Host "Running WiX MSI ICE validation..."
        & $WixExe msi validate $workOutMsi
        if ($LASTEXITCODE -ne 0) {
            throw "wix msi validate failed with exit code $LASTEXITCODE"
        }
    }

    $hash = (Get-FileHash -Path $outMsiAbs -Algorithm SHA256).Hash
    $size = (Get-Item -Path $outMsiAbs).Length
    $shaFile = "$outMsiAbs.sha256"
    "$hash *$([System.IO.Path]::GetFileName($outMsiAbs))" | Set-Content -Path $shaFile -Encoding ascii

    Write-Host "MSI build complete:"
    Write-Host "  Path   : $outMsiAbs"
    Write-Host "  Size   : $size bytes"
    Write-Host "  SHA256 : $hash"
}
finally {
    if ($substDrive) {
        cmd /c "subst $substDrive /D" | Out-Null
    }
}
