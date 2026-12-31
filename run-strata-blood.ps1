<#
.SYNOPSIS
    Launches strata-blood.exe with the local RTX 4080 Qwen4-35B-A3B Q4_K_S + DFlash2 Stage 1 config.
.EXAMPLE
    .\run-strata-blood.ps1
    .\run-strata-blood.ps1 -Port 8086
    .\run-strata-blood.ps1 -LazyLoad
#>
[CmdletBinding()]
param(
    [string]$Config = "",
    [int]$Port = 0,
    [string]$HostAddr = "",
    [switch]$LazyLoad,
    [switch]$Sim
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$exe = Join-Path $root "strata-blood.exe"
if (-not (Test-Path $exe)) {
    throw "strata-blood.exe not found at $exe. Run .\tools\build-gate.ps1 first."
}
if (-not $Config) {
    $Config = Join-Path $root "configs\rtx4080-16gb-q4ks.local.json"
}

$logDir = Join-Path $root "logs"
if (-not (Test-Path $logDir)) { New-Item -ItemType Directory -Path $logDir | Out-Null }

# Ensure CUDA runtime DLLs are visible for strata_capi.dll
$cudaCandidates = @(
    $(if ($env:CUDA_PATH) { Join-Path $env:CUDA_PATH "bin\x64" }),
    $(if ($env:CUDA_PATH) { Join-Path $env:CUDA_PATH "bin" }),
    $(if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA "cuda-13.0.2\bin\x64" })
) | Where-Object { $_ -and (Test-Path $_) }
foreach ($cudaBin in $cudaCandidates) {
    $env:PATH = "$cudaBin;$env:PATH"
}

$argsList = @("--config", $Config)
if ($Port -gt 0) { $argsList += @("--port", "$Port") }
if ($HostAddr) { $argsList += @("--host", $HostAddr) }
if ($LazyLoad) { $argsList += "--lazy-load" }
if ($Sim) { $argsList += "--sim" }

Write-Host "[strata-blood] Launching $exe $($argsList -join ' ')"
& $exe @argsList
exit $LASTEXITCODE
