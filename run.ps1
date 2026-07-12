$ErrorActionPreference = "Stop"
$ProjectRoot = $PSScriptRoot
$App = Join-Path $ProjectRoot "build\bin\SkyPackExtractor.exe"

if (-not (Test-Path $App)) {
    & (Join-Path $ProjectRoot "build.ps1")
}

Start-Process -FilePath $App
