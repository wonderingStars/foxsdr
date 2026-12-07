# DEEP-1, phase 2: the experiments P1 to P7 of REPORT-DEEP-1.md in one go, everything in ONE log (<OutRoot>\deep1.log).
#
# The radio is the owner's Ettus B200, RECEIVE ONLY (FM 95.5 MHz, antenna TX/RX, at most 8 MS/s). Nothing is recorded. Every program runs on a scratch
# profile inside the run's own folder; the window runs go through the same runner as the five runs of 7 Dec (int118-build's test_slint_drive_run, with
# FOXSDR_DRIVE_EXE naming the instrumented window of branch deep/b200-overflow). START THIS SCRIPT THROUGH run_on_hidden_desktop.ps1: that puts every
# window on the hidden desktop and sets FOXSDR_CI_NULL_AUDIO=1 (no sound device is opened).
#
#   -StandIn      no radio: the stand-in driver "deepfake" (a model of the B200's buffer), short runs. Proves the script, the trace and the analysis.
#   -Only a,b     only these experiments (ids: P1 P2 P3 P4a P4b P5 P7 P6ii P6i P6v P6iv P6h P6iii)
#   -Runs n       runs per experiment (3)
#   -P6Seconds n  length of each counting run of P6 (300)
#   -RealSound    adds P6iii (the PC's real sound device at volume 0, as the 0.99.117 run of 7 Dec had). OFF unless the overseer allows it.
param(
    [Parameter(Mandatory = $true)][string]$OutRoot,
    [switch]$StandIn,
    [string]$Only = '',
    [int]$Runs = 3,
    [int]$ShortSeconds = 45,
    [int]$P7Seconds = 120,
    [int]$P6Seconds = 300,
    [switch]$RealSound
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Drive = 'D:\foxsdr-wt\int118-build\b\src\slint\Release\test_slint_drive_run.exe'
$Slint = 'D:\foxsdr-wt\f118-a2-build\b\src\slint\Release\foxsdr-slint.exe'
$Engine = 'D:\foxsdr-wt\f118-a2-build\b\Release\foxsdr-engine.exe'
$Load = 'D:\foxsdr-wt\f118-a2-build\b\Release\deep_cpu_load.exe'
$PluginDir = Join-Path $here 'plugins'
$Analyse = Join-Path $here 'analyse.py'
$TemplateNoPlugins = 'D:\foxsdr-build\prep\session-2026-12-07\scratch-B200\fm8np.json'
$TemplatePlugins = 'D:\foxsdr-build\prep\session-2026-12-07\scratch-B200\fm8.json'
$PluginList = 'acars-decoder@1.2.0,adsb-decoder@1.14.1,ais-decoder@1.2.0,aprs-decoder@1.2.1,ert-decoder@1.0.0,eas-decoder@1.1.0,epirb-decoder@1.2.0,vdl2-decoder@0.3.1,wmbus-decoder@0.3.0,lora-monitor@0.4.0,uat-978@0.3.0,short-range-frames@0.5.0,signal-identifier@0.4.3'
$DeepVars = 'FOXSDR_DEEP_TRACE_FILE', 'FOXSDR_DEEP_STALL_AT_S', 'FOXSDR_DEEP_STALL_MS', 'FOXSDR_DEEP_RETRY', 'FOXSDR_DEEP_HIRES', 'FOXSDR_DEEP_UHD_ARGS', 'FOXSDR_DEEP_WIRE', 'FOXSDR_DEEP_FAKE', 'FOXSDR_DEEP_FAKE_DEPTH'

if (Test-Path -LiteralPath $OutRoot) { throw "the output folder $OutRoot exists already: name a new one (nothing is overwritten)" }
New-Item -ItemType Directory -Path $OutRoot | Out-Null
$OutRoot = (Resolve-Path -LiteralPath $OutRoot).Path
$Log = Join-Path $OutRoot 'deep1.log'
function Say([string]$text) {
    $line = '{0} {1}' -f (Get-Date -Format 'HH:mm:ss'), $text
    Add-Content -LiteralPath $Log -Value $line -Encoding utf8
    Write-Host $line
}
function SayBlock([string]$text) { Add-Content -LiteralPath $Log -Value $text -Encoding utf8; Write-Host $text }

if ($StandIn) {
    if (-not $PSBoundParameters.ContainsKey('Runs')) { $Runs = 1 }
    if (-not $PSBoundParameters.ContainsKey('ShortSeconds')) { $ShortSeconds = 30 }
    if (-not $PSBoundParameters.ContainsKey('P7Seconds')) { $P7Seconds = 40 }
    if (-not $PSBoundParameters.ContainsKey('P6Seconds')) { $P6Seconds = 40 }
}
$stallAt = if ($StandIn) { '10' } else { '20' }
$pause = @{ FOXSDR_DEEP_STALL_AT_S = $stallAt; FOXSDR_DEEP_STALL_MS = '30' }
function Merge([hashtable]$a, [hashtable]$b) { $r = @{}; foreach ($k in $a.Keys) { $r[$k] = $a[$k] }; foreach ($k in $b.Keys) { $r[$k] = $b[$k] }; return $r }

# THE EXPERIMENTS. Expect = the state at the end of the run that REPORT-DEEP-1 section 2.4 predicts (LOCKED = the overflow state to the end;
# RECOVERED = overflows happened and the stream carried on). A counting run (P6) has no prediction.
$biggerBuffer = if ($StandIn) { @{ FOXSDR_DEEP_FAKE_DEPTH = '169000' } } else { @{ FOXSDR_DEEP_UHD_ARGS = 'num_recv_frames=64' } }
$p6pause = if ($StandIn) { $pause } else { @{} }   # the stand-in has no overflow of its own: one is injected so the counting path is shown to work
$Experiments = @(
    @{ Id = 'P1'; Rate = 8000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = $pause; Expect = 'LOCKED'; What = 'today''s behaviour, a 30 ms pause of the reader' }
    @{ Id = 'P2'; Rate = 8000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = (Merge $pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = 'RECOVERED'; What = 'the same pause with the retry (fix 1)' }
    @{ Id = 'P3'; Rate = 8000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = (Merge $pause @{ FOXSDR_DEEP_HIRES = '1' }); Expect = 'RECOVERED'; What = 'the same pause, the back-off a real 1 ms, no retry' }
    @{ Id = 'P4a'; Rate = 4000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = $pause; Expect = 'RECOVERED'; What = 'the pause at 4 MS/s (the buffer is 17.8 ms)' }
    @{ Id = 'P4b'; Rate = 6000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = $pause; Expect = 'LOCKED'; What = 'the pause at 6 MS/s (the buffer is 11.8 ms)' }
    @{ Id = 'P5'; Rate = 8000000; Plugins = $false; Seconds = $ShortSeconds; Vehicle = 'window'; Vars = (Merge $pause $biggerBuffer); Expect = 'RECOVERED'; What = 'the pause with a host buffer of 64 frames (about 21 ms)' }
    @{ Id = 'P7'; Rate = 8000000; Plugins = $true; Seconds = $P7Seconds; Vehicle = 'window'; Vars = (Merge $pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = 'RECOVERED'; What = '13 plugins, the pause, with the retry: the sound must not starve after it' }
    @{ Id = 'P6ii'; Rate = 8000000; Plugins = $true; Seconds = $P6Seconds; Vehicle = 'window'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = ''; What = 'counting natural overflows: 13 plugins' }
    @{ Id = 'P6i'; Rate = 8000000; Plugins = $false; Seconds = $P6Seconds; Vehicle = 'window'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = ''; What = 'counting natural overflows: no plugins' }
    @{ Id = 'P6v'; Rate = 8000000; Plugins = $false; Seconds = $P6Seconds; Vehicle = 'window'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = ''; CpuLoad = $true; What = 'counting natural overflows: no plugins, 16 busy threads in another process' }
    @{ Id = 'P6iv'; Rate = 8000000; Plugins = $false; Seconds = $P6Seconds; Vehicle = 'window'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1'; FOXSDR_DEEP_WIRE = 'sc12' }); Expect = ''; What = 'counting natural overflows: no plugins, 12-bit samples on the wire (24 instead of 32 MB/s)' }
    @{ Id = 'P6h'; Rate = 8000000; Plugins = $false; Seconds = $P6Seconds; Vehicle = 'engine'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = ''; What = 'counting natural overflows: no plugins and NO WINDOW (foxsdr-engine)' }
)
if ($RealSound) {
    $Experiments += @{ Id = 'P6iii'; Rate = 8000000; Plugins = $false; Seconds = $P6Seconds; Vehicle = 'window'; Vars = (Merge $p6pause @{ FOXSDR_DEEP_RETRY = '1' }); Expect = ''; RealSound = $true; What = 'counting natural overflows: no plugins, the real sound device at volume 0' }
}
if ($Only -ne '') {
    $want = $Only.Split(',') | ForEach-Object { $_.Trim() }
    $Experiments = @($Experiments | Where-Object { $want -contains $_.Id })
}
# The order: the short experiments one after another, each $Runs times; then the counting runs round-robin, so a script stopped early leaves every
# condition with the same exposure.
$Plan = @()
foreach ($e in ($Experiments | Where-Object { $_.Expect -ne '' })) { for ($r = 1; $r -le $Runs; $r++) { $Plan += , @($e, $r) } }
for ($r = 1; $r -le $Runs; $r++) { foreach ($e in ($Experiments | Where-Object { $_.Expect -eq '' })) { $Plan += , @($e, $r) } }
$total = 0; foreach ($p in $Plan) { $total += $p[0].Seconds + 30 }

function BuildCount { @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match '^(cl|link|MSBuild|ctest|cmake|ninja|rustc|cargo)$' }).Count }
function CpuNow {
    try { [int]((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 1).CounterSamples[0].CookedValue) } catch { -1 }
}
function RadioRows {
    # the B200 by its USB identity (VID_2500 = Ettus; VID_04B4&PID_00F3 = its boot loader before the firmware is loaded; VID_0E0F = VMware has taken it)
    @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_2500|VID_0E0F&PID_0001|VID_04B4&PID_00F3' } |
        ForEach-Object { '{0} [{1}] {2}' -f ($_.InstanceId -replace '^(USB\\VID_[0-9A-F]+&PID_[0-9A-F]+).*$', '$1'), $_.Status, $_.FriendlyName })
}
function FreeGb([string]$drive) { [math]::Round((Get-PSDrive $drive).Free / 1GB, 1) }
function Leftovers { @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -and ($_.Path -like 'D:\foxsdr-wt\f118-a2-build\*' -or $_.ProcessName -eq 'test_slint_drive_run') }) }

