$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$profileTool = Join-Path $projectRoot 'x64/Release/NvPowerProfile.exe'
foreach ($executable in @('圣人双机服务端.exe','InferenceBench.exe')) {
    & $profileTool remove $executable
    if ($LASTEXITCODE -ne 0) { throw "Profile restore failed: $executable" }
}
Write-Host 'Removed project-managed NVIDIA profiles. Set SAGA_GPU_MAX_PERFORMANCE=0 in the launching shell before restarting to keep the server from reapplying its profile.'
