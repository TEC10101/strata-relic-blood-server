<#
.SYNOPSIS
    Launches strata-blood.exe with the local RTX 4080 Qwen4-35B-A3B Q4_K_S + DFlash2 Stage 1 config.
.EXAMPLE
    .\run-strata-blood.ps1
    .\run-strata-blood.ps1 -Port 8086
    .\run-strata-blood.ps1 -OpenBrowser
    .\run-strata-blood.ps1 -LazyLoad
#>
[CmdletBinding()]
param(
    [string]$Config = "",
    [int]$Port = 0,
    [string]$HostAddr = "",
    [switch]$OpenBrowser,
    [switch]$LazyLoad,
    [switch]$Sim
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$exe = Join-Path $root "strata-blood.exe"
$prevExe = Join-Path $root "strata-blood.prev.exe"
if (Test-Path $prevExe) { Remove-Item -LiteralPath $prevExe -Force -ErrorAction SilentlyContinue }
if (-not (Test-Path $exe)) {
    throw "strata-blood.exe not found at $exe. Run .\tools\build-gate.ps1 first."
}
if (-not $Config) {
    $Config = Join-Path $root "configs\rtx4080-16gb-q4ks.local.json"
}

$logDir = Join-Path $root "logs"
if (-not (Test-Path $logDir)) { New-Item -ItemType Directory -Path $logDir | Out-Null }

# Read configured host/port/log for the startup banner
$effHost = if ($HostAddr) { $HostAddr } else { "127.0.0.1" }
$effPort = if ($Port -gt 0) { $Port } else { 8084 }
$effModel = ""
if (Test-Path $Config) {
    try {
        $cfgJson = Get-Content -LiteralPath $Config -Raw | ConvertFrom-Json
        if (-not $HostAddr -and $cfgJson.host) { $effHost = [string]$cfgJson.host }
        if ($Port -le 0 -and $cfgJson.port) { $effPort = [int]$cfgJson.port }
        if ($cfgJson.model_name) { $effModel = [string]$cfgJson.model_name }
    } catch {}
}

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

Write-Host "Starting Strata-Blood (native Blood server + strata_capi.dll)"
if ($effModel) { Write-Host "  Model:         $effModel" }
Write-Host "  Config:        $Config"
Write-Host "  WebUI:         http://${effHost}:${effPort}/"
Write-Host "  API Monitor:   http://${effHost}:${effPort}/api-monitor"
Write-Host "  OpenAI API:    http://${effHost}:${effPort}/v1"
Write-Host "  Anthropic API: http://${effHost}:${effPort}/v1/messages"
Write-Host ""

if ($OpenBrowser) {
    $url = "http://${effHost}:${effPort}/"
    Start-Job -ScriptBlock {
        param($u)
        for ($i = 0; $i -lt 240; $i++) {
            try {
                $r = Invoke-RestMethod "${u}health" -TimeoutSec 2
                if ($r.status -eq "ok") { Start-Process $u; break }
            } catch {}
            Start-Sleep -Milliseconds 500
        }
    } -ArgumentList $url | Out-Null
}

# Run directly attached to the console so all engine loading + READY lines stream live
& $exe @argsList
exit $LASTEXITCODE
