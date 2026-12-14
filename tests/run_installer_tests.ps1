# ONE SCRIPT for every installer test that can run without installing anything (0.99.121, lane IN1): build the test programs, run the CTest ones, run the compile test of
# installer\cascade.iss and the fake-only release-install suite, and write everything to ONE log file. It runs no setup program and starts no FoxSDR program.
# NOT in this script, because it runs setup programs: tests\test_installer_cleaninstall.ps1 (needs a throwaway machine and -ThrowawayMachine).
#
#   pwsh -NoProfile -File tests\run_installer_tests.ps1 -BuildDir <a configured CMake build folder> -Log <log file> [-Repo <source root>] [-NoBuild]
param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [Parameter(Mandatory = $true)][string]$Log,
    [string]$Repo = ([IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))),
    [switch]$NoBuild
)
$ErrorActionPreference = 'Continue'
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$tmp = Join-Path $BuildDir 'tmp'
New-Item -ItemType Directory -Path $tmp -Force | Out-Null
$env:TEMP = $tmp; $env:TMP = $tmp
$env:MSBUILDDISABLENODEREUSE = '1'
Set-Content -LiteralPath $Log -Value ('run_installer_tests ' + (Get-Date -Format s) + ' repo=' + $Repo + ' build=' + $BuildDir) -Encoding UTF8
function Say([string]$t) { Add-Content -LiteralPath $Log -Value $t -Encoding UTF8 }
$fail = 0

$targets = @('test_installer_setup_start', 'test_installer_userdata', 'test_installer_wiring', 'test_installer_hold', 'test_installer_report',
             'test_linux_update', 'test_issue_report', 'test_package_identity', 'test_sys_manifest_tool')
if (-not $NoBuild) {
    Say '=== build'
    $out = & cmake --build $BuildDir --config Release --target $targets -- /m:2 /v:m 2>&1 | Out-String
    $code = $LASTEXITCODE
    Say ($out -split "`n" | Select-Object -Last 12 | Out-String)
    Say ('BUILD EXIT ' + $code)
    if ($code -ne 0) { $fail++ }
}

Say '=== ctest'
$regex = '^(test_installer_setup_start|test_installer_userdata|test_installer_wiring|test_installer_hold|test_installer_report|test_linux_update|test_issue_report|test_package_identity|test_sys_manifest_tool)$|tarball|packaging_manifests|release_package_step'
Push-Location $BuildDir
$out = & ctest -C Release -R $regex --output-on-failure --timeout 600 2>&1 | Out-String
$ctest = $LASTEXITCODE
Pop-Location
Say $out
Say ('CTEST EXIT ' + $ctest)
if ($ctest -ne 0) { $fail++ }

Say '=== tests\test_installer_setup_compile.ps1 (compiles installer\cascade.iss against a stand-in payload; runs no setup program)'
$out = & pwsh -NoProfile -File (Join-Path $Repo 'tests\test_installer_setup_compile.ps1') -ScratchRoot (Join-Path $BuildDir 'compile') 2>&1 | Out-String
$code = $LASTEXITCODE
Say $out
Say ('COMPILE TEST EXIT ' + $code)
if ($code -ne 0 -and $code -ne 77) { $fail++ }

Say '=== tests\test_release_install.ps1 (fake only: no registry, installer or release state)'
$out = & pwsh -NoProfile -File (Join-Path $Repo 'tests\test_release_install.ps1') -ScratchRoot (Join-Path $BuildDir 'release-install-fake') 2>&1 | Out-String
$code = $LASTEXITCODE
Say ($out -split "`n" | Select-Object -Last 15 | Out-String)
Say ('RELEASE INSTALL FAKE EXIT ' + $code)
if ($code -ne 0) { $fail++ }

Say ('ALL DONE: ' + $fail + ' step(s) failed')
Say ('INSTALLER TESTS EXIT ' + $fail)
exit $fail
