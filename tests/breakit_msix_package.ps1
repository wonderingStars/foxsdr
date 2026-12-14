# BREAK-IT CHECK for tests\test_msix_package.ps1 (0.99.121, lane ST1): each mutant takes one behaviour out of (or puts one forbidden thing into) a COPY of installer\msix, and
# the test that guards it must go RED (exit 1). The real tree is never edited. Nothing is installed, signed or uploaded; the programs started are the test's own stand-ins.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\breakit_msix_package.ps1 -ScratchRoot <dir> -Log <file> [-Repo <root>]
param(
    [Parameter(Mandatory = $true)][string]$ScratchRoot,
    [Parameter(Mandatory = $true)][string]$Log,
    [string]$Repo = ([IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))),
    [string[]]$Only = @()    # run only these mutants by name (a run that stopped half way is finished with the rest; the log is then appended to)
)
$ErrorActionPreference = 'Stop'
# Name, file, a regular expression that must match EXACTLY once, its replacement, and the check line the RED must show (a prefix of the test's FAIL line).
$mutants = @(
    @{ Name = 'slint-exe-not-staged';     File = 'build-msix.ps1';   Find = '(?m)^    @\{ From = \(Join-Path \$SlintDir "foxsdr-slint\.exe"\);.*\r?\n'; Repl = ''; Red = 'A2 the layout holds foxsdr-slint.exe' },
    @{ Name = 'slint-dll-not-staged';     File = 'build-msix.ps1';   Find = '(?m)^    @\{ From = \(Join-Path \$SlintDir "slint_cpp\.dll"\);.*\r?\n'; Repl = ''; Red = 'A2 the layout holds slint_cpp.dll' },
    @{ Name = 'refusal-does-not-name-the-file'; File = 'build-msix.ps1'; Find = 'Fail "\$slintFile not found in \$SlintDir - '; Repl = 'Fail "a required file was not found in $SlintDir - '; Red = 'C2 ... and its message names foxsdr-slint.exe' },
    @{ Name = 'version-mismatch-ignored'; File = 'build-msix.ps1';   Find = 'if \(\$slintDisplayVersion -ne \$displayVersion\) \{'; Repl = 'if ($false) {'; Red = 'E1 a foxsdr-slint.exe that reports another version FAILS the build' },
    @{ Name = 'setup-data-not-copied';    File = 'build-msix.ps1';   Find = 'Copy-Item -LiteralPath \$f\.FullName -Destination \$setupDst -Force'; Repl = '$null = $f'; Red = 'A2 the layout holds resources/setup/plugin-bands.json' },
    @{ Name = 'entry-moved-to-new-window'; File = 'AppxManifest.xml'; Find = 'Executable="cascade\.exe"(\s+uap10:RuntimeBehavior)'; Repl = 'Executable="foxsdr-slint.exe"$1'; Red = 'B2 the application "FoxSDR"' },
    @{ Name = 'new-window-not-declared';  File = 'AppxManifest.xml'; Find = 'Executable="foxsdr-slint\.exe"(\s+uap10:RuntimeBehavior)'; Repl = 'Executable="cascade.exe"$1'; Red = 'B3 exactly one application starts foxsdr-slint.exe' },
    @{ Name = 'new-window-gets-a-tile';   File = 'AppxManifest.xml'; Find = 'AppListEntry="none" />'; Repl = 'AppListEntry="default" />'; Red = 'B4 the new window application is hidden' },
    @{ Name = 'alias-moved-to-new-window'; File = 'AppxManifest.xml'; Find = 'Executable="cascade\.exe"(\s+EntryPoint="Windows\.FullTrustApplication")'; Repl = 'Executable="foxsdr-slint.exe"$1'; Red = 'B9 the one execution alias' },
    @{ Name = 'elevation-capability-added'; File = 'AppxManifest.xml'; Find = '<Capability Name="internetClient" />'; Repl = '<Capability Name="internetClient" /><rescap:Capability Name="allowElevation" />'; Red = 'B11 the capabilities are exactly' },
    @{ Name = 'owner-script-installs-by-itself'; File = 'owner-local-check.ps1'; Find = "Step 'Step 8: removing the test package'"; Repl = "Add-AppxPackage -Path `$Msix; Step 'Step 8: removing the test package'"; Red = 'G3 it runs no install' }
)
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })   # a -File call passes a comma list as ONE string
$unknown = @($Only | Where-Object { $mutants.Name -notcontains $_ })
if ($unknown.Count) { throw ('no such mutant: ' + ($unknown -join ', ')) }
if ($Only.Count -eq 0) { Set-Content -LiteralPath $Log -Value ('breakit_msix_package ' + (Get-Date -Format s)) -Encoding UTF8 } else { Add-Content -LiteralPath $Log -Value ('breakit_msix_package (the rest: ' + ($Only -join ', ') + ') ' + (Get-Date -Format s)) -Encoding UTF8 }
function Say([string]$t) { Add-Content -LiteralPath $Log -Value $t -Encoding UTF8; Write-Host $t }
$bad = 0
foreach ($m in $mutants) {
    if ($Only.Count -gt 0 -and $Only -notcontains $m.Name) { continue }
    $dir = Join-Path $ScratchRoot ('mut-' + $m.Name + '\msix')
    if (Test-Path -LiteralPath $dir) { Remove-Item -LiteralPath $dir -Recurse -Force }
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    Get-ChildItem -LiteralPath (Join-Path $Repo 'installer\msix') -File | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $dir }
    $target = Join-Path $dir $m.File
    $text = [IO.File]::ReadAllText($target)
    $hits = [regex]::Matches($text, $m.Find).Count
    if ($hits -ne 1) { throw ('anchor for ' + $m.Name + ' matched ' + $hits + ' times, not once') }
    [IO.File]::WriteAllText($target, [regex]::Replace($text, $m.Find, $m.Repl), (New-Object Text.UTF8Encoding($false)))
    $out = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo 'tests\test_msix_package.ps1') -Repo $Repo -MsixDir $dir -ScratchRoot (Join-Path $ScratchRoot ('run-' + $m.Name)) 2>&1 | Out-String
    $code = $LASTEXITCODE
    $showed = ($out -split "`r?`n" | Where-Object { $_ -like ('FAIL  ' + $m.Red + '*') }).Count -gt 0
    $first = @($out -split "`r?`n" | Where-Object { $_ -like 'FAIL  *' })
    $line = ('{0}: test exit {1} (expected 1); the expected check went red: {2}; first FAIL: {3}' -f $m.Name, $code, $showed, $(if ($first.Count) { $first[0] } else { '(none)' }))
    Say $line
    if ($code -ne 1 -or -not $showed) { $bad++; Say ('  NOT CAUGHT: ' + $m.Name) }
}
$ran = if ($Only.Count) { $Only.Count } else { $mutants.Count }
Say ('mutants run: {0}, not caught: {1}' -f $ran, $bad)
exit $(if ($bad -eq 0) { 0 } else { 1 })
