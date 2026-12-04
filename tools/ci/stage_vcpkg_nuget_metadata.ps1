#Requires -Version 7.0
<#
.SYNOPSIS
    Stages original NuGet metadata from the vcpkg build trees for component detection.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string[]]$InstalledDirectories,
    [Parameter(Mandatory)][string]$Destination
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$packages = [ordered]@{
    'Microsoft.GDK.Core' = 'ms-gdk'
    'Microsoft.GDK.Windows' = 'ms-gdk'
    'Microsoft.GameInput' = 'gameinput'
}
$versions = @{}
foreach ($directory in $InstalledDirectories) {
    $status = Get-Content -LiteralPath (Join-Path $directory 'vcpkg\status') -Raw
    foreach ($port in @($packages.Values | Select-Object -Unique)) {
        $entries = @($status -split '\r?\n\r?\n' | Where-Object {
            $_ -match "(?m)^Package: $([regex]::Escape($port))\r?$" -and
            $_ -match '(?m)^Architecture: x64-windows\r?$' -and
            $_ -match '(?m)^Status: install ok installed\r?$' -and
            $_ -match '(?m)^Version: ([^\r\n]+)\r?$'
        })
        if ($entries.Count -ne 1 -or $entries[0] -notmatch '(?m)^Version: ([^\r\n]+)\r?$') {
            throw "Expected one installed x64-windows package for '$port' in '$directory'."
        }
        $version = $Matches[1]
        if ($versions.ContainsKey($port) -and $versions[$port] -ne $version) {
            throw "Installed versions disagree for '$port'."
        }
        $versions[$port] = $version
    }
}
if ($versions.Count -ne 2) { throw 'No installed package versions were supplied.' }

$metadata = @{}
foreach ($port in @($packages.Values | Select-Object -Unique)) {
    $source = Join-Path $VcpkgRoot "buildtrees\$port\src"
    foreach ($file in Get-ChildItem -LiteralPath $source -Filter '*.nuspec' -File -Recurse) {
        $settings = [System.Xml.XmlReaderSettings]::new()
        $settings.DtdProcessing = [System.Xml.DtdProcessing]::Prohibit
        $settings.XmlResolver = $null
        $reader = [System.Xml.XmlReader]::Create($file.FullName, $settings)
        try {
            $document = [System.Xml.XmlDocument]::new()
            $document.XmlResolver = $null
            $document.Load($reader)
        } finally {
            $reader.Dispose()
        }
        $idNode = $document.SelectSingleNode("/*[local-name()='package']/*[local-name()='metadata']/*[local-name()='id']")
        $versionNode = $document.SelectSingleNode("/*[local-name()='package']/*[local-name()='metadata']/*[local-name()='version']")
        if ($null -eq $idNode -or $null -eq $versionNode) {
            throw "NuGet identity is missing from '$($file.FullName)'."
        }
        $id = $idNode.InnerText
        if (-not $packages.Contains($id)) { continue }
        if ($packages[$id] -ne $port -or $versionNode.InnerText -ne $versions[$port]) {
            throw "NuGet identity does not match the installed '$port' package: '$id'."
        }
        $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
        if ($metadata.ContainsKey($id) -and $metadata[$id].sha256 -ne $hash) {
            throw "Conflicting NuGet metadata for '$id'."
        }
        $metadata[$id] = [ordered]@{
            id = $id; version = $versionNode.InnerText; sha256 = $hash
            source = [IO.Path]::GetRelativePath($VcpkgRoot, $file.FullName)
        }
    }
}
foreach ($id in $packages.Keys) {
    if (-not $metadata.ContainsKey($id)) { throw "Original NuGet metadata not found for '$id'." }
}
if (Test-Path -LiteralPath $Destination) { throw "Expected a fresh metadata destination: $Destination" }
New-Item -ItemType Directory -Path $Destination -Force | Out-Null
foreach ($id in $packages.Keys) {
    Copy-Item -LiteralPath (Join-Path $VcpkgRoot $metadata[$id].source) -Destination (Join-Path $Destination "$id.nuspec")
}
@($packages.Keys | ForEach-Object { $metadata[$_] }) | ConvertTo-Json -Depth 4 |
    Set-Content -LiteralPath (Join-Path $Destination 'metadata-evidence.json') -Encoding utf8
$manifest = [ordered]@{
    '$schema' = 'https://json.schemastore.org/component-detection-manifest.json'
    version = 1
    registrations = @($packages.Keys | ForEach-Object {
        [ordered]@{
            component = [ordered]@{
                type = 'nuget'
                nuget = [ordered]@{ name = $_; version = $metadata[$_].version }
            }
            developmentDependency = $false
        }
    })
}
$manifest | ConvertTo-Json -Depth 6 |
    Set-Content -LiteralPath (Join-Path $Destination 'cgmanifest.json') -Encoding utf8
Write-Host 'Staged three original NuGet specifications and their component registrations; no vcpkg SBOMs were changed.'
