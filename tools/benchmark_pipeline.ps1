param(
    [string]$Headers = 'src',
    [string]$OutputDirectory = '.workbuddy/performance/pipeline'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$old = $env:CL
try {
    $env:CL = "$old /DSAGA_BENCH_CAPTURE"
    $sources = @('OpnecvCapture.cpp','NCNN.cpp','ONNX.cpp','TensorRT.cpp','TrtRuntime.cpp') |
        ForEach-Object { Join-Path $Headers $_ }
    $sources += 'src/GpuPerformance.cpp'
    & "$PSScriptRoot/build_performance.ps1" -Source 'tools/benchmark_pipeline.cpp' -Headers $Headers -Name 'benchmark_pipeline' -OutputDirectory $OutputDirectory -AdditionalSources $sources
} finally {
    $env:CL = $old
}
. "$PSScriptRoot/Get-ProjectDependencies.ps1"
$deps = Get-ProjectDependencies -ProjectRoot $root
foreach ($dll in Get-ChildItem -LiteralPath $deps.SagaCudaRuntimeDir -Filter '*.dll') {
    $path = Join-Path (Join-Path $root $OutputDirectory) $dll.Name
    if (!(Test-Path -LiteralPath $path)) { Copy-Item -LiteralPath $dll.FullName -Destination $path }
}