Say ("DEEP-1 phase 2, {0}: {1} runs planned, about {2} minutes. Output {3}" -f $(if ($StandIn) { 'STAND-IN (no radio)' } else { 'REAL B200, receive only' }), $Plan.Count, [int]($total / 60), $OutRoot)
Say ("instrumented window {0} ({1}); engine {2}; runner {3}" -f $Slint, (Get-Item $Slint).LastWriteTime.ToString('s'), (Get-Item $Engine).LastWriteTime.ToString('s'), $Drive)
Say ("branch tip: " + (& git -C D:\foxsdr-wt\f118-a2 log --oneline -1) + "; uncommitted files: " + @(& git -C D:\foxsdr-wt\f118-a2 status --short).Count)
Say ("null sound switch FOXSDR_CI_NULL_AUDIO='{0}' (must be 1); disk free C: {1} GB, D: {2} GB" -f $env:FOXSDR_CI_NULL_AUDIO, (FreeGb 'C'), (FreeGb 'D'))
if ($env:FOXSDR_CI_NULL_AUDIO -ne '1') { Say 'STOPPED: not started through run_on_hidden_desktop.ps1 (the null sound switch is not set)'; exit 2 }
if ((FreeGb 'C') -lt 12 -or (FreeGb 'D') -lt 8) { Say 'STOPPED: a disk is under its floor (C: 12 GB, D: 8 GB)'; exit 2 }
$ownerCfg = Join-Path ([Environment]::GetFolderPath('ApplicationData')) 'FoxSDR\config.json'
$ownerBefore = if (Test-Path -LiteralPath $ownerCfg) { $i = Get-Item -LiteralPath $ownerCfg; '{0} bytes, {1}' -f $i.Length, $i.LastWriteTimeUtc.ToString('o') } else { 'absent' }
Say ("the owner's own settings file before: $ownerBefore")
Say ("build or test processes running now: {0}; processor {1} %" -f (BuildCount), (CpuNow))
if (-not $StandIn) {
    $rows = RadioRows
    foreach ($r in $rows) { Say "usb: $r" }
    if (@($rows | Where-Object { $_ -match 'VID_0E0F' }).Count -gt 0) { Say 'STOPPED: VMware holds a USB device that may be the B200 (VID_0E0F&PID_0001): the owner must release it'; exit 3 }
    if (@($rows | Where-Object { $_ -match 'VID_2500|VID_04B4' }).Count -eq 0) { Say 'STOPPED: no B200 on the bus (neither VID_2500 nor its boot loader)'; exit 3 }
    if (@(Get-Process -Name 'vmware-vmx' -ErrorAction SilentlyContinue).Count -gt 0) { Say 'WARNING: a VMware virtual machine is running; it can take the B200 when the radio re-enumerates' }
}

