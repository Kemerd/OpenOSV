<#
.SYNOPSIS
  Build OpenOSV's Release osvtool.exe on Windows (MSVC x64) for AMD Radeon GPUs
  using Native AMD HIP (ROCm 6.4.x, e.g. gfx1032).

.EXAMPLE
  .\scripts\build_amd.ps1
  .\scripts\build_amd.ps1 -HipArch gfx1032 -HipRoot "C:\Program Files\AMD\ROCm\6.4"
#>
[CmdletBinding()]
param(
    [string]$HipRoot = "C:\Program Files\AMD\ROCm\6.4",
    [string]$HipArch = "gfx1032",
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

$hipHeader = Join-Path $HipRoot "include\hip\hip_runtime_api.h"
$hipClang  = Join-Path $HipRoot "bin\clang++.exe"
$hasHip = (Test-Path $hipHeader) -and (Test-Path $hipClang)
Write-Host ("  AMD HIP SDK       : " + ($(if ($hasHip) { "$HipRoot (arch: $HipArch)" } else { "MISSING at $HipRoot" })))
if (-not $hasHip) { $missing += "AMD HIP SDK 6.4.x at $HipRoot" }

if ($missing.Count -gt 0) {
    Write-Host ""
    Write-Host "Missing dependencies:" -ForegroundColor Red
    foreach ($m in $missing) { Write-Host "  - $m" -ForegroundColor Red }
    exit 1
}

Write-Section "Building Native AMD HIP osvtool.exe ($HipArch)"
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
    # Native exit codes do not trip $ErrorActionPreference: check each one.
    & $exe --version
    if ($LASTEXITCODE -ne 0) { throw "osvtool --version failed (exit code $LASTEXITCODE)" }
    & $exe selfcheck
    if ($LASTEXITCODE -ne 0) { throw "osvtool selfcheck FAILED (exit code $LASTEXITCODE)" }
}

Write-Section "Done"
