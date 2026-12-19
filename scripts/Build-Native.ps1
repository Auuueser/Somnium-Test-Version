param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release"
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$NativeDir = Join-Path $RepoRoot "native"
$BuildDir = Join-Path $NativeDir "build"
$OutDir = Join-Path $RepoRoot "artifacts\native\$Configuration"

$CmakeExe = "D:\VisualStudio\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $CmakeExe)) {
    $CmakeExe = (Get-Command cmake -ErrorAction Stop).Source
}

Write-Host "[Somnium] Configuring CMake (Visual Studio 17 2022, x64)..." -ForegroundColor Cyan
& $CmakeExe -S $NativeDir -B $BuildDir -G "Visual Studio 17 2022" -A x64 -DSOMNIUM_TEST_SLOW_DRAIN=OFF
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }

Write-Host "[Somnium] Building Somnium.Native, Somnium.Proxy (d3d11.dll), and Somnium.NativeSmoke ($Configuration)..." -ForegroundColor Cyan
& $CmakeExe --build $BuildDir --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { throw "Native C++ build failed." }

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$BuiltFiles = @(
    (Join-Path $BuildDir "$Configuration\Somnium.Native.dll"),
    (Join-Path $BuildDir "$Configuration\Somnium.Native.pdb"),
    (Join-Path $BuildDir "$Configuration\d3d11.dll"),
    (Join-Path $BuildDir "$Configuration\d3d11.pdb"),
    (Join-Path $BuildDir "$Configuration\Somnium.NativeSmoke.exe")
)

foreach ($f in $BuiltFiles) {
    if (Test-Path $f) {
        Copy-Item $f $OutDir -Force
        Write-Host "  Artifact: $(Split-Path -Leaf $f)" -ForegroundColor Green
    }
}

# Copy AMD FidelityFX signed DX12 DLLs if downloaded
$SignedBin = Join-Path $RepoRoot "vendor\fidelityfx\Kits\FidelityFX\signedbin"
foreach ($dll in @("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll")) {
    $src = Join-Path $SignedBin $dll
    if ((Test-Path $src) -and ((Get-Item $src).Length -gt 1024)) {
        Copy-Item $src $OutDir -Force
        Write-Host "  Runtime:  $dll" -ForegroundColor DarkGreen
    }
}

Write-Host "[Somnium] Native build complete -> $OutDir" -ForegroundColor Green
