$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
$ToolsRoot = Join-Path $ProjectRoot ".tools"
$ZigRoot = Join-Path $ToolsRoot "zig"
$Archive = Join-Path $ToolsRoot "zig-0.16.0.zip"
$Unpack = Join-Path $ToolsRoot "zig-unpack"
$Url = "https://ziglang.org/download/0.16.0/zig-x86_64-windows-0.16.0.zip"
$ExpectedSha256 = "68659eb5f1e4eb1437a722f1dd889c5a322c9954607f5edcf337bc3684a75a7e"

if (Test-Path (Join-Path $ZigRoot "zig.exe")) {
    Write-Host "Zig is already available at $ZigRoot"
    exit 0
}

New-Item -ItemType Directory -Force -Path $ToolsRoot | Out-Null
Invoke-WebRequest $Url -OutFile $Archive
$ActualSha256 = (Get-FileHash $Archive -Algorithm SHA256).Hash.ToLowerInvariant()
if ($ActualSha256 -ne $ExpectedSha256) {
    Remove-Item -LiteralPath $Archive -Force
    throw "Zig archive checksum mismatch."
}

$ResolvedTools = [System.IO.Path]::GetFullPath($ToolsRoot)
$ResolvedUnpack = [System.IO.Path]::GetFullPath($Unpack)
if (-not $ResolvedUnpack.StartsWith(
    $ResolvedTools,
    [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to unpack outside the project tools directory."
}
if (Test-Path $Unpack) {
    Remove-Item -LiteralPath $Unpack -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $Unpack | Out-Null
tar.exe -xf $Archive -C $Unpack
$Extracted = Get-ChildItem $Unpack -Directory | Select-Object -First 1
Move-Item -LiteralPath $Extracted.FullName -Destination $ZigRoot
Remove-Item -LiteralPath $Unpack -Recurse -Force
Remove-Item -LiteralPath $Archive -Force
Write-Host "Installed Zig 0.16.0 at $ZigRoot"

