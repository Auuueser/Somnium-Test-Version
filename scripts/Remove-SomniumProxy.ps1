[CmdletBinding(SupportsShouldProcess)]
param(
    [string]$GameDir,
    [int]$WaitForGameId = 0,
    [ValidatePattern('^[A-F0-9]{64}$')][string]$RecordHash
)

$ErrorActionPreference = 'Stop'
trap {
    # The game logger is gone by the time automatic cleanup runs.
    $reason = $_.Exception.Message
    if (!$WhatIfPreference -and $env:LOCALAPPDATA) {
        try {
            $logDir = [IO.Directory]::CreateDirectory([IO.Path]::Combine($env:LOCALAPPDATA, 'Somnium'))
            $log = [IO.Path]::Combine($logDir.FullName, 'Setup.log')
            if (!($logDir.Attributes -band [IO.FileAttributes]::ReparsePoint) -and
                (!(Test-Path -LiteralPath $log) -or !([IO.File]::GetAttributes($log) -band [IO.FileAttributes]::ReparsePoint))) {
                $line = '{0:yyyy-MM-dd HH:mm:ss} [Somnium.FG.Setup] Cleanup failed in {1}: {2}' -f [DateTime]::Now,$GameDir,$reason
                [IO.File]::AppendAllText($log, $line + [Environment]::NewLine)
            }
        } catch { } # Preserve the original error when the log itself is not writable.
    }
    break
}
if (!$GameDir) { $GameDir = $PSScriptRoot }
function Get-SomniumDigest([string]$Path) {
    $file = [IO.File]::OpenRead($Path)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($file)).Replace('-', '') }
    finally { $sha.Dispose(); $file.Dispose() }
}
function Test-SomniumFiles([string]$Plugin) {
    $folder = [IO.Path]::GetDirectoryName($Plugin)
    foreach ($candidate in $folder, "$folder.disabled", "$folder.old") {
        foreach ($name in 'Somnium.dll','Somnium.Core.dll','Somnium.Native.dll','native\Somnium.Native.dll') {
            $dir = [IO.Path]::GetDirectoryName([IO.Path]::Combine($candidate, $name))
            try {
                if ([IO.Directory]::GetFileSystemEntries($dir, [IO.Path]::GetFileName($name) + '*').Length) { return $true }
            } catch [IO.DirectoryNotFoundException] {}
        }
    }
    # Include disabled and moved copies inside the registered profile. Never
    # follow junctions into another profile or use these paths for deletion.
    $marker = '\BepInEx\plugins'
    $index = ($folder + '\').IndexOf($marker + '\', [StringComparison]::OrdinalIgnoreCase)
    if ($index -lt 0) { return $false }
    $pending = [Collections.Generic.Stack[string]]::new()
    $pending.Push($folder.Substring(0, $index + $marker.Length))
    while ($pending.Count) {
        $dir = $pending.Pop()
        try { $items = [IO.Directory]::GetFileSystemEntries($dir) }
        catch [IO.DirectoryNotFoundException] { continue }
        foreach ($item in $items) {
            if ([IO.Path]::GetFileName($item) -match '^Somnium(\.Core|\.Native)?\.dll') { return $true }
            $attributes = [IO.File]::GetAttributes($item)
            if (($attributes -band [IO.FileAttributes]::Directory) -and
                !($attributes -band [IO.FileAttributes]::ReparsePoint)) { $pending.Push($item) }
        }
    }
    return $false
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
    if ($automatic) { return }
    throw 'Close Lethal Company first.'
}
$hasTarget = Test-Path -LiteralPath $target
$hasHelper = Test-Path -LiteralPath $helper
foreach ($path in $record, $target) {
    if (!$automatic -and $path -eq $target -and !$hasTarget) { continue }
    if (!(Test-Path -LiteralPath $path -PathType Leaf) -or
        ((Get-Item -LiteralPath $path -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Missing or linked installation file. Nothing removed: $path"
    }
}
$lines = @(Get-Content -LiteralPath $record -Encoding UTF8)
$managed = $lines[0] -cmatch '^Somnium proxy v2 ([A-F0-9]{64})$'
if ($managed -and ($automatic -or $hasHelper)) {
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
    if (Test-SomniumFiles $plugin) {
        if ($automatic) { return }
        throw "Still in use. Uninstall Somnium from this profile first: $plugin"
    }
}
if (!$hasTarget -and (!$managed -or !$hasHelper)) { throw 'No verifiable component remains.' }
if ($hasTarget -and (Get-SomniumDigest $target) -ne $lines[1]) {
    throw 'The installed d3d11.dll has changed. Nothing removed.'
}
if ($PSCmdlet.ShouldProcess($target, 'Remove the verified Somnium proxy and its installation record')) {
    if ($automatic -and ((Get-Process -Name 'Lethal Company' -ErrorAction SilentlyContinue) -or
        (Get-SomniumDigest $record) -ne $RecordHash)) { return }
    if ($hasTarget) { Remove-Item -LiteralPath $target }
    # The player can uninstall before the first restart following an upgrade.
    $previous = Join-Path $root 'Somnium.d3d11.previous'
    if ($managed -and (Test-Path -LiteralPath $previous -PathType Leaf) -and
        !((Get-Item -LiteralPath $previous -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -and
        (Get-SomniumDigest $previous) -in @(
            'FF869D4FD68245BE94348EFF02872434BCEF048FE0F95763973237B711CAC19F',
            'C3D08EA8BD0782EF4B4B17CAE0297BF080EB45F6CA55079DD165445C0ED42340',
            '3295B9B4E02B048B287CF8D577D1C96DBD8D340307C65A5364CBCF30DBE0E33A')) {
        Remove-Item -LiteralPath $previous
    }
    if ($managed -and $hasHelper) { Remove-Item -LiteralPath $helper }
    Remove-Item -LiteralPath $record
    Write-Output 'Somnium frame generation component removed.'
}
