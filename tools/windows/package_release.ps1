# SPDX-License-Identifier: GPL-3.0-or-later
# Makes the Windows ZIP from what build_release.ps1 built, and checks it:
#   1. the directions to Qt's source code, which go into the ZIP and beside it
#      (<Zip>.qt-source.txt);
#   2. the release tree, staged and checked;
#   3. the ZIP;
#   4. the same checks on the ZIP unpacked into a new folder, as a user gets it.
# windows-pr's build-native-msvc and windows-ci's release package both run it.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$BuildDir,

    # vcpkg's installed tree for the target triplet (vcpkg_installed\<triplet>).
    [Parameter(Mandatory = $true)]
    [string]$InstalledDir,

    # The Qt kit the build used (tools/ci_fetch_qt.sh windows).
    [Parameter(Mandatory = $true)]
    [string]$QtKit,

    # A new or empty folder for the release tree.
    [Parameter(Mandatory = $true)]
    [string]$StageDir,

    [Parameter(Mandatory = $true)]
    [string]$Zip,

    # Where the source code of this very build of dsd-neo is.
    [Parameter(Mandatory = $true)]
    [string]$DsdSource
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
Import-Module (Join-Path $PSScriptRoot 'release_tree_checks.psm1') -Force

$build = (Resolve-Path -LiteralPath $BuildDir).ProviderPath
$kit = (Resolve-Path -LiteralPath $QtKit).ProviderPath
$zipPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Zip)
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $zipPath) | Out-Null

# Where the qt-windows record says staging takes licenses/Qt-SOURCE.txt from.
$source = Join-Path $build 'qt-source/qt-source.txt'
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $source) | Out-Null
Invoke-PythonTool -Arguments @('qt_source_directions.py', 'directions', '--qt-version', (Get-PinnedQtVersion),
    '--qt-kit', $kit, '--system', 'windows', '--package', (Split-Path -Leaf $zipPath), '--dsd-source', $DsdSource, '--output', $source)
Copy-Item -Force -LiteralPath $source -Destination "$zipPath.qt-source.txt"

& (Join-Path $PSScriptRoot 'stage_release_tree.ps1') -BuildDir $build -StageDir $StageDir -InstalledDir $InstalledDir -QtKit $kit
$stage = (Resolve-Path -LiteralPath $StageDir).ProviderPath
& (Join-Path $PSScriptRoot 'verify_release_tree.ps1') -Root $stage -QtKit $kit

if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -Force -LiteralPath $zipPath
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($stage, $zipPath)
$megabytes = [math]::Round((Get-Item -LiteralPath $zipPath).Length / 1MB, 1)
Write-Host "Archived $zipPath ($megabytes MB)"

$tempBase = $env:RUNNER_TEMP
if (-not $tempBase) {
    $tempBase = [System.IO.Path]::GetTempPath()
}
$unpacked = Join-Path $tempBase ('dsd-neo-msvc-' + [guid]::NewGuid().ToString('N'))
try {
    [System.IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $unpacked)
    & (Join-Path $PSScriptRoot 'verify_release_tree.ps1') -Root $unpacked -QtKit $kit
} finally {
    Remove-Item -LiteralPath $unpacked -Recurse -Force -ErrorAction SilentlyContinue
}
$global:LASTEXITCODE = 0
