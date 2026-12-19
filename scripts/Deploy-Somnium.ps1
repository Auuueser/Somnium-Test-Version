param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [string]$ProfileDir = "D:\1New R2modman\LethalCompany\profiles\test5",
    [string]$GameDir = "D:\Steam\steamapps\common\Lethal Company",
    [switch]$InstallProxy,
    [switch]$BackupExistingProxy,
    [switch]$UninstallProxy
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BackupDir = Join-Path $RepoRoot "backups"
$ManifestPath = Join-Path $BackupDir "proxy-manifest.json"

function Get-ProxyHash([string]$Path) {
    (Get-FileHash -Algorithm SHA256 -LiteralPath $Path -ErrorAction Stop).Hash
}

function Assert-ProxyUnchanged {
    if (Test-Path -LiteralPath $ProxyTarget) {
        if ((Get-Item -LiteralPath $ProxyTarget -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "Refusing to modify a linked d3d11.dll."
        }
        if (!$expectedHash -or (Get-ProxyHash $ProxyTarget) -ne $expectedHash) {
            throw "d3d11.dll does not match the installation record. Leaving it and any backup untouched."
        }
    } elseif ($expectedHash) {
        throw "The recorded d3d11.dll is missing. Keeping the backup and installation record."
    }
}

if ($InstallProxy -and $UninstallProxy) { throw "Choose install or uninstall." }
$expectedHash = $null
$backupPath = $null
$backupHash = $null
$firstBackup = $false
if ($InstallProxy -or $UninstallProxy) {
    $ProxyTarget = [IO.Path]::GetFullPath((Join-Path (Resolve-Path -LiteralPath $GameDir).ProviderPath "d3d11.dll"))
    if (Test-Path -LiteralPath $ManifestPath) {
        $manifest = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
        if ($manifest.proxyTarget -isnot [string] -or $manifest.proxyTarget -ne $ProxyTarget -or
            $manifest.sha256 -isnot [string] -or $manifest.sha256 -notmatch '^[a-f0-9]{64}$' -or
            $manifest.hadExistingFile -isnot [bool]) {
            throw "Invalid installation record or a different game directory."
        }
        $expectedHash = $manifest.sha256
        $backupPath = $manifest.backupPath
        if ($backupPath) {
            if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($backupPath)) -ne $BackupDir -or
                [IO.Path]::GetFileName($backupPath) -notlike 'd3d11.dll.bak-*') {
                throw "Invalid backup path. No files changed."
            }
            $backupHash = Get-ProxyHash $backupPath
            if ($manifest.PSObject.Properties['backupSha256'] -and $manifest.backupSha256 -ne $backupHash) {
                throw "The original backup changed. No files changed."
            }
        } elseif ($manifest.hadExistingFile) {
            # Old releases discarded the original backup path on the second install.
            if ($manifest.PSObject.Properties['backupSha256'] -or
                (Get-ChildItem -LiteralPath $BackupDir -Filter 'd3d11.dll.bak-*' -File)) {
                throw "Missing original backup reference. Resolve the backup manually before continuing."
            }
            Write-Warning "Legacy record has no original backup. Only the verified Somnium proxy can be removed."
        }
    } elseif ($UninstallProxy) {
        if (Test-Path -LiteralPath (Join-Path $GameDir 'Somnium.d3d11.install')) {
            & "$PSScriptRoot\Remove-SomniumProxy.ps1" -GameDir $GameDir
            return
        }
        throw "No Somnium installation record. No files changed."
    } elseif (Test-Path -LiteralPath $ProxyTarget) {
        if (!$BackupExistingProxy) {
            throw "Another d3d11.dll exists. To back it up and replace it explicitly use -InstallProxy -BackupExistingProxy."
        }
        $expectedHash = Get-ProxyHash $ProxyTarget
        $backupHash = $expectedHash
        $backupPath = Join-Path $BackupDir ("d3d11.dll.bak-" + [guid]::NewGuid().ToString('N'))
        $firstBackup = $true
    }
    Assert-ProxyUnchanged
}

