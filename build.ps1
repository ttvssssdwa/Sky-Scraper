param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$TestsOnly
)

$ErrorActionPreference = "Stop"
$ProjectRoot = $PSScriptRoot
$Zig = Join-Path $ProjectRoot ".tools\zig\zig.exe"
$BuildRoot = Join-Path $ProjectRoot "build"
$ObjectRoot = Join-Path $BuildRoot "obj"
$BinRoot = Join-Path $BuildRoot "bin"

if (-not (Test-Path $Zig)) {
    throw "The project-local Zig compiler is missing. Run scripts\bootstrap-tools.ps1 first."
}

New-Item -ItemType Directory -Force -Path $ObjectRoot, $BinRoot | Out-Null
$Optimize = if ($Configuration -eq "Debug") { "-O0" } else { "-O3" }
$DebugFlags = if ($Configuration -eq "Debug") { @("-g") } else { @("-DNDEBUG") }
$IncludeMiniz = Join-Path $ProjectRoot "third_party\miniz"
$IncludeProject = Join-Path $ProjectRoot "cpp\include"

$MinizSources = @("miniz.c", "miniz_tdef.c", "miniz_tinfl.c", "miniz_zip.c")
$MinizObjects = @()
foreach ($Source in $MinizSources) {
    $Object = Join-Path $ObjectRoot ($Source.Replace(".c", ".o"))
    $Arguments = @(
        "cc", $Optimize, "-std=c99", "-I$IncludeMiniz", "-c",
        (Join-Path $IncludeMiniz $Source), "-o", $Object
    ) + $DebugFlags
    & $Zig @Arguments
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile $Source." }
    $MinizObjects += $Object
}

$CoreObject = Join-Path $ObjectRoot "core.o"
$CoreArguments = @(
    "c++", $Optimize, "-std=c++20", "-DUNICODE", "-D_UNICODE",
    "-I$IncludeProject", "-I$IncludeMiniz", "-Wall", "-Wextra", "-Wpedantic",
    "-Wno-unused-function", "-Wno-nullability-completeness", "-c",
    (Join-Path $ProjectRoot "cpp\src\core.cpp"), "-o", $CoreObject
) + $DebugFlags
& $Zig @CoreArguments
if ($LASTEXITCODE -ne 0) { throw "Failed to compile the extraction core." }

$TestExe = Join-Path $BinRoot "sky_extractor_tests.exe"
$TestArguments = @(
    "c++", $Optimize, "-std=c++20", "-DUNICODE", "-D_UNICODE",
    "-I$IncludeProject", "-I$IncludeMiniz", "-Wno-nullability-completeness",
    (Join-Path $ProjectRoot "cpp\tests\core_tests.cpp"), $CoreObject
) + $MinizObjects + @("-lbcrypt", "-o", $TestExe)
& $Zig @TestArguments
if ($LASTEXITCODE -ne 0) { throw "Failed to link the tests." }

if (-not $TestsOnly) {
    $AppExe = Join-Path $BinRoot "SkyPackExtractor.exe"
    $AppArguments = @(
        "c++", $Optimize, "-std=c++20", "-DUNICODE", "-D_UNICODE",
        "-I$IncludeProject", "-I$IncludeMiniz", "-Wno-nullability-completeness",
        "-Wno-unused-command-line-argument",
        (Join-Path $ProjectRoot "cpp\src\main.cpp"), $CoreObject
    ) + $MinizObjects + @(
        "-mwindows", "-lbcrypt", "-lcomctl32", "-lcomdlg32", "-lshell32",
        "-lole32", "-luuid", "-lgdi32", "-lgdiplus", "-o", $AppExe
    )
    & $Zig @AppArguments
    if ($LASTEXITCODE -ne 0) { throw "Failed to link SkyPackExtractor.exe." }
}

Write-Host "Build complete: $BinRoot"
