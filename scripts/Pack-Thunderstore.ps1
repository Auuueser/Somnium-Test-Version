param(
    [string]$Ref = 'main'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$metadata = Get-Content -Raw -Encoding UTF8 -LiteralPath "$root\thunderstore\manifest.json" | ConvertFrom-Json
$version = $metadata.version_number
$repo = $metadata.website_url.TrimEnd('/')
$raw = $repo.Replace('https://github.com/', 'https://raw.githubusercontent.com/') + "/$Ref/"
$nativeDir = 'artifacts/native/Release'
$files = [ordered]@{
    'manifest.json' = 'thunderstore/manifest.json'
    'CHANGELOG.md' = 'CHANGELOG.md'
    'LICENSE.txt' = 'LICENSE'
    'icon.png' = 'thunderstore/icon.png'
    'THIRD_PARTY_NOTICES.md' = 'THIRD_PARTY_NOTICES.md'
    'plugins/Somnium.dll' = 'src/Somnium.Plugin/bin/Release/netstandard2.1/Somnium.dll'
    'plugins/Somnium.Core.dll' = 'src/Somnium.Core/bin/Release/netstandard2.1/Somnium.Core.dll'
    'plugins/proxy/d3d11.dll' = "$nativeDir/d3d11.dll"
    'plugins/native/Somnium.Native.dll' = "$nativeDir/Somnium.Native.dll"
}
foreach ($component in 'loader','upscaler','framegeneration') {
    $name = "amd_fidelityfx_${component}_dx12.dll"
    $files["plugins/native/$name"] = "$nativeDir/$name"
}

$readme = Get-Content -Raw -Encoding UTF8 -LiteralPath "$root\README.md"
if (!$readme.Contains($metadata.description) -or !$readme.Contains("v$version/")) {
    throw 'Version or description mismatch between README.md and manifest.json.'
}
foreach ($match in [regex]::Matches($readme, 'src="(assets/readme/[^"]+)"')) {
    $asset = $match.Groups[1].Value
    if (!(Test-Path -LiteralPath "$root\$asset" -PathType Leaf)) { throw "Missing demo $asset" }
}
$readme = $readme.Replace('src="thunderstore/icon.png"', 'src="' + $raw + 'thunderstore/icon.png"')
$readme = $readme.Replace('src="assets/', 'src="' + $raw + 'assets/').Replace('href="docs/', 'href="' + $repo + "/blob/$Ref/docs/")
foreach ($link in 'CHANGELOG.md', 'LICENSE', 'THIRD_PARTY_NOTICES.md') {
    $readme = $readme.Replace('href="' + $link + '"', 'href="' + $repo + "/blob/$Ref/$link" + '"')
}
foreach ($path in $files.Values) {
    $item = Get-Item -LiteralPath "$root\$path"
    if ($item.Extension -eq '.dll' -and $item.Length -lt 1024) { throw "Incomplete $path" }
    if ($item.Name -in 'Somnium.dll','Somnium.Core.dll') {
        $assembly = [Reflection.AssemblyName]::GetAssemblyName($item.FullName)
        if ($assembly.Version.ToString(3) -ne $version) { throw "Rebuild $path for $version" }
    }
}

# A managed build made before Build-Native can have a missing or stale resource.
$plugin = [Reflection.Assembly]::Load([IO.File]::ReadAllBytes((Join-Path $root $files['plugins/Somnium.dll'])))
$bundled = $plugin.GetManifestResourceStream('Somnium.Proxy.d3d11.dll')
if (!$bundled) { throw 'Missing embedded d3d11.dll. Build native first, then rebuild Somnium.Plugin.' }
try {
    $expected = (Get-FileHash -LiteralPath (Join-Path $root $files['plugins/proxy/d3d11.dll'])).Hash
    if ((Get-FileHash -InputStream $bundled).Hash -ne $expected) {
        throw 'Embedded d3d11.dll is stale. Rebuild Somnium.Plugin after Build-Native.'
    }
} finally { $bundled.Dispose() }
$cleanup = $plugin.GetManifestResourceStream('Somnium.Uninstall.ps1')
if (!$cleanup) { throw 'Missing embedded cleanup script.' }
try {
    $hash = (Get-FileHash -LiteralPath "$root/scripts/Remove-SomniumProxy.ps1").Hash
    if ((Get-FileHash -InputStream $cleanup).Hash -ne $hash -or
        ![Text.Encoding]::Unicode.GetString([IO.File]::ReadAllBytes((Join-Path $root $files['plugins/proxy/d3d11.dll']))).Contains($hash)) {
        throw 'Cleanup script mismatch. Rebuild native and managed components.'
    }
} finally { $cleanup.Dispose() }
$runtime = $plugin.GetManifestResourceStream('Somnium.runtime')
if (!$runtime) { throw 'Missing embedded native checksums. Rebuild Somnium.Plugin.' }
$reader = [IO.StreamReader]::new($runtime)
try {
    $checksums = @($reader.ReadToEnd().Trim() -split '\r?\n')
    foreach ($entry in $files.Keys | Where-Object { $_ -like 'plugins/native/*' }) {
        $hash = (Get-FileHash -LiteralPath (Join-Path $root $files[$entry])).Hash
        if ($checksums -notcontains "$hash $([IO.Path]::GetFileName($entry))") {
            throw "Stale native checksums for $entry. Rebuild Somnium.Plugin."
        }
    }
} finally { $reader.Dispose() }

$out = New-Item -ItemType Directory -Force -Path "$root\artifacts\thunderstore"
$zip = Join-Path $out.FullName "$($metadata.name)-$version.zip"
$stage = "$zip.$([guid]::NewGuid()).tmp"
$archive = [IO.Compression.ZipFile]::Open($stage, 'Create')
try {
    $entry = $archive.CreateEntry('README.md')
    $writer = [IO.StreamWriter]::new($entry.Open(), [Text.UTF8Encoding]::new($false))
    try { $writer.Write($readme) } finally { $writer.Dispose() }
    foreach ($file in $files.GetEnumerator()) {
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, "$root\$($file.Value)", $file.Key)
    }
} finally {
    $archive.Dispose()
}
Move-Item -LiteralPath $stage -Destination $zip -Force
Write-Host "Built $zip"
