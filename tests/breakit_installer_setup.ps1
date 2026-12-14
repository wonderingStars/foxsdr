# BREAK-IT CHECK for tests\test_installer_setup_start.cpp and tests\test_installer_setup_compile.ps1 (0.99.121, lane IN1): each mutant takes one behaviour out of (or puts one
# forbidden thing into) a COPY of the files the tests read, and the test that guards it must go RED. The real tree is never edited. Runs no setup program.
#
#   pwsh -NoProfile -File tests\breakit_installer_setup.ps1 -TestExe <test_installer_setup_start.exe> -ScratchRoot <dir> -Log <file> [-Repo <root>]
param(
    [Parameter(Mandatory = $true)][string]$TestExe,
    [Parameter(Mandatory = $true)][string]$ScratchRoot,
    [Parameter(Mandatory = $true)][string]$Log,
    [string]$Repo = ([IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..')))
)
$ErrorActionPreference = 'Stop'
$files = @('installer\cascade.iss', 'installer\msix\build-msix.ps1', 'installer\linux\build-appimage.sh', 'tools\package-linux-tarball.sh', 'src\gui\app_window.cpp', 'src\slint\host_duties.cpp')
$mutants = @(
    @{ Name = 'no-runasoriginaluser'; File = 'installer\cascade.iss'; Find = ' skipifsilent runasoriginaluser'; Repl = ' skipifsilent'; Test = 'cpp' },
    @{ Name = 'runascurrentuser'; File = 'installer\cascade.iss'; Find = ' skipifsilent runasoriginaluser'; Repl = ' skipifsilent runascurrentuser'; Test = 'cpp' },
    @{ Name = 'launch-ticked-silent'; File = 'installer\cascade.iss'; Find = 'postinstall nowait skipifsilent runasoriginaluser'; Repl = 'postinstall nowait runasoriginaluser'; Test = 'cpp' },
    @{ Name = 'run-passes-a-parameter'; File = 'installer\cascade.iss'; Find = 'WorkingDir: "{app}"; Flags: postinstall nowait'; Repl = 'WorkingDir: "{app}"; Parameters: "--first-run-setup"; Flags: postinstall nowait'; Test = 'cpp' },
    @{ Name = 'run-bound-to-a-task'; File = 'installer\cascade.iss'; Find = 'WorkingDir: "{app}"; Flags: postinstall nowait'; Repl = 'WorkingDir: "{app}"; Tasks: desktopicon; Flags: postinstall nowait'; Test = 'cpp' },
    @{ Name = 'a-new-remembered-task'; File = 'installer\cascade.iss'; Find = '[Tasks]'; Repl = "[Tasks]`r`nName: ""runsetup""; Description: ""Run the first-time setup now""; Flags: checkedonce"; Test = 'cpp' },
    @{ Name = 'setup-data-line-removed'; File = 'installer\cascade.iss'; Find = 'Source: "..\resources\setup\*.json"; DestDir: "{app}\resources\setup"; Flags: ignoreversion skipifsourcedoesntexist'; Repl = '; removed'; Test = 'both' },
    @{ Name = 'setup-data-fails-when-absent'; File = 'installer\cascade.iss'; Find = 'Flags: ignoreversion skipifsourcedoesntexist'; Repl = 'Flags: ignoreversion'; Test = 'both' },
    @{ Name = 'msix-unguarded'; File = 'installer\msix\build-msix.ps1'; Find = 'if (Test-Path -LiteralPath $setupSrc) {'; Repl = 'if ($true) {'; Test = 'cpp' },
    @{ Name = 'appimage-unguarded'; File = 'installer\linux\build-appimage.sh'; Find = 'if [ -d "$REPO_ROOT/resources/setup" ]; then'; Repl = 'if true; then'; Test = 'cpp' },
    @{ Name = 'tarball-unguarded'; File = 'tools\package-linux-tarball.sh'; Find = 'if [ -d "$here/resources/setup" ]; then'; Repl = 'if true; then'; Test = 'cpp' },
    @{ Name = 'update-passes-a-switch'; File = 'src\gui\app_window.cpp'; Find = '        sei.lpVerb = L"open";' + "`r`n" + '        sei.lpFile = wide.c_str();'; Repl = '        sei.lpVerb = L"open";' + "`r`n" + '        sei.lpParameters = L"/FORCESETUP";' + "`r`n" + '        sei.lpFile = wide.c_str();'; Test = 'cpp' },
    @{ Name = 'update-asks-for-runas'; File = 'src\slint\host_duties.cpp'; Find = 'sei.lpVerb = L"open";'; Repl = 'sei.lpVerb = L"runas";'; Test = 'cpp' }
)
$iscc = Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe'
Set-Content -LiteralPath $Log -Value ('breakit_installer_setup ' + (Get-Date -Format s)) -Encoding UTF8
$bad = 0
function Say([string]$t) { Add-Content -LiteralPath $Log -Value $t -Encoding UTF8; Write-Host $t }
foreach ($m in $mutants) {
    $root = Join-Path $ScratchRoot ('mut-' + $m.Name)
    if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
    foreach ($f in $files) {
        $dst = Join-Path $root $f
        New-Item -ItemType Directory -Path (Split-Path -Parent $dst) -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $Repo $f) -Destination $dst
    }
    $target = Join-Path $root $m.File
    $text = [IO.File]::ReadAllText($target)
    # the working copy has CRLF line ends (autocrlf); the anchors above use CRLF where they span lines
    if (-not $text.Contains($m.Find)) { throw ('anchor not found for ' + $m.Name + ': ' + $m.Find) }
    $mut = $text.Replace($m.Find, $m.Repl)
    if ($mut -eq $text) { throw ('mutant ' + $m.Name + ' did not change the file') }
    [IO.File]::WriteAllText($target, $mut, (New-Object Text.UTF8Encoding($false)))
    $out = & $TestExe $root 2>&1 | Out-String
    $code = $LASTEXITCODE
    $fails = @($out -split "`r?`n" | Where-Object { $_ -match '^FAIL ' -and $_ -notmatch 'test_installer_setup_start\.cpp:\d+' })
    $line = ('{0}: test_installer_setup_start exit {1} (expected 1); first FAIL: {2}' -f $m.Name, $code, $(if ($fails.Count) { $fails[0] } else { '(none)' }))
    Say $line
    if ($code -ne 1) { $bad++; Say '  UNEXPECTED: the mutant was not caught by the C++ test' }
    if ($m.Test -eq 'both' -and (Test-Path -LiteralPath $iscc)) {
        $cout = & pwsh -NoProfile -File (Join-Path $Repo 'tests\test_installer_setup_compile.ps1') -IssPath $target -ScratchRoot (Join-Path $ScratchRoot ('compile-' + $m.Name)) 2>&1 | Out-String
        $ccode = $LASTEXITCODE
        $cf = @($cout -split "`r?`n" | Where-Object { $_ -match '^FAIL ' })
        Say ('{0}: test_installer_setup_compile exit {1}; {2}' -f $m.Name, $ccode, ($cf -join ' | '))
        # the removed line is caught by the compile test; a build that FAILS where the folder is absent is caught by case B
        if ($ccode -ne 1) { $bad++; Say '  UNEXPECTED: the mutant was not caught by the compile test' }
    }
}
Say ('BREAKIT DONE: ' + $bad + ' mutant(s) not caught')
exit $bad
