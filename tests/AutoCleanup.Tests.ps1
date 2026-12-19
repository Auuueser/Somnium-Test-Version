$ErrorActionPreference = 'Stop'
if ($env:SOMNIUM_DISABLE -or $env:SOMNIUM_NATIVE_DLL -or (Get-Process -Name 'Lethal Company' -ErrorAction SilentlyContinue)) {
    throw 'Close the game and clear Somnium overrides before running this test.'
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$zip = Join-Path $root 'artifacts\thunderstore\Somnium-1.0.0.zip'
$lab = (New-Item -ItemType Directory -Path (Join-Path $root ('artifacts\cleanup-test-' + [guid]::NewGuid().ToString('N')))).FullName
$exe = Join-Path $lab 'Lethal Company.exe'
$proxy = Join-Path $lab 'd3d11.dll'
$record = Join-Path $lab 'Somnium.d3d11.install'
$helper = Join-Path $lab 'Somnium.Uninstall.ps1'
$first = Join-Path $lab 'first\BepInEx\plugins\Somnium.dll'
$second = Join-Path $lab 'second\Somnium.dll'
$gate = Join-Path $lab 'exit'
$previousLocal = $env:LOCALAPPDATA
$env:LOCALAPPDATA = $lab
$setupLog = "$lab\Somnium\Setup.log"
function Start-Fixture {
    [IO.File]::Delete($gate)
    [IO.File]::Delete("$lab\ready")
    $game = Start-Process -FilePath $exe -WorkingDirectory $lab -WindowStyle Hidden -PassThru
    for ($i=0; $i -lt 100 -and !(Test-Path "$lab\ready"); $i++) { Start-Sleep -Milliseconds 100 }
    if ($game.HasExited -or !(Test-Path "$lab\ready")) { throw 'Fixture failed to start' }
    return $game
}
function Stop-Fixture($game) {
    [IO.File]::WriteAllText($gate, '')
    if (!$game.WaitForExit(5000)) { throw 'Fixture did not exit' }
}
function Assert-Preserved {
    foreach ($path in $proxy,$record,$helper) {
        if (!(Test-Path -LiteralPath $path)) { throw "Unexpected removal of $path" }
    }
}
try {
    @'
using System;
using System.IO;
using System.Runtime.InteropServices;
class Game {
    [DllImport("d3d11.dll")] static extern int D3D11CreateDevice(IntPtr adapter, int driver, IntPtr software, uint flags, IntPtr levels, uint count, uint sdk, IntPtr device, IntPtr level, IntPtr context);
    static void Main() {
        D3D11CreateDevice(IntPtr.Zero,1,IntPtr.Zero,0,IntPtr.Zero,0,7,IntPtr.Zero,IntPtr.Zero,IntPtr.Zero);
        File.WriteAllText("ready", "");
        for(int i=0;i<600 && !File.Exists("exit");i++) System.Threading.Thread.Sleep(50);
    }
}
'@ | Set-Content "$lab\check.cs" -Encoding ascii
    & "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /platform:x64 /target:exe "/out:$exe" "$lab\check.cs"
    if ($LASTEXITCODE) { throw 'Fixture compilation failed' }
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry('plugins/proxy/d3d11.dll'), $proxy)
        [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry('plugins/Somnium.dll'), "$lab\plugin.bin")
    } finally { $archive.Dispose() }
    $assembly = [Reflection.Assembly]::Load([IO.File]::ReadAllBytes("$lab\plugin.bin"))
    $source = $assembly.GetManifestResourceStream('Somnium.Uninstall.ps1')
    $output = [IO.File]::Create($helper)
    try { $source.CopyTo($output) } finally { $output.Dispose(); $source.Dispose() }
    $receipt = @("Somnium proxy v2 $((Get-FileHash $helper).Hash)", (Get-FileHash $proxy).Hash, $proxy, $first, $second)
    [IO.File]::WriteAllLines($record, [string[]]$receipt)
    New-Item -ItemType Directory "$lab\second" | Out-Null
    [IO.File]::WriteAllText($second, 'in use')
    Stop-Fixture (Start-Fixture)
    Rename-Item -LiteralPath $second -NewName 'Somnium.dll.disabled'
    Stop-Fixture (Start-Fixture)
    # Remove the disabled fixture before any incorrectly scheduled job could wake.
    [IO.File]::Delete("$second.disabled")
    [IO.Directory]::Delete("$lab\second")
    Start-Sleep -Seconds 7
    Assert-Preserved
    # Moving a parent folder, or disabling the whole mod, must protect the component.
    $disabledParent = Join-Path (Split-Path $first) 'SomeMod.disabled\nested'
    [IO.Directory]::CreateDirectory($disabledParent) | Out-Null
    $disabledPlugin = Join-Path $disabledParent 'Somnium.dll'
    [IO.File]::WriteAllText($disabledPlugin, 'disabled')
    $running = Start-Fixture
    try {
        $exclusive = [IO.File]::Open($helper, 'Open', 'Read', 'None')
        $exclusive.Dispose()
    } finally { Stop-Fixture $running }
    try {
        & "$root\scripts\Remove-SomniumProxy.ps1" -GameDir $lab -WhatIf
        throw 'Manual cleanup missed the disabled folder'
    } catch { if ($_.Exception.Message -notlike '*Still in use*') { throw } }
    [IO.File]::Delete($disabledPlugin)
    if (Test-Path $setupLog) { throw 'Disabled profiles generated a setup warning' }
    # A changed script must never be launched, even with a matching edited receipt.
    $original = [IO.File]::ReadAllBytes($helper)
    [IO.File]::AppendAllText($helper, [Environment]::NewLine + '# changed')
    $edited = $receipt.Clone()
    $edited[0] = "Somnium proxy v2 $((Get-FileHash $helper).Hash)"
    [IO.File]::WriteAllLines($record, [string[]]$edited)
    $running = Start-Fixture
    try {
        # The proxy holds a read lock whenever it has started the helper.
        $exclusive = [IO.File]::Open($helper, 'Open', 'Read', 'None')
        $exclusive.Dispose()
    } finally { Stop-Fixture $running }
    if (!(Test-Path $setupLog) -or !(Select-String -LiteralPath $setupLog -SimpleMatch '[Somnium.FG.Setup]' -Quiet)) {
        throw 'Changed script and receipt were not logged'
    }
    [IO.File]::WriteAllBytes($helper, $original)
    [IO.File]::WriteAllLines($record, [string[]]$receipt)
    $running = Start-Fixture
    [IO.Directory]::CreateDirectory((Split-Path $first)) | Out-Null
    [IO.File]::WriteAllText($first, 'reinstalled')
    Stop-Fixture $running
    Start-Sleep -Seconds 7
    Assert-Preserved
    [IO.File]::Delete($first)
    $other = Join-Path (Split-Path $first) 'OtherMod.dll'
    [IO.File]::WriteAllText($other, 'unrelated')
    $running = Start-Fixture
    [IO.File]::AppendAllText($record, "$lab\other\Somnium.dll" + [Environment]::NewLine)
    Stop-Fixture $running
    Start-Sleep -Seconds 7
    Assert-Preserved
    [IO.File]::WriteAllLines($record, [string[]]$receipt)
    $disable = $env:SOMNIUM_DISABLE
    $override = $env:SOMNIUM_NATIVE_DLL
    try {
        $env:SOMNIUM_DISABLE = ''
        $env:SOMNIUM_NATIVE_DLL = ''
        $running = Start-Fixture
    } finally {
        $env:SOMNIUM_DISABLE = $disable
        $env:SOMNIUM_NATIVE_DLL = $override
    }
    Start-Sleep -Seconds 1
    Assert-Preserved
    Stop-Fixture $running
    for ($i=0; $i -lt 150 -and (Test-Path $record); $i++) { Start-Sleep -Milliseconds 100 }
    foreach ($path in $proxy,$record,$helper) {
        if (Test-Path -LiteralPath $path) { throw "Leftover file $path" }
    }
    if ([IO.File]::ReadAllText($other) -ne 'unrelated') { throw 'Shared plugin directory changed' }
    Write-Host 'PASS - shared, disabled, reinstalled, changed script/receipt and last profile removed on exit.'
} finally {
    $env:LOCALAPPDATA = $previousLocal
    if ((Split-Path -Parent $lab) -eq "$root\artifacts" -and (Split-Path -Leaf $lab) -match '^cleanup-test-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $lab -Recurse -Force
    }
}
