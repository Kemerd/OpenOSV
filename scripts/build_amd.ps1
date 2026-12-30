<#
.SYNOPSIS
  Build OpenOSV's Release osvtool.exe on Windows (MSVC x64) for AMD Radeon GPUs
  using Option B (Native AMD HIP / ROCm 6.4.2, gfx1032) and/or Option A (ZLUDA 3.9.x PTX).

.EXAMPLE
  .\scripts\build_amd.ps1 -Target both
  .\scripts\build_amd.ps1 -Target hip -HipArch gfx1032 -HipRoot "C:\Program Files\AMD\ROCm\6.4"
  .\scripts\build_amd.ps1 -Target zluda -ZludaDir "C:\zluda"
#>
[CmdletBinding()]
param(
    [ValidateSet("both", "hip", "zluda")]
    [string]$Target = "both",

    [string]$HipRoot = "C:\Program Files\AMD\ROCm\6.4",
    [string]$HipArch = "gfx1032",
    [string]$ZludaDir = "",
    [switch]$RunSelfcheck = $true
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $RepoRoot

function Write-Section([string]$Title) {
    Write-Host ""
    Write-Host "==================================================================" -ForegroundColor Cyan
    Write-Host "  $Title" -ForegroundColor Cyan
    Write-Host "==================================================================" -ForegroundColor Cyan
}

function Import-VsDevEnv {
    if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
        return $true
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        return $false
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        return $false
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        return $false
    }
    Write-Host "Loading Visual Studio x64 environment from $vcvars ..." -ForegroundColor Gray
    $envDump = cmd /c "`"$vcvars`" >nul && set"
    foreach ($line in $envDump) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            [System.Environment]::SetEnvironmentVariable($name, $val, "Process")
        }
    }
    return [bool](Get-Command cl.exe -ErrorAction SilentlyContinue)
}

Write-Section "Checking Windows Build Prerequisites"

$missing = @()

$hasMsvc = Import-VsDevEnv
Write-Host ("  MSVC x64 (cl.exe) : " + ($(if ($hasMsvc) { (Get-Command cl.exe).Source } else { "MISSING" })))
if (-not $hasMsvc) { $missing += "Visual Studio 2022 with Desktop development with C++ (x64)" }

$hasCmake = [bool](Get-Command cmake.exe -ErrorAction SilentlyContinue)
Write-Host ("  CMake             : " + ($(if ($hasCmake) { (Get-Command cmake.exe).Source } else { "MISSING" })))
if (-not $hasCmake) { $missing += "CMake >= 3.28" }

$hasNinja = [bool](Get-Command ninja.exe -ErrorAction SilentlyContinue)
Write-Host ("  Ninja             : " + ($(if ($hasNinja) { (Get-Command ninja.exe).Source } else { "MISSING" })))
if (-not $hasNinja) { $missing += "Ninja" }

$vcpkgRoot = $env:VCPKG_ROOT
$hasVcpkg = ($vcpkgRoot -and (Test-Path (Join-Path $vcpkgRoot "scripts\buildsystems\vcpkg.cmake")))
Write-Host ("  VCPKG_ROOT        : " + ($(if ($hasVcpkg) { $vcpkgRoot } else { "MISSING (set VCPKG_ROOT)" })))
if (-not $hasVcpkg) { $missing += "vcpkg (set VCPKG_ROOT to your vcpkg checkout)" }

$wantHip = ($Target -eq "both" -or $Target -eq "hip")
$wantZluda = ($Target -eq "both" -or $Target -eq "zluda")

if ($wantHip) {
    $hipHeader = Join-Path $HipRoot "include\hip\hip_runtime_api.h"
    $hipClang  = Join-Path $HipRoot "bin\clang++.exe"
    $hasHip = (Test-Path $hipHeader) -and (Test-Path $hipClang)
    Write-Host ("  AMD HIP SDK       : " + ($(if ($hasHip) { "$HipRoot (arch: $HipArch)" } else { "MISSING at $HipRoot" })))
    if (-not $hasHip) { $missing += "AMD HIP SDK 6.4.x at $HipRoot" }
}

if ($wantZluda) {
    $cudaPath = $env:CUDA_PATH
    $nvcc = if ($cudaPath) { Join-Path $cudaPath "bin\nvcc.exe" } else { "" }
    $hasCuda = ($nvcc -and (Test-Path $nvcc))
    Write-Host ("  CUDA Toolkit      : " + ($(if ($hasCuda) { $nvcc } else { "MISSING (set CUDA_PATH)" })))
    if (-not $hasCuda) { $missing += "CUDA Toolkit (>= 11.8) with CUDA_PATH set (required for ZLUDA target)" }
}

if ($missing.Count -gt 0) {
    Write-Host ""
    Write-Host "Missing dependencies:" -ForegroundColor Red
    foreach ($m in $missing) { Write-Host "  - $m" -ForegroundColor Red }
    exit 1
}

function Build-Hip {
    Write-Section "Option B: Building Native AMD HIP osvtool.exe ($HipArch)"
    $hipRootCmake = $HipRoot -replace '\\', '/'
    cmake --preset windows-msvc-hip-release `
        "-DOSV_HIP_ROOT=$hipRootCmake" `
        "-DOSV_HIP_ARCHITECTURES=$HipArch"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for windows-msvc-hip-release" }

    cmake --build --preset windows-msvc-hip-release --target osvtool
    if ($LASTEXITCODE -ne 0) { throw "Build failed for windows-msvc-hip-release" }

    $exe = Join-Path $RepoRoot "build\windows-msvc-hip-release\bin\osvtool.exe"
    Write-Host "Built Native HIP osvtool: $exe" -ForegroundColor Green

    if ($RunSelfcheck) {
        Write-Host "Running Native HIP osvtool --version & selfcheck..." -ForegroundColor Yellow
        & $exe --version
        & $exe selfcheck
    }
}

function Build-Zluda {
    Write-Section "Option A: Building ZLUDA PTX osvtool.exe (compute_75 / compute_86)"
    cmake --preset windows-msvc-zluda-release
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for windows-msvc-zluda-release" }

    cmake --build --preset windows-msvc-zluda-release --target osvtool
    if ($LASTEXITCODE -ne 0) { throw "Build failed for windows-msvc-zluda-release" }

    $binDir = Join-Path $RepoRoot "build\windows-msvc-zluda-release\bin"
    $exe = Join-Path $binDir "osvtool.exe"
    Write-Host "Built ZLUDA-ready osvtool: $exe" -ForegroundColor Green

    if ($ZludaDir -and (Test-Path (Join-Path $ZludaDir "nvcuda.dll"))) {
        Copy-Item -Force (Join-Path $ZludaDir "nvcuda.dll") (Join-Path $binDir "nvcuda.dll")
        Write-Host "Copied ZLUDA nvcuda.dll into $binDir" -ForegroundColor Green
        foreach ($extra in @("zluda_ld.dll", "zluda_with.exe")) {
            $p = Join-Path $ZludaDir $extra
            if (Test-Path $p) { Copy-Item -Force $p (Join-Path $binDir $extra) }
        }
    } else {
        Write-Host "Note: Drop ZLUDA 3.9.6's nvcuda.dll next to $exe (or launch via zluda.exe)." -ForegroundColor Yellow
    }

    if ($RunSelfcheck) {
        Write-Host "Running ZLUDA osvtool --version & selfcheck..." -ForegroundColor Yellow
        & $exe --version
        & $exe selfcheck
    }
}

if ($wantHip)   { Build-Hip }
if ($wantZluda) { Build-Zluda }

Write-Section "Done"
