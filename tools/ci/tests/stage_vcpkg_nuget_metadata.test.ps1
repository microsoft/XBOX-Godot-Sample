#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$helper = Join-Path $root 'tools\ci\stage_vcpkg_nuget_metadata.ps1'
$fixture = Join-Path $root "build\test-fixtures\nuget-metadata-$([guid]::NewGuid())"
$vcpkg = Join-Path $fixture 'vcpkg'
$installed = @((Join-Path $fixture 'debug'), (Join-Path $fixture 'release'))
$destination = Join-Path $fixture 'staged'
$inputs = [ordered]@{
    'Microsoft.GDK.Core' = @('ms-gdk', '2604.4.7897')
    'Microsoft.GDK.Windows' = @('ms-gdk', '2604.4.7897')
    'Microsoft.GameInput' = @('gameinput', '3.4.218')
}

function Assert-Throws([scriptblock]$Action, [string]$Message) {
    try { & $Action } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        return
    }
    throw "Expected an error containing '$Message'."
}

try {
    $status = @"
Package: ms-gdk
Version: 2604.4.7897
Architecture: x64-windows
Status: install ok installed

Package: gameinput
Version: 3.4.218
Architecture: x64-windows
Status: install ok installed

"@
    foreach ($directory in $installed) {
        New-Item -ItemType Directory -Path (Join-Path $directory 'vcpkg') -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $directory 'vcpkg\status') -Value $status
    }
    foreach ($id in $inputs.Keys) {
        $directory = Join-Path $vcpkg "buildtrees\$($inputs[$id][0])\src\$id"
        New-Item -ItemType Directory -Path $directory -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $directory "$id.nuspec") -Value @"
<?xml version="1.0"?>
<package xmlns="http://schemas.microsoft.com/packaging/2013/05/nuspec.xsd">
  <metadata><id>$id</id><version>$($inputs[$id][1])</version></metadata>
</package>
"@
    }
    & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination
    $evidence = @(Get-Content -LiteralPath (Join-Path $destination 'metadata-evidence.json') -Raw | ConvertFrom-Json)
    if ($evidence.Count -ne 3) { throw 'Expected three NuGet identities.' }
    $manifest = Get-Content -LiteralPath (Join-Path $destination 'cgmanifest.json') -Raw | ConvertFrom-Json
    if ($manifest.version -ne 1 -or $manifest.registrations.Count -ne 3) {
        throw 'Expected three explicit component registrations.'
    }
    foreach ($registration in $manifest.registrations) {
        $nuget = $registration.component.nuget
        if ($registration.component.type -ne 'nuget' -or
            -not $inputs.Contains($nuget.name) -or
            $nuget.version -ne $inputs[$nuget.name][1] -or
            $registration.developmentDependency) {
            throw 'Component registration differs from the original installed NuGet identity.'
        }
    }
    foreach ($entry in $evidence) {
        $copy = Join-Path $destination "$($entry.id).nuspec"
        if ((Get-FileHash -LiteralPath $copy).Hash -ne $entry.sha256 -or
            (Get-FileHash -LiteralPath (Join-Path $vcpkg $entry.source)).Hash -ne $entry.sha256) {
            throw 'Original metadata bytes were not preserved.'
        }
    }
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'fresh metadata destination'
    $destination = Join-Path $fixture 'rejected'
    $releaseStatus = Join-Path $installed[1] 'vcpkg\status'
    Set-Content -LiteralPath $releaseStatus -Value ($status.Replace('3.4.218', '3.4.219'))
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'versions disagree'
    Set-Content -LiteralPath $releaseStatus -Value ($status.Replace('install ok installed', 'deinstall ok config-files'))
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'Expected one installed'
    Set-Content -LiteralPath $releaseStatus -Value $status
    $gameinput = Join-Path $vcpkg 'buildtrees\gameinput\src\Microsoft.GameInput\Microsoft.GameInput.nuspec'
    $original = Get-Content -LiteralPath $gameinput -Raw
    Set-Content -LiteralPath $gameinput -Value ($original.Replace('3.4.218', '3.4.219'))
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'does not match'
    Set-Content -LiteralPath $gameinput -Value ($original.Replace('<package ', '<!DOCTYPE package [<!ENTITY x SYSTEM "file:///not-allowed">]><package '))
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'DTD'
    Remove-Item -LiteralPath $gameinput
    Assert-Throws { & $helper -VcpkgRoot $vcpkg -InstalledDirectories $installed -Destination $destination } 'not found'
    if (Test-Path -LiteralPath $destination) { throw 'Invalid inputs created a scan destination.' }
    Write-Host 'NuGet metadata tests passed: original bytes, component registrations, fresh output, both configurations, installed status, version, DTD, missing metadata.'
} finally {
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
