# THE OWNER'S LOCAL CHECK OF THE STORE PACKAGE (0.99.121, lane ST1). YOU run this, on your own PC, when you choose. No lane, test or release step runs it.
#
#   powershell -ExecutionPolicy Bypass -File installer\msix\owner-local-check.ps1 -Msix <FoxSDR-x.y.z-x64.msix> -Cer <FoxSDR-LOCAL-TEST.cer>
#
# WHAT IT SETTLES (README.md section 14 lists each as an item of section 13): whether the new window's program, started by FoxSDR's own code from inside the package, is
# STILL a packaged program (so it never offers a driver install); where the first-run setup writes its files; whether an environment variable reaches a packaged program;
# whether the setup window shows on a new profile and not on the next start; whether the package starts at all.
#
# WHAT IT CHANGES ON THIS PC, and ONLY with your typed yes at each point:
#   * it installs a TEST copy of the package (Add-AppxPackage). The package is signed by a throw-away certificate made by build-msix.ps1 -TestSign, which is not the Store's.
#     Windows will only install it after that certificate is trusted. That is a Windows trust setting, so THIS SCRIPT NEVER DOES IT: step 1 prints the one command and you run
#     it yourself in an Administrator PowerShell (the same command README.md section 7 gives).
#   * it starts FoxSDR (the Classic window, then the setup window). Radios that are plugged in WILL be opened for receiving, by the setup's Radio step. Unplug them first if
#     you do not want that. FoxSDR's usual start-up network calls (the update check to the Microsoft Store, the openHPSDR discovery broadcast on your network) can happen.
#   * it makes COPIES of your real FoxSDR settings first and compares them afterwards; it restores them (after asking) if they changed. It deletes nothing of yours.
# WHAT IT NEVER DOES: no certificate, no developer mode, no setting of Windows, no upload, no elevation prompt of its own, nothing sent to foxsdr.com or telemetry.foxsdr.com
# (it points both reports at a black hole before starting the program: if that does not reach a packaged program, step 4 tells you).
#
# Every answer is written to the result file next to this script's output folder; send that file back, or paste it.
param(
    [Parameter(Mandatory = $true)][string]$Msix,
    [Parameter(Mandatory = $true)][string]$Cer,
    [string]$Out = (Join-Path $env:USERPROFILE 'Documents\FoxSDR-store-check')
)
$ErrorActionPreference = 'Stop'
$Msix = [IO.Path]::GetFullPath($Msix); $Cer = [IO.Path]::GetFullPath($Cer)
New-Item -ItemType Directory -Path $Out -Force | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$result = Join-Path $Out ("result-$stamp.txt")
function Say([string]$t) { Write-Host $t; Add-Content -LiteralPath $result -Value $t -Encoding UTF8 }
function Ask([string]$q) { $a = Read-Host ($q + ' (y/n)'); Add-Content -LiteralPath $result -Value ("QUESTION: $q -> $a") -Encoding UTF8; return ($a -match '^[yY]') }
function Step([string]$t) { Say ''; Say ('=== ' + $t) }
Say ("FoxSDR Store package local check $stamp; package $Msix")

# ---- step 1: is the test package installed? If not, say exactly what to do and stop. Nothing is changed here. ---------------------------------------------------------------
Step 'Step 1: is the test package installed?'
$pkg = Get-AppxPackage | Where-Object { $_.Name -like 'FoxSDR*' } | Select-Object -First 1
if ($null -eq $pkg) {
    Say 'The test package is not installed. This script will not install it for you, because Windows only accepts it after the test certificate is trusted, and that is your decision.'
    Say 'Do these two things, then run this script again:'
    Say ('  1. In a PowerShell opened with "Run as administrator" (this adds the throw-away test certificate to Windows'' Trusted People list; README.md section 7 says how to remove it again):')
    Say ('       Import-Certificate -FilePath "' + $Cer + '" -CertStoreLocation Cert:\LocalMachine\TrustedPeople')
    Say '  2. In an ordinary PowerShell:'
    Say ('       Add-AppxPackage -Path "' + $Msix + '"')
    Say ('Then run this script again. Result so far: ' + $result)
    exit 0
}
Say ('Installed: ' + $pkg.PackageFullName + '  at ' + $pkg.InstallLocation)
Step 'Step 2: what is inside the installed package (read only)'
foreach ($f in 'cascade.exe', 'foxsdr-slint.exe', 'slint_cpp.dll', 'SoapySDR.dll', 'resources\setup\plugin-bands.json', 'resources\setup\antenna-reach.json') {
    Say ('  ' + $f + ': ' + $(if (Test-Path -LiteralPath (Join-Path $pkg.InstallLocation $f)) { 'present' } else { 'MISSING' }))
}
$manifestText = [IO.File]::ReadAllText((Join-Path $pkg.InstallLocation 'AppxManifest.xml'))
Say ('  applications declared: ' + ([regex]::Matches($manifestText, '<Application ').Count))

