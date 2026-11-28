# Builds messer-<version>.vsix from this folder (no npm/vsce needed) and,
# with -Install, installs it into VS Code.
#   powershell -File editors\vscode\package.ps1 -Install
param([switch]$Install)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$pkg = Get-Content "$here\package.json" -Raw | ConvertFrom-Json
$out = Join-Path $here "messer-$($pkg.version).vsix"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

$manifest = @"
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    <Identity Language="en-US" Id="$($pkg.name)" Version="$($pkg.version)" Publisher="$($pkg.publisher)" />
    <DisplayName>$($pkg.displayName)</DisplayName>
    <Description xml:space="preserve">$($pkg.description)</Description>
    <Categories>Programming Languages</Categories>
    <Icon>extension/images/icon.png</Icon>
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="$($pkg.engines.vscode)" />
    </Properties>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code" />
  </Installation>
  <Dependencies />
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true" />
    <Asset Type="Microsoft.VisualStudio.Services.Icons.Default" Path="extension/images/icon.png" Addressable="true" />
  </Assets>
</PackageManifest>
"@
$types = @"
<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension=".json" ContentType="application/json" />
  <Default Extension=".js" ContentType="application/javascript" />
  <Default Extension=".md" ContentType="text/markdown" />
  <Default Extension=".vsixmanifest" ContentType="text/xml" />
  <Default Extension=".png" ContentType="image/png" />
  <Default Extension=".svg" ContentType="image/svg+xml" />
</Types>
"@

if (Test-Path $out) { Remove-Item $out }
$zip = [System.IO.Compression.ZipFile]::Open($out, "Create")
function Add-Text($name, $text) {
    $e = $zip.CreateEntry($name)
    $w = New-Object System.IO.StreamWriter($e.Open(), (New-Object System.Text.UTF8Encoding $false))
    $w.Write($text)
    $w.Close()
}
Add-Text "extension.vsixmanifest" $manifest
Add-Text "[Content_Types].xml" $types
foreach ($f in "package.json", "extension.js", "language-configuration.json", "snippets.json", "README.md", "syntaxes/messer.tmLanguage.json", "images/icon.png", "images/file-icon.svg") {
    [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, (Join-Path $here $f), "extension/$f") | Out-Null
}
$zip.Dispose()
"built $out"
if ($Install) { & code --install-extension $out --force }
