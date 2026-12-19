$ErrorActionPreference = 'Stop'
$build = Join-Path (Split-Path $PSScriptRoot) 'artifacts\native\Release'
$lab = Join-Path $build ('profile-test-' + [guid]::NewGuid().ToString('N'))
$bep = Join-Path $lab 'Test Profile\BepInEx'
$cfg = Join-Path $bep 'config\com.auuueser.somnium.cfg'
$utf8 = [Text.UTF8Encoding]::new($false)

function Test-StartupMode([string]$Folder, [string]$Expected) {
    $exe = Join-Path $Folder 'Somnium.NativeSmoke.exe'
    $result = & $exe --startup
    if ($LASTEXITCODE -ne 0 -or $result -notcontains $Expected) {
        throw "Expected $Expected in $Folder, got $result"
    }
}

try {
    [void][IO.Directory]::CreateDirectory((Split-Path $cfg))
    foreach ($name in 'Aueser-Somnium\native', 'Auuueser-Somnium\native', 'Somnium') {
        $folder = Join-Path $bep "plugins\$name"
        [void][IO.Directory]::CreateDirectory($folder)
        foreach ($file in 'Somnium.Native.dll', 'Somnium.NativeSmoke.exe') {
            Copy-Item -LiteralPath (Join-Path $build $file) -Destination $folder
        }
        if (Test-Path -LiteralPath $cfg) { Remove-Item -LiteralPath $cfg }
        Test-StartupMode $folder DEFAULT
        [IO.File]::WriteAllText($cfg, "[General]`r`nEnabled = false`r`n[FrameGeneration]`r`nEnabled = true", [Text.UTF8Encoding]::new($true))
        Test-StartupMode $folder DIRECT
        [IO.File]::WriteAllText($cfg, "[FrameGeneration]`nEnabled=false`n[General]`nEnabled=true", $utf8)
        Test-StartupMode $folder DIRECT
        [IO.File]::WriteAllText($cfg, "[AntiLag2]`nEnabled = false`n[FrameGeneration]`n# Enabled = false`nEnabled = True`n[General]`nEnabled=true`n[SuperResolution]`nEnabled=false", $utf8)
        Test-StartupMode $folder DEFAULT
    }
    'PASS - profile-local master and frame generation settings at startup.'
} finally {
    if (Test-Path -LiteralPath $lab) { Remove-Item -LiteralPath $lab -Recurse -Force }
}