function RunOne($e, [int]$runNo) {
    $dir = Join-Path $OutRoot ('{0}-r{1}' -f $e.Id, $runNo)
    $tmp = Join-Path $dir 'tmp'
    New-Item -ItemType Directory -Path $tmp -Force | Out-Null
    # the settings: the files of the 7 Dec runs (they hold the radio's arguments), with this run's sample rate
    $cfg = Get-Content -LiteralPath $(if ($e.Plugins) { $TemplatePlugins } else { $TemplateNoPlugins }) -Raw | ConvertFrom-Json -AsHashtable
    $cfg['sampleRateHz'] = [double]$e.Rate
    if ($StandIn) { $cfg['soapyArgs'] = 'driver=deepfake'; $cfg['manualGainByRadio'] = @{} }
    $cfgPath = Join-Path $dir 'cfg.json'
    ($cfg | ConvertTo-Json -Depth 8) | Set-Content -LiteralPath $cfgPath -Encoding utf8NoBOM
    @{ id = $e.Id; run = $runNo; vehicle = $e.Vehicle; rateHz = $e.Rate; plugins = $(if ($e.Plugins) { 13 } else { 0 }); expect = $e.Expect; what = $e.What; seconds = $e.Seconds } |
        ConvertTo-Json | Set-Content -LiteralPath (Join-Path $dir 'run.json') -Encoding utf8NoBOM

    $saved = @{}
    $set = @{ TEMP = $tmp; TMP = $tmp; FOXSDR_DEEP_TRACE_FILE = (Join-Path $dir 'trace.txt'); FOXSDR_DRIVE_EXE = $Slint; FOXSDR_DRIVE_PLUGINS_DIR = $PluginDir; FOXSDR_DRIVE_VERBOSE = '1' }
    foreach ($v in $DeepVars) { if (-not $set.ContainsKey($v)) { $set[$v] = $null } }
    foreach ($k in $e.Vars.Keys) { $set[$k] = $e.Vars[$k] }
    if ($StandIn) { $set['FOXSDR_DEEP_FAKE'] = '1' }
    if ($e.RealSound) { $set['FOXSDR_CI_NULL_AUDIO'] = $null }
    $runnerLog = Join-Path $dir 'runner.log'
    $loadProc = $null
    $cpu = CpuNow
    $builds = BuildCount
    $started = Get-Date
    try {
        if ($e.Vehicle -eq 'engine') {
            foreach ($d in 'appdata', 'local', 'home', 'diag', 'noplugins') { New-Item -ItemType Directory -Path (Join-Path $tmp $d) -Force | Out-Null }
            $hcfg = Join-Path $tmp 'engine-config.json'
            Copy-Item -LiteralPath $cfgPath -Destination $hcfg
            $root = Join-Path $env:USERPROFILE 'radioconda\Library'
            if (-not $env:SOAPY_SDR_ROOT -and (Test-Path -LiteralPath (Join-Path $root 'lib\SoapySDR'))) { $set['SOAPY_SDR_ROOT'] = $root }
            $set['APPDATA'] = Join-Path $tmp 'appdata'; $set['LOCALAPPDATA'] = Join-Path $tmp 'local'; $set['USERPROFILE'] = Join-Path $tmp 'home'; $set['HOME'] = Join-Path $tmp 'home'
            $set['FOXSDR_DIAG_DIR'] = Join-Path $tmp 'diag'; $set['CASCADE_PLUGIN_DIR_TEST'] = Join-Path $tmp 'noplugins'; $set['FOXSDR_NO_OUTSIDE_REPORTS'] = '1'
            foreach ($u in 'FOXSDR_TELEMETRY_URL', 'FOXSDR_CRASH_URL', 'FOXSDR_UPDATE_URL', 'FOXSDR_REPORTS_URL', 'FOXSDR_FEATURE_URL', 'FOXSDR_PROBLEM_URL') { $set[$u] = 'http://127.0.0.1:9/' }
        }
        foreach ($k in $set.Keys) { $saved[$k] = [Environment]::GetEnvironmentVariable($k); [Environment]::SetEnvironmentVariable($k, $set[$k]) }
        if ($e.CpuLoad) { $loadProc = Start-Process -FilePath $Load -ArgumentList '16', ($e.Seconds + 40) -WindowStyle Hidden -PassThru }
        if ($e.Vehicle -eq 'engine') {
            & cmd.exe /c "`"$Engine`" --config `"$hcfg`" --seconds $($e.Seconds + 6) > `"$runnerLog`" 2>&1"
            Add-Content -LiteralPath $runnerLog -Value "engine exit $LASTEXITCODE"
        } else {
            # the runner's ticks are 33 ms; 8 s are allowed for the open
            $frames = [int](($e.Seconds + 8) * 30)
            $head = "#! frames=$frames radios=user" + $(if ($e.Plugins) { " plugins=$PluginList" } else { '' }) + " config=" + ($cfgPath -replace '\\', '/')
            $steps = @($head, "# DEEP-1 $($e.Id) run $runNo", '150 state deviceOpen == 1', "state sampleRateHz == $($e.Rate)", "+$($frames - 200) state running == 1")
            $script = Join-Path $dir 'drive.txt'
            ($steps -join "`n") + "`n" | Set-Content -LiteralPath $script -Encoding utf8NoBOM -NoNewline
            & cmd.exe /c "`"$Drive`" `"$script`" > `"$runnerLog`" 2>&1"
            Add-Content -LiteralPath $runnerLog -Value "test exit $LASTEXITCODE"
        }
    } finally {
        foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) }
        if ($loadProc -and -not $loadProc.HasExited) { Stop-Process -Id $loadProc.Id -Force -ErrorAction SilentlyContinue }
    }
    $took = [int]((Get-Date) - $started).TotalSeconds
    # the program's own log, out of the scratch profile; then the profile goes (it is this run's own folder, named in full)
    $logs = @(Get-ChildItem -LiteralPath $tmp -Recurse -File -Filter '*.log' -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\diag\\' } | Sort-Object Length -Descending)
    if ($logs.Count -gt 0) { Copy-Item -LiteralPath $logs[0].FullName -Destination (Join-Path $dir 'foxsdr.log') }
    $marks = 0
    if (Test-Path -LiteralPath $runnerLog) { foreach ($m in [regex]::Matches((Get-Content -LiteralPath $runnerLog -Raw), '(?<![A-Za-z0-9_])O+(?![A-Za-z0-9_])')) { $marks += $m.Length } }
    if ($tmp.StartsWith($OutRoot) -and $tmp.EndsWith('\tmp')) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
    Say ("{0} run {1} took {2} s; processor before {3} %, build or test processes before {4}; UHD's O marks in the runner's output: {6}; runner said: {5}" -f $e.Id, $runNo, $took, $cpu, $builds,
        ((Get-Content -LiteralPath $runnerLog -Tail 40 | Where-Object { $_ -cmatch 'test exit|engine exit|input script: .* steps,|NOT RUN|stopped after' }) -join ' | '), $marks)
    SayBlock ((& py -3.14 $Analyse $dir) -join "`n")
    $res = Get-Content -LiteralPath (Join-Path $dir 'result.json') -Raw | ConvertFrom-Json
    return $res.state
}

