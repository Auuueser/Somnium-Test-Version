param(
    [string]$FidelityFxTag = "v2.4.0",
    [string]$AntiLag2Tag = "v2.0.0a",
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$VendorRoot = Join-Path $RepoRoot "vendor"
$FfxRoot = Join-Path $VendorRoot "fidelityfx"
$Al2Root = Join-Path $VendorRoot "antilag2"

if ($Force -and (Test-Path $VendorRoot)) {
    Remove-Item -Recurse -Force $VendorRoot
}

# Remove any incomplete git checkout from earlier attempts
if (Test-Path (Join-Path $FfxRoot ".git")) {
    Remove-Item -Recurse -Force $FfxRoot
}

New-Item -ItemType Directory -Force -Path $FfxRoot, $Al2Root | Out-Null

function Download-GitHubFile {
    param(
        [string]$Repo,
        [string]$Ref,
        [string]$RelPath,
        [string]$DestPath
    )
    if ((Test-Path $DestPath) -and -not $Force) {
        return
    }
    $destDir = Split-Path -Parent $DestPath
    New-Item -ItemType Directory -Force -Path $destDir | Out-Null
    $url = "https://raw.githubusercontent.com/$Repo/$Ref/$RelPath"
    Write-Host "  GET $RelPath" -ForegroundColor DarkGray
    & curl.exe --http1.1 -fsSL --retry 5 --retry-delay 2 --retry-all-errors --connect-timeout 20 -o $DestPath $url
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  curl failed, retrying via Invoke-WebRequest..." -ForegroundColor Yellow
        Invoke-WebRequest -Uri $url -OutFile $DestPath -UseBasicParsing
    }
}

$FfxFiles = @(
    "Kits/FidelityFX/api/include/ffx_api.h",
    "Kits/FidelityFX/api/include/ffx_api.hpp",
    "Kits/FidelityFX/api/include/ffx_api_loader.h",
    "Kits/FidelityFX/api/include/ffx_api_matrix_helpers.h",
    "Kits/FidelityFX/api/include/ffx_api_matrix_helpers.hpp",
    "Kits/FidelityFX/api/include/ffx_api_types.h",
    "Kits/FidelityFX/api/include/dx12/ffx_api_dx12.h",
    "Kits/FidelityFX/api/include/dx12/ffx_api_dx12.hpp",
    "Kits/FidelityFX/upscalers/include/ffx_upscale.h",
    "Kits/FidelityFX/upscalers/include/ffx_upscale.hpp",
    "Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h",
    "Kits/FidelityFX/framegeneration/include/ffx_framegeneration.hpp",
    "Kits/FidelityFX/framegeneration/include/ffx_framegeneration_api_types.h",
    "Kits/FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h",
    "Kits/FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.hpp",
    "Kits/FidelityFX/signedbin/amd_fidelityfx_loader_dx12.dll",
    "Kits/FidelityFX/signedbin/amd_fidelityfx_loader_dx12.lib",
    "Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_dx12.dll",
    "Kits/FidelityFX/signedbin/amd_fidelityfx_framegeneration_dx12.dll"
)

Write-Host "[Somnium] Downloading AMD FidelityFX SDK ($FidelityFxTag)..." -ForegroundColor Cyan
foreach ($rel in $FfxFiles) {
    $dest = Join-Path $FfxRoot ($rel -replace '/', '\')
    Download-GitHubFile -Repo "GPUOpen-LibrariesAndSDKs/FidelityFX-SDK" -Ref $FidelityFxTag -RelPath $rel -DestPath $dest
}

$Al2Files = @(
    "ffx_antilag2_dx12.h",
    "ffx_antilag2_dx11.h",
    "LICENSE.txt"
)

Write-Host "[Somnium] Downloading AMD Anti-Lag 2 SDK ($AntiLag2Tag)..." -ForegroundColor Cyan
foreach ($rel in $Al2Files) {
    $dest = Join-Path $Al2Root ($rel -replace '/', '\')
    Download-GitHubFile -Repo "GPUOpen-LibrariesAndSDKs/AntiLag2-SDK" -Ref $AntiLag2Tag -RelPath $rel -DestPath $dest
}

# Verify key artifacts and print sizes + hashes
$Verify = @(
    (Join-Path $FfxRoot "Kits\FidelityFX\api\include\ffx_api.h"),
    (Join-Path $FfxRoot "Kits\FidelityFX\upscalers\include\ffx_upscale.h"),
    (Join-Path $FfxRoot "Kits\FidelityFX\framegeneration\include\ffx_framegeneration.h"),
    (Join-Path $FfxRoot "Kits\FidelityFX\signedbin\amd_fidelityfx_loader_dx12.dll"),
    (Join-Path $FfxRoot "Kits\FidelityFX\signedbin\amd_fidelityfx_upscaler_dx12.dll"),
    (Join-Path $FfxRoot "Kits\FidelityFX\signedbin\amd_fidelityfx_framegeneration_dx12.dll"),
    (Join-Path $Al2Root "ffx_antilag2_dx12.h")
)

foreach ($f in $Verify) {
    if (-not (Test-Path $f)) { throw "Missing artifact: $f" }
    $info = Get-Item $f
    if ($info.Length -lt 100) { throw "Downloaded file looks truncated/LFS pointer ($($info.Length) bytes): $f" }
    $hash = (Get-FileHash -Algorithm SHA256 $f).Hash.Substring(0, 16)
    Write-Host ("  OK: {0,-44} {1,10:N0} bytes  sha256:{2}..." -f $info.Name, $info.Length, $hash) -ForegroundColor Green
}

Write-Host "[Somnium] All vendor SDKs verified." -ForegroundColor Green
