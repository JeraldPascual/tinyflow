<#
.SYNOPSIS
  Builds tinyflow.exe on Windows 11 (x86_64) using Blood + Clang/LLD + tinyasr.lib.
#>
param(
    [switch]$DebugBuild,
    [string]$TinyAsrDir = "vendor\tinyasr"
)

$ErrorActionPreference = "Stop"

$libDir = "vendor\lib"
$libPath = Join-Path $libDir "tinyasr.lib"

if (-not (Test-Path $libPath)) {
    $cargo = Get-Command cargo -ErrorAction SilentlyContinue
    if ($null -eq $cargo) {
        Write-Error @"
Missing $libPath and 'cargo' is not installed on this machine.

You have two options:
  1. Download tinyasr.lib from this repo's GitHub Actions workflow artifact:
       gh run download --name tinyasr-windows-x86_64 -D vendor\lib
  2. Install Rust (https://rustup.rs) with the x86_64-pc-windows-msvc toolchain
     and re-run .\build.ps1 so it compiles dkaraush/tinyasr automatically.
"@
        exit 1
    }

    if (-not (Test-Path $TinyAsrDir)) {
        Write-Host "[CLONE] dkaraush/tinyasr -> $TinyAsrDir"
        git clone --depth 1 https://github.com/dkaraush/tinyasr.git $TinyAsrDir
    }

    Write-Host "[BUILD] Compiling tinyasr.lib with cargo --release --features c-api"
    Push-Location $TinyAsrDir
    try {
        cargo build --release --features c-api
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }

    if (-not (Test-Path $libDir)) {
        New-Item -ItemType Directory -Path $libDir | Out-Null
    }
    Copy-Item (Join-Path $TinyAsrDir "target\release\tinyasr.lib") $libPath -Force
    Write-Host "[OK] Copied $libPath"
}

Write-Host "[CHECK] blood check / lint / test"
blood check
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

blood lint
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

blood test --engine vm
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$modeFlag = if ($DebugBuild) { "--dev" } else { "--release" }
Write-Host "[BUILD] blood build $modeFlag -o tinyflow.exe"
blood build $modeFlag -o tinyflow.exe
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$sizeKb = [Math]::Round((Get-Item "tinyflow.exe").Length / 1KB, 1)
Write-Host "[OK] Built tinyflow.exe ($sizeKb KB)"
