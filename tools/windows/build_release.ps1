# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the two programs of the Windows release, dsd-neo.exe and the window
# dsd-neo-gui.exe, with the win-msvc-release preset, and checks their hardening.
# windows-pr's build-native-msvc and windows-ci's release package both run it, from a
# Visual Studio developer shell with the vcpkg packages installed; package_release.ps1
# makes the ZIP from what it leaves.
[CmdletBinding()]
param(
    # The Qt kit for the window (tools/ci_fetch_qt.sh windows).
    [Parameter(Mandatory = $true)]
    [string]$QtKit,

    # A compiler cache to run the compiler through, such as sccache; empty for none.
    [AllowEmptyString()]
    [string]$CompilerLauncher = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
Import-Module (Join-Path $PSScriptRoot 'release_tree_checks.psm1') -Force

# CMake takes a backslash in a list of paths for an escape.
$kit = (Resolve-Path -LiteralPath $QtKit).ProviderPath.Replace('\', '/')
Push-Location -LiteralPath (Join-Path $PSScriptRoot '../..')
try {
    # For any x64 PC, not the build machine's own processor (DSD_ENABLE_NATIVE).
    cmake --preset win-msvc-release `
        -DDSD_ENABLE_NATIVE=OFF `
        -DDSD_ENABLE_QT_UI=ON `
        "-DCMAKE_PREFIX_PATH=$kit" `
        "-DCMAKE_C_COMPILER_LAUNCHER=$CompilerLauncher" `
        "-DCMAKE_CXX_COMPILER_LAUNCHER=$CompilerLauncher" `
        -DDSD_REQUIRE_RTLSDR=ON `
        -DDSD_REQUIRE_AIRSPY=ON `
        -DDSD_REQUIRE_SOAPYSDR=ON
    if ($LASTEXITCODE -ne 0) { throw "CMake could not configure the release (exit $LASTEXITCODE)" }
    Assert-BuildQtKit -Build 'build/win-msvc-release' -Kit $kit
    cmake --build --preset win-msvc-release
    if ($LASTEXITCODE -ne 0) { throw "The release did not build (exit $LASTEXITCODE)" }
    foreach ($program in @('dsd-cli/dsd-neo.exe', 'dsd-gui/dsd-neo-gui.exe')) {
        ./tools/check_release_hardening.ps1 "build/win-msvc-release/apps/$program"
    }
} finally {
    Pop-Location
}