# ---- step 3: back up the real settings (copies), and make a scratch place for this test ----------------------------------------------------------------------------------
Step 'Step 3: copies of your real FoxSDR settings, and a scratch place for the test'
if (Get-Process -Name cascade, foxsdr-slint -ErrorAction SilentlyContinue) { Say 'FoxSDR is running. Close it (through its window), then run this script again.'; exit 0 }
$realRoaming = Join-Path $env:APPDATA 'foxsdr'
$realLocal = Join-Path $env:LOCALAPPDATA 'FoxSDR'
# (%LOCALAPPDATA%\foxsdr\plugins and %LOCALAPPDATA%\FoxSDR\logs are one folder: Windows ignores the case of a name)
$backup = Join-Path $Out "settings-copy-$stamp"
$listBefore = @{}
$copyOf = @{}
New-Item -ItemType Directory -Path $backup -Force | Out-Null
foreach ($d in $realRoaming, $realLocal) {
    if (Test-Path -LiteralPath $d) {
        $copyOf[$d] = Join-Path $backup ($d -replace '[:\\]', '_')
        Copy-Item -LiteralPath $d -Destination $copyOf[$d] -Recurse -Force
        $listBefore[$d] = @(Get-ChildItem -LiteralPath $d -Recurse -File -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName + '|' + $_.Length + '|' + $_.LastWriteTimeUtc.Ticks })
        Say ('  copied ' + $d + ' (' + $listBefore[$d].Count + ' files)')
    } else { $listBefore[$d] = @(); Say ('  no ' + $d + ' on this PC') }
}
$scratch = Join-Path $Out "scratch-profile-$stamp"
New-Item -ItemType Directory -Path (Join-Path $scratch 'Roaming'), (Join-Path $scratch 'Local') -Force | Out-Null
$env:APPDATA = Join-Path $scratch 'Roaming'
$env:LOCALAPPDATA = Join-Path $scratch 'Local'
$env:FOXSDR_TELEMETRY_URL = 'http://127.0.0.1:9'
$env:FOXSDR_CRASH_URL = 'http://127.0.0.1:9'
Say ('  this PowerShell now points APPDATA and LOCALAPPDATA at ' + $scratch + ' and both report addresses at a black hole. If FoxSDR honours that, your real settings stay untouched.')
if (-not (Ask 'Ready to start FoxSDR once, on the new scratch profile? (unplug radios first if you do not want them opened)')) { Say 'Stopped by you.'; exit 0 }

# ---- step 4: start it through the alias, as a person would; look at what happens --------------------------------------------------------------------------------------------
Step 'Step 4: first start on a new profile'
Say 'Starting: foxsdr  (the package''s Classic program, through its alias)'
$aliasVersion = & foxsdr --version 2>&1 | Out-String
Say ('  foxsdr --version printed: ' + $aliasVersion.Trim())
Start-Process -FilePath 'foxsdr'
Read-Host 'A FoxSDR window should open. Look at it, work through what you see (do NOT press anything you would not press normally), then press Enter here'
[void](Ask 'Did the first-time SETUP window appear BEFORE the main FoxSDR window?')
[void](Ask 'On the Radio step: was there a button that INSTALLS A DRIVER? (the right answer is NO)')
[void](Ask 'On the Look step: did it say anything like "this version opens in the classic window"? (the right answer is NO, once this version is built)')
[void](Ask 'Did you finish the setup and choose Simple?')
Read-Host 'Now close FoxSDR through its own window (the X), then press Enter'
Say ('  FoxSDR still running after you closed it: ' + [bool](Get-Process -Name cascade, foxsdr-slint -ErrorAction SilentlyContinue))