if ($UninstallProxy) {
    if ($backupPath) {
        $restore = "$ProxyTarget.$([guid]::NewGuid()).tmp"
        try {
            [IO.File]::Copy($backupPath, $restore)
            if ((Get-ProxyHash $restore) -ne $backupHash) { throw "Backup verification failed." }
            Assert-ProxyUnchanged
            [IO.File]::Replace($restore, $ProxyTarget, [NullString]::Value)
        } finally {
            if (Test-Path -LiteralPath $restore) { Remove-Item -LiteralPath $restore }
        }
    } else {
        Remove-Item -LiteralPath $ProxyTarget
    }
    Remove-Item -LiteralPath $ManifestPath
    Write-Host "[Somnium] Proxy rollback complete." -ForegroundColor Green
    return
}

$PluginOut = Join-Path $RepoRoot "src\Somnium.Plugin\bin\$Configuration\netstandard2.1"
$CoreOut = Join-Path $RepoRoot "src\Somnium.Core\bin\$Configuration\netstandard2.1"
$NativeOut = Join-Path $RepoRoot "artifacts\native\$Configuration"
$SignedBin = Join-Path $RepoRoot "vendor\fidelityfx\Kits\FidelityFX\signedbin"

$DestPlugin = Join-Path $ProfileDir "BepInEx\plugins\Auuueser-Somnium"
$DestNative = Join-Path $DestPlugin "native"

$runtimeDlls = @("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll")
foreach ($dll in $runtimeDlls) {
    if ((Get-Item -LiteralPath (Join-Path $SignedBin $dll)).Length -lt 1024) {
        throw "Incomplete AMD runtime DLL: $dll. Run scripts/Fetch-VendorSdks.ps1."
    }
}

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

foreach ($ffxDll in $runtimeDlls) {
    $src = Join-Path $SignedBin $ffxDll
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

    Assert-ProxyUnchanged
    if ($firstBackup) {
        [IO.File]::Copy($ProxyTarget, $backupPath)
        if ((Get-ProxyHash $backupPath) -ne $backupHash) { throw "Backup verification failed." }
    }
    $hash = Get-ProxyHash $ProxySrc
    $record = @{
        installedAtUtc = (Get-Date).ToUniversalTime().ToString("o")
        proxyTarget = $ProxyTarget
        sha256 = $hash
        hadExistingFile = [bool]$backupPath
        backupPath = $backupPath
        backupSha256 = $backupHash
    }
    $stage = "$ProxyTarget.$([guid]::NewGuid()).tmp"
    $newRecord = "$ManifestPath.$([guid]::NewGuid()).tmp"
    $previous = "$stage.previous"
    try {
        $record | ConvertTo-Json | Set-Content -LiteralPath $newRecord -Encoding UTF8
        [IO.File]::Copy($ProxySrc, $stage)
        if ((Get-ProxyHash $stage) -ne $hash) { throw "Proxy verification failed." }
        Assert-ProxyUnchanged
        if ($expectedHash) { [IO.File]::Replace($stage, $ProxyTarget, $previous) }
        else { [IO.File]::Move($stage, $ProxyTarget) }
        try {
            if (Test-Path -LiteralPath $ManifestPath) { [IO.File]::Replace($newRecord, $ManifestPath, [NullString]::Value) }
            else { [IO.File]::Move($newRecord, $ManifestPath) }
        } catch {
            if ((Get-ProxyHash $ProxyTarget) -eq $hash) {
                if ($expectedHash) { [IO.File]::Replace($previous, $ProxyTarget, [NullString]::Value) }
                else { Remove-Item -LiteralPath $ProxyTarget }
            }
            throw
        }
        if ($expectedHash) { Remove-Item -LiteralPath $previous }
    } finally {
        foreach ($temp in @($stage, $newRecord)) {
            if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp }
        }
    }

    Write-Host "  Proxy:   d3d11.dll -> $ProxyTarget (sha256: $($hash.Substring(0, 16))...)" -ForegroundColor Yellow
    Write-Host "  Note:    d3d11.dll only activates when launched with a profile containing Somnium.Native.dll." -ForegroundColor Gray
}

Write-Host "[Somnium] Deployment to $ProfileDir complete!" -ForegroundColor Green
