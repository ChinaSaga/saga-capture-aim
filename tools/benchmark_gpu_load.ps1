# Offline saturation test. Each worker caches the same sorted selection of local
# images, warms up for 150 inferences, then runs without a frame rate limit.
param(
    [Parameter(Mandatory)][string]$Model,
    [Parameter(Mandatory)][Alias('ImageDir')][string]$ImageDirectory,
    [Alias('BinDir','BuildDirectory')][string]$BinaryDirectory,
    [ValidateRange(1,640)][int]$Size = 640,
    [ValidateRange(1,2147483647)][int]$Count = 128,
    [ValidateRange(1,8)][int]$Workers = 4,
    [ValidateRange(1,3600)][int]$Seconds = 30,
    [ValidateRange(1,600)][int]$StartupTimeoutSeconds = 90
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$smi = (Get-Command nvidia-smi.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
$modelFile = Get-Item -LiteralPath $Model
$images = Get-Item -LiteralPath $ImageDirectory
if ($modelFile.PSIsContainer -or $modelFile.Extension -cnotin '.trt','.onnx','.param') {
    throw 'Specify an existing .trt, .onnx or .param model.'
}
if ($modelFile.Extension -ceq '.param' -and !(Test-Path -LiteralPath ([IO.Path]::ChangeExtension($modelFile.FullName,'.bin')) -PathType Leaf)) {
    throw 'The NCNN model needs its matching .bin file.'
}
if (!$images.PSIsContainer) { throw 'ImageDirectory must be a directory.' }
$available = @(Get-ChildItem -LiteralPath $images.FullName -Force -File | Where-Object { $_.Extension -cin '.jpg','.png' }).Count
if (!$available) { throw 'ImageDirectory contains no lowercase .jpg or .png files.' }
$Count = [Math]::Min($Count,$available)
$run = '.workbuddy/gpu-load/{0}-{1}' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'),$PID
$logs = (New-Item -ItemType Directory -Path (Join-Path $root $run)).FullName
Write-Host "Offline stress test. Logs: $logs"
if (!$BinaryDirectory) {
    $BinaryDirectory = Join-Path $root "$run/bin"
    $oldInclude,$oldLib = $env:INCLUDE,$env:LIB
    try { & (Join-Path $PSScriptRoot 'benchmark_pipeline.ps1') -OutputDirectory "$run/bin" }
    finally { $env:INCLUDE = $oldInclude; $env:LIB = $oldLib }
}
$exe = (Get-Item -LiteralPath (Join-Path $BinaryDirectory 'benchmark_pipeline.exe')).FullName

# Start-Process joins arguments into one Windows command line. Explicit quotes
# protect spaces and the final dot avoids a backslash before a closing quote.
$arguments = '"{0}" {1} {2} cached "{3}" {4}' -f $modelFile.FullName,$Size,$Seconds,(Join-Path $images.FullName '.'),$Count
$query = '--id=0 --query-gpu=timestamp,utilization.gpu,power.draw,clocks.current.memory --format=csv,noheader,nounits --loop-ms=250'
$raw = Join-Path $logs 'gpu0.csv'
$jobs = @()
$monitor = $null
try {
    $monitor = Start-Process -FilePath $smi -ArgumentList $query -WindowStyle Hidden -PassThru -RedirectStandardOutput $raw -RedirectStandardError "$logs\gpu0.err"
    $timer = [Diagnostics.Stopwatch]::StartNew()
    for ($i = 1; $i -le $Workers; $i++) {
        $jobs += Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe -Parent) -ArgumentList $arguments -WindowStyle Hidden -PassThru -RedirectStandardOutput "$logs\worker-$i.log" -RedirectStandardError "$logs\worker-$i.err"
        $null = $jobs[-1].Handle
    }
    do {
        if ($monitor.HasExited) { throw "GPU sampler stopped. See $logs\gpu0.err" }
        if ($timer.Elapsed.TotalSeconds -gt ($Seconds + $StartupTimeoutSeconds)) { throw "Offline test timed out. See $logs" }
        $running = 0
        for ($i = 0; $i -lt $jobs.Count; $i++) {
            if (!$jobs[$i].HasExited) { $running++ }
            elseif ($jobs[$i].ExitCode -ne 0) { throw "Worker $($i+1) failed. See $logs\worker-$($i+1).err" }
        }
        if ($running) { Start-Sleep -Milliseconds 150 }
    } while ($running)
    $ends = @($jobs | ForEach-Object { $_.WaitForExit(); $_.ExitTime } | Sort-Object)
} finally {
    foreach ($process in ($jobs + @($monitor))) {
        if (!$process) { continue }
        try {
            if (!$process.HasExited) { $process.Kill() }
            if (!$process.WaitForExit(5000)) { Write-Warning "Process $($process.Id) did not exit." }
        } catch { Write-Warning $_.Exception.Message }
        finally { $process.Dispose() }
    }
}

# The benchmark reports at exit. Estimate the common measured interval backwards
# from worker exit times and trim both ends to exclude startup and teardown.
$trim = [Math]::Min(2.0,$Seconds * 0.1)
$start = $ends[-1].AddSeconds(-$Seconds + $trim)
$stop = $ends[0].AddSeconds(-$trim)
$culture = [Globalization.CultureInfo]::InvariantCulture
$stable = @(foreach ($line in Get-Content -LiteralPath $raw) {
    $fields = $line -split '\s*,\s*'
    if ($fields.Count -ne 4 -or $fields[1] -notmatch '^\d+$') { continue }
    $time = [datetime]::Parse($fields[0],$culture)
    if ($time -ge $start -and $time -le $stop) {
        [pscustomobject]@{ Timestamp=$fields[0]; UtilizationPct=[int]$fields[1]; PowerW=$fields[2]; MemoryClockMHz=$fields[3] }
    }
})
if (!$stable.Count) { throw "No common steady samples. Increase -Seconds or reduce -Workers. See $logs" }
$stable | Export-Csv -LiteralPath "$logs\stable.csv" -NoTypeInformation -Encoding UTF8
$util = @($stable.UtilizationPct | Sort-Object)
$p50 = $util[[Math]::Ceiling($util.Count * 0.50) - 1]
$p95 = $util[[Math]::Ceiling($util.Count * 0.95) - 1]
$summary = @(
    'Offline concurrent stress test. Per-worker FPS is not real-time capture FPS.'
    "Model=$($modelFile.FullName) Images=$($images.FullName) Count=$Count Size=$Size Workers=$Workers Seconds=$Seconds"
    "GPU 0 estimated steady interval $($start.ToString('HH:mm:ss.fff')) to $($stop.ToString('HH:mm:ss.fff')) Samples=$($util.Count)"
    "Utilization P50=$p50% P95=$p95% Peak=$($util[-1])%"
    "Power (W) and memory clock (MHz) samples: $logs\stable.csv"
    for ($i = 1; $i -le $Workers; $i++) {
        $result = Get-Content -LiteralPath "$logs\worker-$i.log" | Where-Object { $_ -match '^size=.* fps=' }
        if (!$result) { throw "Missing benchmark results for worker $i. See $logs" }
        "Worker $i $result"
    }
)
$summary | Set-Content -LiteralPath "$logs\summary.txt" -Encoding UTF8
$summary
