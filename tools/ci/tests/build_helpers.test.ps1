#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$fixture = Join-Path $root "build\test-fixtures\build-helpers-$([guid]::NewGuid())"
New-Item -ItemType Directory -Path $fixture -Force | Out-Null
function Assert-Rejected([scriptblock]$Action, [string]$Message) {
    try { & $Action } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        return
    }
    throw "Expected rejection: $Message"
}
try {
    $producer = Join-Path $fixture 'producer.json'
    $consumer = Join-Path $fixture 'consumer.json'
    $merged = Join-Path $fixture 'merged.json'
    '{"documents":{"producer/*":"https://example.test/source/*"}}' | Set-Content $producer
    '{"documents":{"consumer/a.cpp":"https://example.test/a.cpp","producer/*":"https://example.test/source/*"}}' |
        Set-Content $consumer
    & "$root\tools\ci\merge_sourcelink.ps1" -Producer $producer -Consumer $consumer -Destination $merged
    $map = Get-Content $merged -Raw | ConvertFrom-Json -AsHashtable
    if ($map.documents.Count -ne 2) { throw 'Merged sources were lost.' }
    '{"documents":{"producer/*":"https://example.test/wrong/*"}}' | Set-Content $consumer
    Assert-Rejected {
        & "$root\tools\ci\merge_sourcelink.ps1" -Producer $producer -Consumer $consumer -Destination $merged
    } 'Conflicting SourceLink'
    '{"documents":{"producer/*":"https://example.test/Source/*"}}' | Set-Content $producer
    '{"documents":{"producer/*":"https://example.test/source/*"}}' | Set-Content $consumer
    Assert-Rejected {
        & "$root\tools\ci\merge_sourcelink.ps1" -Producer $producer -Consumer $consumer -Destination $merged
    } 'Conflicting SourceLink'
    '{"documents":{"consumer/*":"http://example.test/*"}}' | Set-Content $consumer
    Assert-Rejected {
        & "$root\tools\ci\merge_sourcelink.ps1" -Producer $producer -Consumer $consumer -Destination $merged
    } 'Invalid SourceLink'
    '{}' | Set-Content $consumer
    Assert-Rejected {
        & "$root\tools\ci\merge_sourcelink.ps1" -Producer $producer -Consumer $consumer -Destination $merged
    } 'documents missing'
    $hash = (Get-FileHash $producer).Hash.ToLowerInvariant()
    $manifest = Join-Path $fixture 'SHA256SUMS.txt'
    "$hash  producer.json" | Set-Content $manifest
    & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture
    @("$hash  producer.json", "$hash  producer.json") | Set-Content $manifest
    Assert-Rejected { & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture } 'Duplicate checksum'
    "$hash  producer.json" | Set-Content $manifest
    'changed' | Set-Content $producer
    Assert-Rejected { & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture } 'checksum mismatch'
    "$hash  ../outside.json" | Set-Content $manifest
    Assert-Rejected { & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture } 'outside package'
    "$hash  $producer" | Set-Content $manifest
    Assert-Rejected { & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture } 'outside package'
    'invalid' | Set-Content $manifest
    Assert-Rejected { & "$root\tools\ci\verify_private_cpp.ps1" -Root $fixture } 'Invalid checksum'

    $installed = Join-Path $fixture 'installed'
    $metadata = Join-Path $fixture 'buildtrees\ms-gdk\src'
    New-Item -ItemType Directory -Path (Join-Path $installed 'vcpkg'), $metadata -Force | Out-Null
    "Package: ms-gdk`nArchitecture: x64-windows`nVersion: 1.2.3`nStatus: install ok installed`n" |
        Set-Content (Join-Path $installed 'vcpkg\status')
    foreach ($id in @('Microsoft.GDK.Core', 'Microsoft.GDK.Windows')) {
        "<package><metadata><id>$id</id><version>1.2.3</version></metadata></package>" |
            Set-Content (Join-Path $metadata "$id.nuspec")
        "<package><metadata><id>$id</id><version>1.0.0</version></metadata></package>" |
            Set-Content (Join-Path $metadata "$id-older.nuspec")
    }
    $destination = Join-Path $fixture 'staged'
    & "$root\tools\ci\stage_vcpkg_nuget_metadata.ps1" -VcpkgRoot $fixture `
        -InstalledDirectories @($installed) -Destination $destination
    foreach ($id in @('Microsoft.GDK.Core', 'Microsoft.GDK.Windows')) {
        if ((Get-FileHash (Join-Path $metadata "$id.nuspec")).Hash -ne
            (Get-FileHash (Join-Path $destination "$id.nuspec")).Hash) { throw 'NuGet metadata bytes changed.' }
    }
    $components = Get-Content (Join-Path $destination 'cgmanifest.json') -Raw | ConvertFrom-Json
    if ($components.registrations.Count -ne 2) { throw 'Incorrect GDK component inventory.' }
    '<!DOCTYPE package [<!ENTITY bad "bad">]><package/>' |
        Set-Content (Join-Path $metadata 'bad.nuspec')
    Assert-Rejected {
        & "$root\tools\ci\stage_vcpkg_nuget_metadata.ps1" -VcpkgRoot $fixture `
            -InstalledDirectories @($installed) -Destination (Join-Path $fixture 'bad-stage')
    } 'DTD'
    if ($IsWindows) {
        $vs = Join-Path $fixture 'vs'
        $libs = Join-Path $vs 'VC\Tools\MSVC\1.2.3\lib\spectre\x64'
        New-Item -ItemType Directory -Path $libs -Force | Out-Null
        foreach ($name in @('msvcrt.lib', 'msvcprt.lib', 'vcruntime.lib')) {
            New-Item -ItemType File -Path (Join-Path $libs $name) | Out-Null
        }
        & "$root\tools\ci\install_spectre_libraries.ps1" -InstallationPath $vs -ToolsetVersion 1.2.3
        Remove-Item -LiteralPath (Join-Path $libs 'vcruntime.lib')
        Assert-Rejected {
            & "$root\tools\ci\install_spectre_libraries.ps1" -InstallationPath $vs -ToolsetVersion 1.2.3
        } 'Matching Spectre libraries missing'
    }
    Write-Host 'Build helper tests passed.'
} finally {
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
