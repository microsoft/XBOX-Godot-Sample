#Requires -Version 7
<#
.SYNOPSIS
Downloads the xbox-telemetry client packages used by official addon builds.

.DESCRIPTION
Fetches Microsoft.Xbox.Telemetry from the internal `gaming` Azure Artifacts feed (authenticated
with the signed-in Azure CLI account) and Microsoft.VCRTForwarders.140 from nuget.org, then
extracts both under build\packages\ (the default GDK_MIDDLEWARE_XBOX_TELEMETRY_DIR).

Only builds that configure with GODOT_ADDON_TELEMETRY=ON (the `official` and `official-release`
presets) need these packages. Those builds fail at configure when the packages are missing.
Public and contributor builds keep GODOT_ADDON_TELEMETRY=OFF and do not need this script.
#>
param(
    [string] $TelemetryVersion = '0.7.0.261112001',
    [string] $ForwardersVersion = '1.0.7',
    [string] $Destination = (Join-Path $PSScriptRoot '..\build\packages')
)

$ErrorActionPreference = 'Stop'

function Expand-Package([string] $Uri, [hashtable] $Headers, [string] $Target) {
    $nupkg = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName() + '.zip')
    try {
        Invoke-WebRequest -Uri $Uri -Headers $Headers -OutFile $nupkg
        if (Test-Path $Target) { Remove-Item -Recurse -Force $Target }
        Expand-Archive -Path $nupkg -DestinationPath $Target
    } finally {
        Remove-Item -Force -ErrorAction SilentlyContinue $nupkg
    }
}

$token = az account get-access-token --resource 499b84ac-1321-427f-aa17-267ca6975798 --query accessToken -o tsv
if ($LASTEXITCODE -ne 0 -or -not $token) {
    throw 'Could not get an Azure DevOps token. Run `az login` with an account that can read the gaming feed.'
}

New-Item -ItemType Directory -Force -Path $Destination | Out-Null
$Destination = (Resolve-Path $Destination).Path

Expand-Package `
    -Uri "https://pkgs.dev.azure.com/microsoft/_apis/packaging/feeds/gaming/nuget/packages/Microsoft.Xbox.Telemetry/versions/$TelemetryVersion/content?api-version=7.1-preview.1" `
    -Headers @{ Authorization = "Bearer $token" } `
    -Target (Join-Path $Destination 'Microsoft.Xbox.Telemetry')

# The telemetry DLL imports the Store CRT; unpackaged desktop hosts need the forwarders beside it.
Expand-Package `
    -Uri "https://www.nuget.org/api/v2/package/Microsoft.VCRTForwarders.140/$ForwardersVersion" `
    -Headers @{} `
    -Target (Join-Path $Destination 'Microsoft.VCRTForwarders.140')

Write-Host "xbox-telemetry packages extracted to $Destination. Configure with the official preset (GODOT_ADDON_TELEMETRY=ON)."
