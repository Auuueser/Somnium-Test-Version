$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$lab = Join-Path $root ('artifacts\deployment-test-' + [guid]::NewGuid().ToString('N'))
$scriptPath = Join-Path $lab 'scripts\Deploy-Somnium.ps1'
$game = Join-Path $lab 'game'
$profile = Join-Path $lab 'profile'
$dll = Join-Path $game 'd3d11.dll'
$manifest = Join-Path $lab 'backups\proxy-manifest.json'
$source = Join-Path $lab 'artifacts\native\Release\d3d11.dll'

function Write-Fixture([string]$Path, [string]$Value) {
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Path))
    [IO.File]::WriteAllText($Path, $Value)
}
function Assert-Contents([string]$Path, [string]$Expected) {
    if ([IO.File]::ReadAllText($Path) -cne $Expected) { throw "Unexpected contents of $Path" }
}
function Assert-Refused([scriptblock]$Action, [string]$Reason) {
    try { & $Action } catch {
        if ($_.Exception.Message -notmatch $Reason) { throw }
        return
    }
    throw "Expected failure: $Reason"
}
function Invoke-TestDeploy {
    $original = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = $lab
        & $scriptPath -GameDir $game -ProfileDir $profile @args 6>$null
    } finally { $env:LOCALAPPDATA = $original }
}

[void][IO.Directory]::CreateDirectory($game)
[void][IO.Directory]::CreateDirectory((Split-Path $scriptPath))
Copy-Item -LiteralPath (Join-Path $root 'scripts\Deploy-Somnium.ps1') -Destination $scriptPath
Copy-Item -LiteralPath (Join-Path $root 'scripts\Remove-SomniumProxy.ps1') -Destination (Split-Path $scriptPath)
foreach ($ext in 'dll','pdb') {
    Write-Fixture "$lab\src\Somnium.Plugin\bin\Release\netstandard2.1\Somnium.$ext" 'mock'
    Write-Fixture "$lab\src\Somnium.Core\bin\Release\netstandard2.1\Somnium.Core.$ext" 'mock'
}
Write-Fixture "$lab\artifacts\native\Release\Somnium.Native.dll" 'mock'
Write-Fixture $source 'version-1'
foreach ($name in 'loader','upscaler','framegeneration') {
    $runtime = "$lab\vendor\fidelityfx\Kits\FidelityFX\signedbin\amd_fidelityfx_$($name)_dx12.dll"
    Write-Fixture $runtime ('a' * 1024)
}
Invoke-TestDeploy -InstallProxy
Assert-Contents $dll 'version-1'
Invoke-TestDeploy -UninstallProxy
if (Test-Path -LiteralPath $dll) { throw 'Proxy left behind' }
Write-Fixture $dll 'other mod'
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'No Somnium'
Assert-Refused { Invoke-TestDeploy -InstallProxy } 'Another d3d11'
Assert-Contents $dll 'other mod'
Invoke-TestDeploy -InstallProxy -BackupExistingProxy
$backup = (Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json).backupPath
Assert-Contents $backup 'other mod'
Write-Fixture $source 'version-2'
Invoke-TestDeploy -InstallProxy
Assert-Contents $dll 'version-2'
if ((Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json).backupPath -ne $backup) { throw 'Lost backup' }
$record = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
$record.proxyTarget = Join-Path $lab 'unrelated.dll'
$record | ConvertTo-Json | Set-Content -LiteralPath $manifest
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'different game directory'
Assert-Contents $dll 'version-2'
$record.proxyTarget = $dll
$record.backupPath = $null
$record | ConvertTo-Json | Set-Content -LiteralPath $manifest
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'Missing original backup'
Assert-Contents $dll 'version-2'
$record.backupPath = $backup
$record | ConvertTo-Json | Set-Content -LiteralPath $manifest
Write-Fixture $dll 'replacement'
Assert-Refused { Invoke-TestDeploy -InstallProxy -BackupExistingProxy } 'does not match'
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'does not match'
Assert-Contents $dll 'replacement'
Write-Fixture $dll 'version-2'
Write-Fixture $backup 'corrupted'
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'backup changed'
Assert-Contents $dll 'version-2'
Write-Fixture $backup 'other mod'
Invoke-TestDeploy -UninstallProxy
Assert-Contents $dll 'other mod'
Write-Fixture $runtime 'incomplete'
Assert-Refused { Invoke-TestDeploy -InstallProxy -BackupExistingProxy } 'Incomplete AMD'
Assert-Contents $dll 'other mod'

# Shared automatic install with two known profiles. Use only this fixture's files.
$auto = Join-Path $game 'Somnium.d3d11.install'
$first = Join-Path $lab 'first\Somnium.dll'
$second = Join-Path $lab 'second\Somnium.dll'
Write-Fixture (Join-Path $game 'Lethal Company.exe') 'game'
Write-Fixture $dll 'bundled proxy'
$digest = (Get-FileHash $dll).Hash
@('Somnium proxy v1', $digest, $dll, $first, $second) | Set-Content -LiteralPath $auto -Encoding utf8
Write-Fixture $second 'installed'
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'Still in use'
Assert-Contents $dll 'bundled proxy'
Remove-Item -LiteralPath $second
Write-Fixture $dll 'replacement'
Assert-Refused { Invoke-TestDeploy -UninstallProxy } 'has changed'
if (!(Select-String -LiteralPath "$lab\Somnium\Setup.log" -SimpleMatch 'd3d11.dll has changed' -Quiet)) {
    throw 'Missing cleanup failure diagnostic'
}
Assert-Contents $dll 'replacement'
Write-Fixture $dll 'bundled proxy'
Invoke-TestDeploy -UninstallProxy
if ((Test-Path $dll) -or (Test-Path $auto)) { throw 'Incomplete cleanup' }
Write-Host "PASS - clean install, collision, update, replacement, rollback, shared profile cleanup and runtime checks."
