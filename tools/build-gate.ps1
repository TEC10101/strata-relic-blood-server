<#
.SYNOPSIS
    CPU-only full verification gate and release build for strata-relic-blood.
.DESCRIPTION
    Never touches sibling strata-relic, port 8084, or GPU model weights.
    Runs:
      1. blood check --all-errors
      2. blood test (incl. @repr(C) sizeof ABI checks & @budget(max_heap_allocs: 0))
      3. blood lint (0 findings required)
      4. blood build strata_blood.main --opt 3 --lto full -o strata-blood.exe
      5. Compile tools/mock/mock_strata_capi.c -> mock_strata_capi.dll
      6. Live integration suite (tools/mock/check_live.py on port 8089)
      7. Qwen4 chat_template.jinja Python parity check (tools/check_parity.py on port 8091)
      8. --doctor-capi against real strata_capi.dll + real Qwen4 tokenizer (CPU-only)
      9. blood bench + strata-blood.exe --bench-loopback
#>
[CmdletBinding()]
param(
    [string]$CapiRoot = "",
    [string]$WebDir = "",
    [string]$PythonExe = ""
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
$parentDir = Split-Path -Parent $repo
if (-not $CapiRoot) { $CapiRoot = Join-Path $parentDir "strata-relic-capi" }
if (-not $WebDir) { $WebDir = Join-Path $CapiRoot "terminal\serve\web" }
$strataRelicRoot = Join-Path $parentDir "strata-relic"
if (-not $PythonExe) {
    $venvPy = Join-Path $strataRelicRoot ".venv\Scripts\python.exe"
    $PythonExe = if (Test-Path $venvPy) { $venvPy } else { "python" }
}
$exe = Join-Path $repo "strata-blood.exe"
$capiInclude = Join-Path $CapiRoot "engine\include"
$realDll = Join-Path $CapiRoot "build\bin\strata_capi.dll"
$realTok = Join-Path $strataRelicRoot "models\qwen4-q4ks\pack\tokenizer"
$cudaBin = @(
    $(if ($env:CUDA_PATH) { Join-Path $env:CUDA_PATH "bin\x64" }),
    $(if ($env:CUDA_PATH) { Join-Path $env:CUDA_PATH "bin" }),
    $(if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA "cuda-13.0.2\bin\x64" })
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
$mockDll = Join-Path ([IO.Path]::GetTempPath()) "mock_strata_capi.dll"

function Find-Clang {
    if ($env:BLOOD_CC) { return $env:BLOOD_CC }
    $cmd = Get-Command clang -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($root in @($env:ProgramFiles, ${env:ProgramFiles(x86)}) | Where-Object { $_ }) {
        foreach ($rel in "LLVM\bin\clang.exe", "Microsoft Visual Studio\*\*\VC\Tools\Llvm\x64\bin\clang.exe") {
            $hit = Get-Item (Join-Path $root $rel) -ErrorAction SilentlyContinue | Select-Object -Last 1
            if ($hit) { return $hit.FullName }
        }
    }
    throw "clang not found; set BLOOD_CC"
}

function Invoke-Step([string]$Name, [scriptblock]$Body) {
    Write-Host "== $Name =="
    & $Body
    if ($LASTEXITCODE -ne 0) { throw "$Name failed (exit $LASTEXITCODE)" }
}

Push-Location $repo
try {
    Invoke-Step "1. blood check --all-errors" { blood check --all-errors }
    Invoke-Step "2. blood test" { blood test }
    Invoke-Step "3. blood lint" { blood lint }
    Invoke-Step "4. blood build --opt 3 --lto full" { blood build strata_blood.main --opt 3 --lto full -o $exe }
    Invoke-Step "5. compile mock_strata_capi.dll" {
        $cc = Find-Clang
        & $cc -O2 -shared -DSTRATA_CAPI_BUILDING -I $capiInclude (Join-Path $repo "tools\mock\mock_strata_capi.c") -o $mockDll
    }
    Invoke-Step "6. live integration suite on mock C-API (port 8089)" {
        & $PythonExe (Join-Path $repo "tools\mock\check_live.py") --exe $exe --capi $mockDll --web-dir $WebDir --port 8089
    }
    Invoke-Step "7. Qwen4 chat_template.jinja parity check (port 8091)" {
        & $PythonExe (Join-Path $repo "tools\check_parity.py") --exe $exe --port 8091
    }
    if ((Test-Path $realDll) -and (Test-Path $realTok)) {
        Invoke-Step "8. --doctor-capi against real strata_capi.dll + real Qwen4 tokenizer (CPU-only)" {
            $docArgs = @("--doctor-capi", "--capi-dll", $realDll, "--tokenizer", $realTok)
            if ($cudaBin) { $docArgs += @("--lib-dir", $cudaBin) }
            & $exe @docArgs
        }
    }
    Invoke-Step "9. blood bench" { blood bench }
    Invoke-Step "10. ABBA loopback SSE host-overhead benchmark" { & $exe --bench-loopback }
    Write-Host "ALL VERIFICATION GATES PASSED: $exe ($((Get-Item $exe).Length) bytes)"
}
finally {
    Remove-Item $mockDll -ErrorAction SilentlyContinue
    Pop-Location
}