# ---- step 5: where did the files go? ---------------------------------------------------------------------------------------------------------------------------------------
Step 'Step 5: where the files landed'
$scratchFiles = @(Get-ChildItem -LiteralPath $scratch -Recurse -File -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName.Substring($scratch.Length) })
Say ('  files under the scratch profile: ' + $scratchFiles.Count)
$scratchFiles | Select-Object -First 60 | ForEach-Object { Say ('    ' + $_) }
$pk = Join-Path (Join-Path ($env:USERPROFILE) 'AppData\Local\Packages') ($pkg.PackageFamilyName)
Say ('  package private folder exists: ' + (Test-Path -LiteralPath $pk) + '  (' + $pk + ')')
$changed = @()
foreach ($d in $realRoaming, $realLocal) {
    $now = if (Test-Path -LiteralPath $d) { @(Get-ChildItem -LiteralPath $d -Recurse -File -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName + '|' + $_.Length + '|' + $_.LastWriteTimeUtc.Ticks }) } else { @() }
    if ((Compare-Object $listBefore[$d] $now -ErrorAction SilentlyContinue)) { $changed += $d }
}
# the first-run setup writes next to config.json; the log lines say whether each program knew it was packaged
Say ('  scratch profile has first-run setup files: ' + [bool]($scratchFiles | Where-Object { $_ -match 'first-run|config\.json' }))
Say ('  your REAL settings folders changed: ' + $(if ($changed.Count) { $changed -join ', ' } else { 'none' }))
Get-ChildItem -LiteralPath $scratch -Recurse -Filter *.log -ErrorAction SilentlyContinue | ForEach-Object {
    Select-String -LiteralPath $_.FullName -Pattern 'Store package', 'setup:' -SimpleMatch -ErrorAction SilentlyContinue | Select-Object -First 8 | ForEach-Object { Say ('  log ' + (Split-Path -Leaf $_.Path) + ': ' + $_.Line.Trim()) }
}
if ($changed.Count) {
    Say 'Your real settings changed: the packaged program did NOT use the scratch profile (an environment variable does not reach it, or its files are not where the environment says).'
    if (Ask 'Put the copies of your real settings back now?') {
        foreach ($d in $changed) {
            if ($copyOf.ContainsKey($d)) { Copy-Item -Path (Join-Path $copyOf[$d] '*') -Destination $d -Recurse -Force; Say ('  restored ' + $d + ' from ' + $copyOf[$d]) }
            else { Say ('  ' + $d + ' did not exist before; it was created by the test: delete it yourself if you want it gone (this script deletes nothing)') }
        }
    }
}

# ---- step 6: the second start: setup must not come again; the chosen look must open -----------------------------------------------------------------------------------------
Step 'Step 6: the second start on the same profile'
if (Ask 'Start FoxSDR a second time now?') {
    Start-Process -FilePath 'foxsdr'
    Read-Host 'Look at the window, then close it through its X and press Enter'
    [void](Ask 'Did the first-time SETUP appear again? (the right answer is NO)')
    [void](Ask 'Did FoxSDR open in the look you chose (Simple)? (YES is the wanted answer; NO is expected until the program change in REPORT-ST1.md finding F2 is built)')
}

# ---- step 7: optional, only you can do it: the elevated start ---------------------------------------------------------------------------------------------------------------
Step 'Step 7 (optional): an elevated start'
Say 'If you want item 9 checked: open an Administrator PowerShell yourself, type  foxsdr  and answer the permission prompt yourself. FoxSDR''s setup should show ONE plain stop sentence and write nothing. This script does not do it.'

# ---- step 8: leave nothing behind ------------------------------------------------------------------------------------------------------------------------------------------
Step 'Step 8: removing the test package'
Say 'To remove the test copy and the test certificate (ordinary PowerShell, then Administrator PowerShell), see README.md section 7 "Undo all of it". The scratch profile and the copies of your settings are in:'
Say ('  ' + $Out + '  (delete that folder when you are done; this script deletes nothing)')
Say ('Result file: ' + $result)
