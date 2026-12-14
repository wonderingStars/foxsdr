# COMPILES (never runs) installer\cascade.iss twice against a FAKE payload, to prove what no source scan can: that the compiler accepts the script, that the
# first-run setup's data files go into the setup program when resources\setup exists, and that a build where that folder is absent still compiles (0.99.121,
# lane IN1). Nothing is installed or started: ISCC writes a setup.exe into the scratch folder and that file is never run.
#
#   pwsh -NoProfile -File tests\test_installer_setup_compile.ps1 [-ScratchRoot <dir>] [-Iscc <ISCC.exe>] [-IssPath <a copy of cascade.iss>]
#
# Cases: (A) resources\setup holds plugin-bands.json and antenna-reach.json -> the compile succeeds and the compiler's own listing names both files;
#        (B) no resources\setup folder at all -> the compile still succeeds and the listing names neither;
#        (C) the compile of (A) is also done with /DSlintIsApp=0 (the classic installer) and still lists both.
# The files named here are stand-ins written by this script; the real ones come from the setup model lane and are never read.
param(
    [string]$IssPath = (Join-Path $PSScriptRoot '..\installer\cascade.iss'),
    [string]$ScratchRoot = (Join-Path $PSScriptRoot '..\build\installer-setup-compile-test'),
    [string]$Iscc = (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe')
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$IssPath = [IO.Path]::GetFullPath($IssPath)
$run = Join-Path ([IO.Path]::GetFullPath($ScratchRoot)) ('run-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $run -Force | Out-Null
$script:checks = 0; $script:failed = 0
function Check([bool]$Ok, [string]$Name) {
    $script:checks++
    if (-not $Ok) { $script:failed++ }
    Write-Host (($(if ($Ok) { 'ok    ' } else { 'FAIL  ' })) + $Name)
}
if (-not (Test-Path -LiteralPath $Iscc)) { Write-Host ('SKIP: ISCC not found: ' + $Iscc); exit 77 }

function New-Tree([string]$Name, [bool]$WithSetupData) {
    $t = Join-Path $run $Name
    foreach ($d in 'installer', 'resources\icon', 'resources\bandplans', 'fake\release\softgl', 'fake\slint', 'fake\crt') { New-Item -ItemType Directory -Path (Join-Path $t $d) -Force | Out-Null }
    Copy-Item -LiteralPath $IssPath -Destination (Join-Path $t 'installer\cascade.iss')
    foreach ($f in 'POSTINSTALL.txt', 'THIRD-PARTY-LICENSES.txt') { Copy-Item -LiteralPath (Join-Path $repoRoot ('installer\' + $f)) -Destination (Join-Path $t ('installer\' + $f)) }
    Copy-Item -LiteralPath (Join-Path $repoRoot 'LICENSE') -Destination (Join-Path $t 'LICENSE')
    Copy-Item -LiteralPath (Join-Path $repoRoot 'resources\icon\foxsdr.ico') -Destination (Join-Path $t 'resources\icon\foxsdr.ico')
    Get-ChildItem -LiteralPath (Join-Path $repoRoot 'resources\bandplans') -Filter *.json | Select-Object -First 1 | Copy-Item -Destination (Join-Path $t 'resources\bandplans')
    foreach ($f in 'release\cascade.exe', 'release\SoapySDR.dll', 'release\softgl\opengl32.dll', 'release\softgl\libgallium_wgl.dll', 'slint\foxsdr-slint.exe', 'slint\slint_cpp.dll', 'crt\msvcp140.dll', 'crt\vcruntime140.dll', 'crt\vcruntime140_1.dll') {
        Set-Content -LiteralPath (Join-Path $t ('fake\' + $f)) -Value ('stand-in ' + $f) -Encoding ASCII
    }
    if ($WithSetupData) {
        $s = Join-Path $t 'resources\setup'
        New-Item -ItemType Directory -Path $s -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $s 'plugin-bands.json') -Value '{"stand-in":1}' -Encoding ASCII
        Set-Content -LiteralPath (Join-Path $s 'antenna-reach.json') -Value '{"stand-in":2}' -Encoding ASCII
    }
    return $t
}
function Invoke-Compile([string]$Tree, [string[]]$Extra) {
    $out = Join-Path $Tree 'out'
    $args = @(('/O' + $out), '/Fsetup-test', '/Q', ('/DBuildDir=' + (Join-Path $Tree 'fake\release')), ('/DSlintDir=' + (Join-Path $Tree 'fake\slint')),
              ('/DVcCrtDir=' + (Join-Path $Tree 'fake\crt')), '/DAppVersion=0.0.1-compile-test', '/DAppVersionNumeric=0.0.1') + $Extra + @((Join-Path $Tree 'installer\cascade.iss'))
    # /Q is quiet; the file list is wanted, so the listing is asked for with the verbose switch of the compiler instead.
    $args = $args | Where-Object { $_ -ne '/Q' }
    $text = & $Iscc @args 2>&1 | Out-String
    return [pscustomobject]@{ Code = $LASTEXITCODE; Text = $text; Setup = (Join-Path $out 'setup-test.exe') }
}

# (A) with the setup data
$a = Invoke-Compile (New-Tree 'with-data' $true) @()
Set-Content -LiteralPath (Join-Path $run 'iscc-A.log') -Value $a.Text
Check ($a.Code -eq 0) ('A: the script compiles with resources\setup present (exit ' + $a.Code + ')')
Check (Test-Path -LiteralPath $a.Setup) 'A: a setup program was written'
Check ($a.Text -match 'Compressing:.*resources.setup.plugin-bands\.json') 'A: the compiler lists plugin-bands.json'
Check ($a.Text -match 'Compressing:.*resources.setup.antenna-reach\.json') 'A: the compiler lists antenna-reach.json'
Check ($a.Text -notmatch 'resources.setup not found') 'A: no missing-data warning when the folder is there'

# (B) without the folder
$b = Invoke-Compile (New-Tree 'without-data' $false) @()
Set-Content -LiteralPath (Join-Path $run 'iscc-B.log') -Value $b.Text
Check ($b.Code -eq 0) ('B: the script still compiles where resources\setup is absent (exit ' + $b.Code + ')')
Check (Test-Path -LiteralPath $b.Setup) 'B: a setup program was written'
Check ($b.Text -notmatch 'Compressing:.*plugin-bands\.json' -and $b.Text -notmatch 'Compressing:.*antenna-reach\.json') 'B: nothing of the setup data is listed'
Check ($b.Text -match 'resources.setup not found') 'B: the compiler says out loud that the setup data is missing'

# (C) the classic installer
$c = Invoke-Compile (New-Tree 'classic' $true) @('/DSlintIsApp=0')
Set-Content -LiteralPath (Join-Path $run 'iscc-C.log') -Value $c.Text
Check ($c.Code -eq 0) ('C: the classic installer compiles (exit ' + $c.Code + ')')
Check ($c.Text -match 'Compressing:.*resources.setup.plugin-bands\.json' -and $c.Text -match 'Compressing:.*resources.setup.antenna-reach\.json') 'C: the classic installer lists both files'

Write-Host ('test_installer_setup_compile: ' + $script:checks + ' checks, ' + $script:failed + ' failed; logs in ' + $run)
if ($script:failed -gt 0) { exit 1 }
exit 0
