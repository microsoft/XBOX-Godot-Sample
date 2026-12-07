#Requires -Version 7.0
<#
.SYNOPSIS
    Stage original GDK NuGet metadata for component inventory.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string[]]$InstalledDirectories,
    [Parameter(Mandatory)][string]$Destination
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$packages = [ordered]@{ 'Microsoft.GDK.Core' = 'ms-gdk'; 'Microsoft.GDK.Windows' = 'ms-gdk' }
$version = $null
foreach ($directory in $InstalledDirectories) {
    $status = Get-Content -LiteralPath (Join-Path $directory 'vcpkg\status') -Raw
    $entries = @($status -split '\r?\n\r?\n' | Where-Object {
        $_ -match '(?m)^Package: ms-gdk\r?$' -and
        $_ -match '(?m)^Architecture: x64-windows\r?$' -and
        $_ -match '(?m)^Status: install ok installed\r?$' -and
        $_ -match '(?m)^Version: ([^\r\n]+)\r?$'
    })
    if ($entries.Count -ne 1 -or $entries[0] -notmatch '(?m)^Version: ([^\r\n]+)\r?$') {
        throw "Expected one installed x64-windows ms-gdk package in '$directory'."
    }
    if ($version -and $version -ne $Matches[1]) { throw 'Installed GDK versions disagree.' }
    $version = $Matches[1]
}
if (-not $version) { throw 'No installed GDK version supplied.' }
$metadata = @{}
$source = Join-Path $VcpkgRoot 'buildtrees\ms-gdk\src'
foreach ($file in Get-ChildItem -LiteralPath $source -Filter '*.nuspec' -File -Recurse) {
    $settings = [Xml.XmlReaderSettings]::new()
    $settings.DtdProcessing = [Xml.DtdProcessing]::Prohibit
    $settings.XmlResolver = $null
    $reader = [Xml.XmlReader]::Create($file.FullName, $settings)
    try {
        $document = [Xml.XmlDocument]::new()
        $document.XmlResolver = $null
        $document.Load($reader)
    } finally { $reader.Dispose() }
    $idNode = $document.SelectSingleNode("/*[local-name()='package']/*[local-name()='metadata']/*[local-name()='id']")
    $versionNode = $document.SelectSingleNode("/*[local-name()='package']/*[local-name()='metadata']/*[local-name()='version']")
    if ($null -eq $idNode -or $null -eq $versionNode) { throw "NuGet identity missing: $($file.FullName)" }
    $id = $idNode.InnerText
    if (-not $packages.Contains($id)) { continue }
    if ($versionNode.InnerText -ne $version) { throw "NuGet version mismatch: $id" }
    $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
    if ($metadata.ContainsKey($id) -and $metadata[$id].sha256 -ne $hash) {
        throw "Conflicting NuGet metadata: $id"
    }
    $metadata[$id] = [ordered]@{
        id = $id; version = $version; sha256 = $hash
        source = [IO.Path]::GetRelativePath($VcpkgRoot, $file.FullName)
    }
}
foreach ($id in $packages.Keys) {
    if (-not $metadata.ContainsKey($id)) { throw "Original NuGet metadata not found: $id" }
}
if (Test-Path -LiteralPath $Destination) { throw "Expected a fresh metadata destination: $Destination" }
New-Item -ItemType Directory -Path $Destination -Force | Out-Null
foreach ($id in $packages.Keys) {
    Copy-Item -LiteralPath (Join-Path $VcpkgRoot $metadata[$id].source) -Destination (Join-Path $Destination "$id.nuspec")
}
@($packages.Keys | ForEach-Object { $metadata[$_] }) | ConvertTo-Json -Depth 4 |
    Set-Content -LiteralPath (Join-Path $Destination 'metadata-evidence.json') -Encoding utf8
@{
    '$schema' = 'https://json.schemastore.org/component-detection-manifest.json'
    version = 1
    registrations = @($packages.Keys | ForEach-Object {
        @{ component = @{ type = 'nuget'; nuget = @{ name = $_; version = $version } }; developmentDependency = $false }
    })
} | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $Destination 'cgmanifest.json') -Encoding utf8
Write-Host 'Staged GDK Core and Windows metadata. Other dependencies and vcpkg SBOMs are unchanged.'
