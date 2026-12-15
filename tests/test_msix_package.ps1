# THE STORE PACKAGE HOLDS BOTH PROGRAMS AND THE FIRST-RUN SETUP'S DATA (0.99.121, lane ST1).
#
# Runs the REAL installer\msix\build-msix.ps1 with the REAL Windows SDK tools (makepri, makeappx) against a FAKE payload (stand-in programs that print a version,
# stand-in DLLs, the two real setup data names), then reads what the script staged and what makeappx packed. It signs nothing, installs nothing, uploads nothing and
# starts no FoxSDR program: the only programs started are the two tiny stand-ins this script compiles into its own scratch folder.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\test_msix_package.ps1 [-ScratchRoot <dir>] [-MsixDir <a copy of installer\msix>] [-Repo <source root>]
#
# Cases
#   A  everything present: the script succeeds; the layout holds cascade.exe, foxsdr-slint.exe, slint_cpp.dll, SoapySDR.dll, softgl\*, the two setup data files and
#      the band plans, and nothing else that runs (exactly two programs); the packed .msix, unpacked again by makeappx, holds the same files.
#   B  the manifest: the entry point (Application "FoxSDR" and the foxsdr.exe alias) stays cascade.exe, so an existing Store profile opens as it did before; the
#      new window's program is a second declared Application, hidden from Start; both are full trust; no elevation capability; the foxsdr: protocol stays on the entry.
#   C  foxsdr-slint.exe missing: the script FAILS, says which file, and writes no package (a Store package that quietly lost the new window is the 0.99.120 shape).
#   D  slint_cpp.dll missing: the same.
#   E  the two programs disagree about their version: the script FAILS (a mixed pair is a package nobody built).
#   F  the setup data folder absent: the script still builds (IN1's rule, pinned in test_installer_setup_start) and says so.
#   G  the owner's check script (installer\msix\owner-local-check.ps1) parses, and installs, trusts and removes NOTHING by itself: no Add-AppxPackage / Remove-AppxPackage /
#      Import-Certificate / developer-mode / registry call outside a printed instruction line.
# Exit: 0 all passed, 1 a check failed, 77 the tools to run it are missing (SDK, Python with Pillow, .NET csc).
param(
    [string]$Repo = ([IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))),
    [string]$MsixDir = '',
    [string]$ScratchRoot = ''
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
if ($MsixDir -eq '') { $MsixDir = Join-Path $Repo 'installer\msix' }
if ($ScratchRoot -eq '') { $ScratchRoot = Join-Path $Repo 'build\msix-package-test' }
$run = Join-Path ([IO.Path]::GetFullPath($ScratchRoot)) ('run-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $run -Force | Out-Null
$script:checks = 0; $script:failed = 0
function Check([bool]$Ok, [string]$Name) {
    $script:checks++
    if (-not $Ok) { $script:failed++ }
    Write-Host (($(if ($Ok) { 'ok    ' } else { 'FAIL  ' })) + $Name)
}

# ---- the tools this needs: said plainly when one is missing --------------------------------------------------------------------------------------------------------------
$sdkRoot = 'C:\Program Files (x86)\Windows Kits\10\bin'
$sdk = $null
if (Test-Path -LiteralPath $sdkRoot) {
    $sdk = Get-ChildItem -LiteralPath $sdkRoot -Directory | Where-Object { $_.Name -match '^10\.' -and (Test-Path (Join-Path $_.FullName 'x64\makeappx.exe')) -and (Test-Path (Join-Path $_.FullName 'x64\makepri.exe')) } | Sort-Object Name | Select-Object -Last 1
}
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$havePy = $false
try { & py -3.14 -c 'import PIL' 2>$null; $havePy = ($LASTEXITCODE -eq 0) } catch { $havePy = $false }
if ($null -eq $sdk -or -not (Test-Path -LiteralPath $csc) -or -not $havePy) {
    Write-Host ('SKIP: needs the Windows SDK (makeappx, makepri), the .NET csc and Python 3.14 with Pillow; sdk=' + [bool]$sdk + ' csc=' + (Test-Path -LiteralPath $csc) + ' pillow=' + $havePy)
    exit 77
}
$makeappx = Join-Path $sdk.FullName 'x64\makeappx.exe'

# ---- stand-in programs: they print the version line the script reads, and do nothing else -------------------------------------------------------------------------------
$standIn = Join-Path $run 'stand-in'
New-Item -ItemType Directory -Path $standIn -Force | Out-Null
function New-StandIn([string]$Path, [string]$Version) {
    $src = Join-Path $standIn ([IO.Path]::GetFileNameWithoutExtension($Path) + '-' + $Version.Replace('.', '_') + '.cs')
    [IO.File]::WriteAllText($src, 'class P { static int Main(string[] a) { System.Console.WriteLine("FoxSDR ' + $Version + '"); return 0; } }')
    & $csc /nologo /target:exe ('/out:' + $Path) $src | Out-Null
    if ($LASTEXITCODE -ne 0) { throw ('could not compile the stand-in ' + $Path) }
}

function New-Tree([string]$Name, [switch]$NoSlintExe, [switch]$NoSlintDll, [switch]$NoSetupData, [string]$SlintVersion = '0.99.121') {
    $t = Join-Path $run $Name
    foreach ($d in 'installer\msix', 'resources\icon', 'resources\bandplans', 'fake\release\softgl', 'fake\slint', 'fake\crt') { New-Item -ItemType Directory -Path (Join-Path $t $d) -Force | Out-Null }
    Get-ChildItem -LiteralPath $MsixDir -File | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $t 'installer\msix') }
    foreach ($f in 'POSTINSTALL.txt', 'THIRD-PARTY-LICENSES.txt') { Copy-Item -LiteralPath (Join-Path $Repo ('installer\' + $f)) -Destination (Join-Path $t ('installer\' + $f)) }
    Copy-Item -LiteralPath (Join-Path $Repo 'LICENSE') -Destination (Join-Path $t 'LICENSE')
    Copy-Item -LiteralPath (Join-Path $Repo 'resources\icon\generate_icon.py') -Destination (Join-Path $t 'resources\icon\generate_icon.py')
    Get-ChildItem -LiteralPath (Join-Path $Repo 'resources\bandplans') -Filter *.json | Select-Object -First 2 | Copy-Item -Destination (Join-Path $t 'resources\bandplans')
    New-StandIn (Join-Path $t 'fake\release\cascade.exe') '0.99.121'
    foreach ($f in 'release\SoapySDR.dll', 'release\softgl\opengl32.dll', 'release\softgl\libgallium_wgl.dll', 'crt\msvcp140.dll', 'crt\vcruntime140.dll', 'crt\vcruntime140_1.dll') {
        Set-Content -LiteralPath (Join-Path $t ('fake\' + $f)) -Value ('stand-in ' + $f) -Encoding ASCII
    }
    if (-not $NoSlintExe) { New-StandIn (Join-Path $t 'fake\slint\foxsdr-slint.exe') $SlintVersion }
    if (-not $NoSlintDll) { Set-Content -LiteralPath (Join-Path $t 'fake\slint\slint_cpp.dll') -Value 'stand-in slint_cpp.dll' -Encoding ASCII }
    if (-not $NoSetupData) {
        $s = Join-Path $t 'resources\setup'
        New-Item -ItemType Directory -Path $s -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $s 'plugin-bands.json') -Value '{"stand-in":1}' -Encoding ASCII
        Set-Content -LiteralPath (Join-Path $s 'antenna-reach.json') -Value '{"stand-in":2}' -Encoding ASCII
    }
    return $t
}

function Invoke-Build([string]$Tree) {
    $script = Join-Path $Tree 'installer\msix\build-msix.ps1'
    $args = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $script, '-Force',
              '-BuildDir', (Join-Path $Tree 'fake\release'), '-SlintDir', (Join-Path $Tree 'fake\slint'), '-VcCrtDir', (Join-Path $Tree 'fake\crt'))
    # Windows PowerShell 5.1, the way README.md section 1 says the script is run. Its output goes to files and is read, never trusted: a native command's stderr
    # inside a 5.1 pipeline becomes a terminating error under $ErrorActionPreference = Stop (the script's own comment says so), which would hide the real answer.
    $so = Join-Path $Tree 'build.out.txt'; $se = Join-Path $Tree 'build.err.txt'
    $p = Start-Process -FilePath 'powershell.exe' -ArgumentList $args -Wait -PassThru -NoNewWindow -RedirectStandardOutput $so -RedirectStandardError $se
    $text = ([IO.File]::ReadAllText($so) + [IO.File]::ReadAllText($se))
    return [pscustomobject]@{ Code = $p.ExitCode; Text = $text; Layout = (Join-Path $Tree 'installer\msix\Layout'); Output = (Join-Path $Tree 'installer\msix\Output') }
}

function Rel([string]$Root) {
    if (-not (Test-Path -LiteralPath $Root)) { return @() }
    $base = (Resolve-Path -LiteralPath $Root).Path.TrimEnd('\') + '\'
    return @(Get-ChildItem -LiteralPath $Root -Recurse -File | ForEach-Object { $_.FullName.Substring($base.Length).Replace('\', '/') })
}

# ---- A: everything present --------------------------------------------------------------------------------------------------------------------------------------------------
$a = Invoke-Build (New-Tree 'all-present')
Check ($a.Code -eq 0) 'A1 the script succeeds with both programs and the setup data present (exit 0)'
$files = Rel $a.Layout
foreach ($want in 'cascade.exe', 'foxsdr-slint.exe', 'slint_cpp.dll', 'SoapySDR.dll', 'softgl/opengl32.dll', 'softgl/libgallium_wgl.dll', 'resources/setup/plugin-bands.json', 'resources/setup/antenna-reach.json', 'AppxManifest.xml', 'resources.pri') {
    Check ($files -contains $want) ('A2 the layout holds ' + $want)
}
Check (@($files | Where-Object { $_ -like 'resources/bandplans/*.json' }).Count -ge 1) 'A3 the layout holds the band plans'
$exes = @($files | Where-Object { $_ -like '*.exe' } | Sort-Object)
Check (($exes -join '|') -eq 'cascade.exe|foxsdr-slint.exe') ('A4 exactly two programs are in the layout: ' + ($exes -join ', '))
$msix = @(Get-ChildItem -LiteralPath $a.Output -Filter *.msix -ErrorAction SilentlyContinue)
Check ($msix.Count -eq 1) 'A5 one .msix was packed'
if ($msix.Count -eq 1) {
    $un = Join-Path $run 'unpacked-a'
    & $makeappx unpack /p $msix[0].FullName /d $un /o | Out-Null
    $packed = Rel $un
    foreach ($want in 'cascade.exe', 'foxsdr-slint.exe', 'slint_cpp.dll', 'SoapySDR.dll', 'resources/setup/plugin-bands.json', 'resources/setup/antenna-reach.json') {
        Check ($packed -contains $want) ('A6 the PACKED package holds ' + $want)
    }
}

# ---- B: the manifest ---------------------------------------------------------------------------------------------------------------------------------------------------------
$mf = Join-Path $a.Layout 'AppxManifest.xml'
if (Test-Path -LiteralPath $mf) {
    $xml = New-Object System.Xml.XmlDocument
    $xml.Load($mf)
    $ns = New-Object System.Xml.XmlNamespaceManager($xml.NameTable)
    $ns.AddNamespace('m', 'http://schemas.microsoft.com/appx/manifest/foundation/windows10')
    $ns.AddNamespace('uap', 'http://schemas.microsoft.com/appx/manifest/uap/windows10')
    $ns.AddNamespace('uap3', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/3')
    $ns.AddNamespace('uap5', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/5')
    $ns.AddNamespace('uap10', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/10')
    $ns.AddNamespace('rescap', 'http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities')
    $apps = @($xml.SelectNodes('//m:Applications/m:Application', $ns))
    Check ($apps.Count -eq 2) ('B1 the manifest declares two applications (found ' + $apps.Count + ')')
    $entry = $xml.SelectSingleNode("//m:Application[@Id='FoxSDR']", $ns)
    Check ($null -ne $entry -and $entry.GetAttribute('Executable') -eq 'cascade.exe') 'B2 the application "FoxSDR" (the Start tile, the pins) still starts cascade.exe: an existing Store profile opens as it did before'
    $new = @($apps | Where-Object { $_.GetAttribute('Executable') -eq 'foxsdr-slint.exe' })
    Check ($new.Count -eq 1) 'B3 exactly one application starts foxsdr-slint.exe'
    if ($new.Count -eq 1) {
        $ve = $new[0].SelectSingleNode('uap:VisualElements', $ns)
        Check ($null -ne $ve -and $ve.GetAttribute('AppListEntry') -eq 'none') 'B4 the new window application is hidden from the app list (AppListEntry none): a second FoxSDR tile would confuse the person'
        Check ($new[0].GetAttribute('Id') -ne 'FoxSDR' -and $new[0].GetAttribute('Id') -match '^[A-Za-z][A-Za-z0-9.]*$') 'B5 it has an Id of its own'
        Check ($null -eq $new[0].SelectSingleNode('.//uap5:AppExecutionAlias', $ns)) 'B6 it declares no execution alias'
        Check ($null -eq $new[0].SelectSingleNode('.//uap3:Protocol', $ns)) 'B7 it declares no protocol'
    }
    foreach ($app in $apps) {
        Check ($app.GetAttribute('RuntimeBehavior', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/10') -eq 'packagedClassicApp' -and $app.GetAttribute('TrustLevel', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/10') -eq 'mediumIL') ('B8 ' + $app.GetAttribute('Id') + ' is a full-trust packagedClassicApp at medium integrity')
    }
    $alias = @($xml.SelectNodes('//uap5:Extension[@Category="windows.appExecutionAlias"]', $ns))
    Check ($alias.Count -eq 1 -and $alias[0].GetAttribute('Executable') -eq 'cascade.exe') 'B9 the one execution alias (foxsdr.exe) still starts cascade.exe'
    Check ($null -ne $entry -and $null -ne $entry.SelectSingleNode('.//uap3:Protocol[@Name="foxsdr"]', $ns)) 'B10 the foxsdr: protocol stays on the entry application'
    $caps = @($xml.SelectNodes('//m:Capabilities/*', $ns) | ForEach-Object { $_.GetAttribute('Name') } | Sort-Object)
    Check (($caps -join '|') -eq 'internetClient|privateNetworkClientServer|runFullTrust') ('B11 the capabilities are exactly the three declared before; no elevation capability: ' + ($caps -join ', '))
    Check ($xml.SelectSingleNode('//m:Identity', $ns).GetAttribute('Version') -eq '1.99.121.0') 'B12 the package version is the product version with the first section plus one (1.99.121.0)'
} else {
    Check $false 'B0 there is a manifest to read'
}

# ---- C, D: a missing program or library: refused, named, and nothing packed -----------------------------------------------------------------------------------------------
$c = Invoke-Build (New-Tree 'no-slint-exe' -NoSlintExe)
Check ($c.Code -ne 0) 'C1 without foxsdr-slint.exe the script FAILS'
Check ($c.Text -match 'foxsdr-slint\.exe') 'C2 ... and its message names foxsdr-slint.exe'
Check (@(Get-ChildItem -LiteralPath $c.Output -Filter *.msix -ErrorAction SilentlyContinue).Count -eq 0) 'C3 ... and no package was written'
$d = Invoke-Build (New-Tree 'no-slint-dll' -NoSlintDll)
Check ($d.Code -ne 0) 'D1 without slint_cpp.dll the script FAILS'
Check ($d.Text -match 'slint_cpp\.dll') 'D2 ... and its message names slint_cpp.dll'
Check (@(Get-ChildItem -LiteralPath $d.Output -Filter *.msix -ErrorAction SilentlyContinue).Count -eq 0) 'D3 ... and no package was written'

# ---- E: two programs that disagree about the version -----------------------------------------------------------------------------------------------------------------------
$e = Invoke-Build (New-Tree 'version-mismatch' -SlintVersion '0.99.120')
Check ($e.Code -ne 0) 'E1 a foxsdr-slint.exe that reports another version FAILS the build'
Check ($e.Text -match '0\.99\.120' -and $e.Text -match '0\.99\.121') 'E2 ... and the message gives both versions'

# ---- F: no setup data in the tree --------------------------------------------------------------------------------------------------------------------------------------------
$f = Invoke-Build (New-Tree 'no-setup-data' -NoSetupData)
Check ($f.Code -eq 0) 'F1 a tree with no resources\setup still builds (the rule IN1 pinned)'
Check ($f.Text -match 'resources\\setup: NOT FOUND') 'F2 ... and the script says the package has no setup data'
Check (-not ((Rel $f.Layout) -contains 'resources/setup/plugin-bands.json')) 'F3 ... and the layout has none'

# ---- G: the owner's check script ---------------------------------------------------------------------------------------------------------------------------------------------
$ownerScript = Join-Path $MsixDir 'owner-local-check.ps1'
Check (Test-Path -LiteralPath $ownerScript) 'G1 the owner''s check script exists'
if (Test-Path -LiteralPath $ownerScript) {
    $perr = $null; $tok = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($ownerScript, [ref]$tok, [ref]$perr)
    Check (@($perr).Count -eq 0) 'G2 it parses without errors'
    # Commands it ACTUALLY RUNS (CommandAst), as opposed to text it prints for the owner to run.
    $names = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true) | ForEach-Object { $_.GetCommandName() } | Where-Object { $_ })
    $forbidden = @('Add-AppxPackage', 'Remove-AppxPackage', 'Import-Certificate', 'New-SelfSignedCertificate', 'Set-ItemProperty', 'New-ItemProperty', 'Remove-Item', 'Stop-Process', 'Start-Process', 'reg', 'reg.exe', 'bcdedit', 'netsh', 'sc.exe', 'Invoke-WebRequest', 'Invoke-RestMethod')
    $bad = @($names | Where-Object { $forbidden -contains $_ -and $_ -ne 'Start-Process' })
    Check ($bad.Count -eq 0) ('G3 it runs no install, trust, delete, registry or network command (found: ' + ($bad -join ', ') + ')')
    $starts = @($ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Start-Process' }, $true))
    Check ($starts.Count -eq 2 -and (@($starts | Where-Object { $_.Extent.Text -notmatch "FilePath 'foxsdr'" }).Count -eq 0)) 'G4 the only program it starts is FoxSDR through its alias, twice, each after a typed answer'
    $text = [IO.File]::ReadAllText($ownerScript)
    Check ($text -match 'Run as administrator' -and $text -match 'Import-Certificate -FilePath') 'G5 the one elevated step is printed for the owner to run, not run'
}

Write-Host ('{0} checks, {1} failed' -f $script:checks, $script:failed)
if ($script:failed -gt 0) { exit 1 }
exit 0
