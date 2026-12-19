[CmdletBinding(SupportsShouldProcess)]
param([string]$GameDir = $PSScriptRoot)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $GameDir).ProviderPath
$target = Join-Path $root 'd3d11.dll'
$record = Join-Path $root 'Somnium.d3d11.install'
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
if ($lines.Count -lt 4 -or $lines[0] -cne 'Somnium proxy v1' -or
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
}
if ((Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash -ne $lines[1]) {
    throw 'The installed d3d11.dll has changed. Nothing removed.'
}
if ($PSCmdlet.ShouldProcess($target, 'Remove the verified Somnium proxy and its installation record')) {
    Remove-Item -LiteralPath $target
    Remove-Item -LiteralPath $record
    Write-Output 'Somnium frame generation component removed.'
}
