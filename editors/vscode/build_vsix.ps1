$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$extDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent (Split-Path -Parent $extDir)
$outDir = Join-Path $rootDir "build"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$vsixPath = Join-Path $outDir "ce-lang-0.1.0.vsix"
if (Test-Path $vsixPath) { Remove-Item $vsixPath -Force }

$contentTypes = @'
<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension=".json" ContentType="application/json"/>
  <Default Extension=".vsixmanifest" ContentType="text/xml"/>
</Types>
'@

$manifest = @'
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011">
  <Metadata>
    <Identity Language="en-US" Id="ce-lang" Version="0.1.0" Publisher="local"/>
    <DisplayName>C Extended (ce)</DisplayName>
    <Description xml:space="preserve">Syntax highlighting for C Extended (.ce / .ceh)</Description>
    <Categories>Programming Languages</Categories>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code"/>
  </Installation>
  <Dependencies/>
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true"/>
  </Assets>
</PackageManifest>
'@

$zip = [System.IO.Compression.ZipFile]::Open($vsixPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    function Add-StringEntry($archive, $entryName, $text) {
        $entry = $archive.CreateEntry($entryName)
        $writer = New-Object System.IO.StreamWriter($entry.Open(), [System.Text.UTF8Encoding]::new($false))
        $writer.Write($text)
        $writer.Dispose()
    }

    function Add-FileEntry($archive, $entryName, $filePath) {
        $entry = $archive.CreateEntry($entryName)
        $inStream = [System.IO.File]::OpenRead($filePath)
        $outStream = $entry.Open()
        $inStream.CopyTo($outStream)
        $outStream.Dispose()
        $inStream.Dispose()
    }

    Add-StringEntry $zip "[Content_Types].xml" $contentTypes
    Add-StringEntry $zip "extension.vsixmanifest" $manifest
    Add-FileEntry $zip "extension/package.json" (Join-Path $extDir "package.json")
    Add-FileEntry $zip "extension/language-configuration.json" (Join-Path $extDir "language-configuration.json")
    Add-FileEntry $zip "extension/syntaxes/ce.tmLanguage.json" (Join-Path $extDir "syntaxes\ce.tmLanguage.json")
} finally {
    $zip.Dispose()
}

Write-Host "Built $vsixPath" -ForegroundColor Green