$noSamples = 0
foreach ($p in $Plan) {
    $state = RunOne $p[0] $p[1]
    if ($state -eq 'NO-TRACE' -or $state -eq 'NO-SAMPLES') { $noSamples++ } else { $noSamples = 0 }
    if ($noSamples -ge 2) { Say 'STOPPED: two runs in a row read no samples: the radio is not opening. See the two runner.log files.'; break }
    if ((FreeGb 'C') -lt 12 -or (FreeGb 'D') -lt 8) { Say 'STOPPED: a disk is under its floor'; break }
    Start-Sleep -Seconds 6   # the radio is closed and settles before the next open
}
SayBlock ((& py -3.14 $Analyse --table $OutRoot) -join "`n")
$left = Leftovers
foreach ($l in $left) { Say ("left running, ended now: {0} (pid {1})" -f $l.ProcessName, $l.Id); Stop-Process -Id $l.Id -Force -ErrorAction SilentlyContinue }
if (-not $StandIn) { foreach ($r in (RadioRows)) { Say "usb after: $r" } }
$ownerAfter = if (Test-Path -LiteralPath $ownerCfg) { $i = Get-Item -LiteralPath $ownerCfg; '{0} bytes, {1}' -f $i.Length, $i.LastWriteTimeUtc.ToString('o') } else { 'absent' }
Say ("the owner's own settings file after: $ownerAfter" + $(if ($ownerAfter -eq $ownerBefore) { ' (unchanged)' } else { ' (CHANGED: the owner''s own FoxSDR may be running; not by this script)' }))
Say 'DONE'
