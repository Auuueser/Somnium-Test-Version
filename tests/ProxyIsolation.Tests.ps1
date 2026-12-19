$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$zip = Join-Path $root 'artifacts\thunderstore\Somnium-1.0.0.zip'
$lab = (New-Item -ItemType Directory -Path (Join-Path $root ('artifacts\profile-test-' + [guid]::NewGuid().ToString('N')))).FullName
try {
if($env:SOMNIUM_NATIVE_DLL -or $env:SOMNIUM_DISABLE){throw 'environment override'}
@'
using System;
using System.Text;
using System.Runtime.InteropServices;
class TestProfile {
 [DllImport("d3d11.dll")] static extern int D3D11CreateDevice(IntPtr adapter,int driver,IntPtr software,uint flags,IntPtr levels,uint count,uint sdk,IntPtr device,IntPtr level,IntPtr context);
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)]static extern IntPtr GetModuleHandle(string name);
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)]static extern uint GetModuleFileName(IntPtr dll, StringBuilder path, int length);
 static void Main() {
  D3D11CreateDevice(IntPtr.Zero,1,IntPtr.Zero,0,IntPtr.Zero,0,7,IntPtr.Zero,IntPtr.Zero,IntPtr.Zero);
  var buf=new StringBuilder(2048);
  var mod=GetModuleHandle("Somnium.Native.dll");
  if(mod!=IntPtr.Zero)GetModuleFileName(mod,buf,2048);
  Console.WriteLine(mod==IntPtr.Zero ? "not loaded":buf.ToString().Substring(AppDomain.CurrentDomain.BaseDirectory.Length));
 }
}
'@| Set-Content "$lab\check.cs" -Encoding ascii
& "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /platform:x64 /target:exe "/out:$lab\test.exe" "$lab\check.cs"
if($LASTEXITCODE){throw 'compile'}
$archive=[IO.Compression.ZipFile]::OpenRead($zip)
try{
 foreach($folder in 'profile','bare','local'){
  $dest="$lab\$folder\BepInEx\plugins\Aueser-Somnium"
  if($folder -eq 'local'){$dest="$lab\staging/Aueser-Somnium"}
  [IO.Directory]::CreateDirectory("$dest/native")|Out-Null
  foreach($entry in $archive.Entries){
    if($entry.FullName -like 'plugins/native/*' -or ($folder -ne 'bare' -and $entry.FullName -in 'plugins/Somnium.dll','plugins/Somnium.Core.dll')){
      [IO.Compression.ZipFileExtensions]::ExtractToFile($entry,(Join-Path $dest $entry.FullName.Substring(8)))
    }
  }
 }
 [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry('plugins/proxy/d3d11.dll'),"$lab\d3d11.dll")
}finally{$archive.Dispose()}
function Assert-SomniumProfile([string]$Expected, [string[]]$Options) {
    $loaded = & "$lab\test.exe" @Options
    if ($LASTEXITCODE -or $loaded -ne $Expected) {
        throw "Expected $Expected, got $loaded ($Options)"
    }
}
$target = '--doorstop-target-assembly'
$active = "$lab\profile\BepInEx\core\BepInEx.Preloader.dll"
$empty = "$lab\clean\BepInEx\core\BepInEx.Preloader.dll"
$relative = 'BepInEx\plugins\Aueser-Somnium\native\Somnium.Native.dll'
Assert-SomniumProfile "profile\$relative" @('--doorstop-enabled','true',$target,$active)
Assert-SomniumProfile 'not loaded' @($target,$empty)
Assert-SomniumProfile 'not loaded' @($target,$active,'--doorstop-enabled','false')
Assert-SomniumProfile 'not loaded' @($target,"$lab\bare\BepInEx\core\BepInEx.Preloader.dll")
New-Item -ItemType Directory "$lab\BepInEx\plugins" | Out-Null
Copy-Item -LiteralPath "$lab\staging\Aueser-Somnium" -Destination "$lab\BepInEx\plugins" -Recurse
Assert-SomniumProfile $relative @()
Assert-SomniumProfile 'not loaded' @($target,$empty)
Assert-SomniumProfile 'not loaded' @("$target=$empty")
Assert-SomniumProfile 'not loaded' @('--doorstop-enabled=false')
Assert-SomniumProfile 'not loaded' @($target,'invalid')
Assert-SomniumProfile "profile\$relative" @("$target=$active")
'PASS - enabled, disabled, malformed, incomplete, manual and mixed profile loads.'
} finally {
    if ((Split-Path -Parent $lab) -eq (Join-Path $root 'artifacts') -and
        (Split-Path -Leaf $lab) -match '^profile-test-[a-f0-9]{32}$') {
        Remove-Item -LiteralPath $lab -Recurse -Force
    }
}
