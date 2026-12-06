param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$ProfileDir = "D:\1New R2modman\LethalCompany\profiles\test5",
    [string]$GameDir = "D:\Steam\steamapps\common\Lethal Company",
    [switch]$InstallProxy,
    [switch]$UninstallProxy
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BackupDir = Join-Path $RepoRoot "backups"
$ManifestPath = Join-Path $BackupDir "proxy-manifest.json"
$ProxyTarget = Join-Path $GameDir "d3d11.dll"

if ($UninstallProxy) {
    if (Test-Path $ProxyTarget) {
        Remove-Item $ProxyTarget -Force
        Write-Host "[Somnium] Removed d3d11.dll proxy from $GameDir" -ForegroundColor Yellow
    }
    if (Test-Path $ManifestPath) {
        $manifest = Get-Content $ManifestPath -Raw | ConvertFrom-Json
        if ($manifest.hadExistingFile -and $manifest.backupPath -and (Test-Path $manifest.backupPath)) {
            Copy-Item $manifest.backupPath $ProxyTarget -Force
            Write-Host "[Somnium] Restored previous d3d11.dll from backup." -ForegroundColor Green
        }
        Remove-Item $ManifestPath -Force
    }
    Write-Host "[Somnium] Proxy rollback complete." -ForegroundColor Green
    return
}

$PluginOut = Join-Path $RepoRoot "src\Somnium.Plugin\bin\$Configuration\netstandard2.1"
$CoreOut = Join-Path $RepoRoot "src\Somnium.Core\bin\$Configuration\netstandard2.1"
$NativeOut = Join-Path $RepoRoot "artifacts\native\$Configuration"
$SignedBin = Join-Path $RepoRoot "vendor\fidelityfx\Kits\FidelityFX\signedbin"

$DestPlugin = Join-Path $ProfileDir "BepInEx\plugins\Auuueser-Somnium"
$DestNative = Join-Path $DestPlugin "native"

New-Item -ItemType Directory -Force -Path $DestPlugin, $DestNative | Out-Null

# 1. Copy managed plugin assemblies
foreach ($pair in @(
    @{ Src = (Join-Path $PluginOut "Somnium.dll"); Dst = $DestPlugin },
    @{ Src = (Join-Path $PluginOut "Somnium.pdb"); Dst = $DestPlugin },
    @{ Src = (Join-Path $CoreOut "Somnium.Core.dll"); Dst = $DestPlugin },
    @{ Src = (Join-Path $CoreOut "Somnium.Core.pdb"); Dst = $DestPlugin }
)) {
    if (-not (Test-Path $pair.Src)) {
        throw "Managed artifact missing: $($pair.Src). Run dotnet build Somnium.sln -c $Configuration first."
    }
    Copy-Item $pair.Src $pair.Dst -Force
    Write-Host "  Plugin:  $(Split-Path -Leaf $pair.Src) -> $DestPlugin" -ForegroundColor Green
}

# 2. Copy native engine & AMD FidelityFX runtime DLLs into profile native folder
$NativeDll = Join-Path $NativeOut "Somnium.Native.dll"
if (-not (Test-Path $NativeDll)) {
    throw "Native artifact missing: $NativeDll. Run scripts/Build-Native.ps1 -Configuration $Configuration first."
}
Copy-Item $NativeDll $DestNative -Force
Write-Host "  Native:  Somnium.Native.dll -> $DestNative" -ForegroundColor Green

$NativePdb = Join-Path $NativeOut "Somnium.Native.pdb"
if (Test-Path $NativePdb) {
    Copy-Item $NativePdb $DestNative -Force
}

foreach ($ffxDll in @("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll")) {
    $src = Join-Path $SignedBin $ffxDll
    if (-not (Test-Path $src) -or (Get-Item $src).Length -lt 1024) {
        Write-Warning "Missing or incomplete AMD runtime DLL: $src (run scripts/Fetch-VendorSdks.ps1)"
        continue
    }
    Copy-Item $src $DestNative -Force
    Write-Host "  FFX DLL: $ffxDll -> $DestNative" -ForegroundColor Cyan
}

# 3. Optional thin profile-isolated d3d11.dll proxy installation (with backup manifest)
if ($InstallProxy) {
    $ProxySrc = Join-Path $NativeOut "d3d11.dll"
    if (-not (Test-Path $ProxySrc)) {
        throw "Proxy DLL missing: $ProxySrc"
    }
    New-Item -ItemType Directory -Force -Path $BackupDir | Out-Null

    $hadExisting = Test-Path $ProxyTarget
    $backupPath = $null
    if ($hadExisting -and -not (Test-Path $ManifestPath)) {
        $backupPath = Join-Path $BackupDir ("d3d11.dll.bak-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
        Copy-Item $ProxyTarget $backupPath -Force
    }

    Copy-Item $ProxySrc $ProxyTarget -Force
    $hash = (Get-FileHash -Algorithm SHA256 $ProxyTarget).Hash

    @{
        installedAtUtc = (Get-Date).ToUniversalTime().ToString("o")
        proxyTarget = $ProxyTarget
        sha256 = $hash
        hadExistingFile = $hadExisting
        backupPath = $backupPath
    } | ConvertTo-Json | Set-Content -Path $ManifestPath -Encoding UTF8

    Write-Host "  Proxy:   d3d11.dll -> $ProxyTarget (sha256: $($hash.Substring(0, 16))...)" -ForegroundColor Yellow
    Write-Host "  Note:    d3d11.dll only activates when launched with a profile containing Somnium.Native.dll." -ForegroundColor Gray
}

Write-Host "[Somnium] Deployment to $ProfileDir complete!" -ForegroundColor Green
