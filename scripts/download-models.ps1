<#
.SYNOPSIS
  Downloads and decompresses the TinyASR English INT4 model (~32 MiB) and
  Silero VAD ONNX model (~2 MiB) from HuggingFace into .\models\.
#>
param(
    [string]$OutDir = "models",
    [string]$ModelName = "en-es-it-pt.tzf"
)

$ErrorActionPreference = "Stop"

$baseUrl = "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models"
$files = @(
    @{ Name = $ModelName;        Url = "$baseUrl/$ModelName.gz" },
    @{ Name = "silero_vad.onnx"; Url = "$baseUrl/silero_vad.onnx.gz" }
)

if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir | Out-Null
}

function Expand-GzipFile {
    param([string]$SourceGz, [string]$DestFile)
    $fullSrc = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($SourceGz)
    $fullDst = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($DestFile)
    $inStream = [System.IO.File]::OpenRead($fullSrc)
    try {
        $gzStream = New-Object System.IO.Compression.GZipStream($inStream, [System.IO.Compression.CompressionMode]::Decompress)
        try {
            $outStream = [System.IO.File]::Create($fullDst)
            try {
                $gzStream.CopyTo($outStream)
            } finally {
                $outStream.Dispose()
            }
        } finally {
            $gzStream.Dispose()
        }
    } finally {
        $inStream.Dispose()
    }
}

foreach ($item in $files) {
    $dest = Join-Path $OutDir $item.Name
    if (Test-Path $dest) {
        Write-Host "[SKIP] Already exists: $dest"
        continue
    }
    $gzPath = "$dest.gz"
    Write-Host "[DOWNLOAD] $($item.Url) -> $gzPath"
    Invoke-WebRequest -Uri $item.Url -OutFile $gzPath
    Write-Host "[EXTRACT] $gzPath -> $dest"
    Expand-GzipFile -SourceGz $gzPath -DestFile $dest
    Remove-Item $gzPath -Force
    $sizeMb = [Math]::Round((Get-Item $dest).Length / 1MB, 2)
    Write-Host "[OK] $dest ($sizeMb MB)"
}

Write-Host ""
Write-Host "Models ready in $OutDir. Run:"
Write-Host "  .\tinyflow.exe --dry-run"
