[CmdletBinding(SupportsShouldProcess)]
param(
    [string]$GameDir,
    [int]$WaitForGameId = 0,
    [ValidatePattern('^[A-F0-9]{64}$')][string]$RecordHash
)

$ErrorActionPreference = 'Stop'
if (!$GameDir) { $GameDir = $PSScriptRoot }
function Get-SomniumDigest([string]$Path) {
    $file = [IO.File]::OpenRead($Path)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($file)).Replace('-', '') }
    finally { $sha.Dispose(); $file.Dispose() }
}
$root = (Resolve-Path -LiteralPath $GameDir).ProviderPath
$target = Join-Path $root 'd3d11.dll'
$record = Join-Path $root 'Somnium.d3d11.install'
$helper = Join-Path $root 'Somnium.Uninstall.ps1'
$automatic = $WaitForGameId -gt 0
if ($automatic) {
    if (!$RecordHash -or $PSCommandPath -ne $helper) { return }
    $game = Get-Process -Id $WaitForGameId -ErrorAction SilentlyContinue
    if ($game) {
        if ($game.Path -ne (Join-Path $root 'Lethal Company.exe')) { return }
        $game.WaitForExit()
    }
    # Allow a quick restart or an in-progress mod manager update to finish.
    Start-Sleep -Seconds 5
}
if (!(Test-Path -LiteralPath (Join-Path $root 'Lethal Company.exe') -PathType Leaf)) {
    throw 'Select the Lethal Company game directory.'
}
if (Get-Process -Name 'Lethal Company' -ErrorAction SilentlyContinue) {
    throw 'Close Lethal Company first.'
}
foreach ($path in $record, $target) {
    if (!(Test-Path -LiteralPath $path -PathType Leaf) -or
        ((Get-Item -LiteralPath $path -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Missing or linked installation file. Nothing removed: $path"
    }
}
$lines = @(Get-Content -LiteralPath $record -Encoding UTF8)
$managed = $lines[0] -cmatch '^Somnium proxy v2 ([A-F0-9]{64})$'
if ($managed) {
    $helperHash = $Matches[1]
    if (((Get-Item -LiteralPath $helper -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        (Get-SomniumDigest $helper) -ne $helperHash) {
        throw 'The installed cleanup script has changed. Nothing removed.'
    }
}
if ($automatic -and (!$managed -or (Get-SomniumDigest $record) -ne $RecordHash)) { return }
if ($lines.Count -lt 4 -or (!$managed -and $lines[0] -cne 'Somnium proxy v1') -or
    $lines[1] -notmatch '^[a-f0-9]{64}$' -or $lines[2] -ne $target) {
    throw 'Invalid Somnium installation record. Nothing removed.'
}
# Recorded profile paths are checked, never modified or used as removal targets.
foreach ($plugin in $lines[3..($lines.Count-1)]) {
    if ($plugin -notmatch '^[a-z]:\\.+\\Somnium\.dll$' -or
        !(Test-Path -LiteralPath ([IO.Path]::GetPathRoot($plugin)))) {
        throw 'Cannot verify all profiles. Nothing removed.'
    }
    if (Test-Path -LiteralPath $plugin) {
        throw "Still in use. Uninstall Somnium from this profile first: $plugin"
    }
    if ($automatic) {
        # Shared plugins/ folders can outlive Somnium. Match NoPluginFiles in cleanup.cpp.
        $folder = [IO.Path]::GetDirectoryName($plugin)
        foreach ($name in 'Somnium.dll','Somnium.Core.dll','Somnium.Native.dll','native\Somnium.Native.dll') {
            $dir = [IO.Path]::GetDirectoryName([IO.Path]::Combine($folder, $name))
            try {
                if ([IO.Directory]::GetFileSystemEntries($dir, [IO.Path]::GetFileName($name) + '*').Length) { return }
            } catch [IO.DirectoryNotFoundException] {}
        }
    }
}
if ((Get-SomniumDigest $target) -ne $lines[1]) {
    throw 'The installed d3d11.dll has changed. Nothing removed.'
}
if ($PSCmdlet.ShouldProcess($target, 'Remove the verified Somnium proxy and its installation record')) {
    if ($automatic -and ((Get-Process -Name 'Lethal Company' -ErrorAction SilentlyContinue) -or
        (Get-SomniumDigest $record) -ne $RecordHash)) { return }
    Remove-Item -LiteralPath $target
    if ($managed) { Remove-Item -LiteralPath $helper }
    Remove-Item -LiteralPath $record
    Write-Output 'Somnium frame generation component removed.'
}
