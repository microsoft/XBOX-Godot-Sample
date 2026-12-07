#Requires -Version 7.0
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Test-AddonPackageEntries {
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][string]$Addon)
    $archive = [IO.Compression.ZipFile]::OpenRead($Path)
    try {
        foreach ($entry in $archive.Entries) {
            $name = $entry.FullName.Replace('\', '/')
            $expectedPrefix = "addons/$Addon/"
            if ($name.StartsWith('/') -or $name -match '(^|/)\.\.(/|$)|:' -or
                ($name -eq 'addons/' -and $entry.Name -ne '') -or
                ($name -ne 'addons/' -and -not $name.StartsWith($expectedPrefix, [StringComparison]::Ordinal))) {
                throw "Unexpected ZIP entry in ${Path}: $name"
            }
        }
    } finally { $archive.Dispose() }
}

function Test-AddonExportDlls {
    param(
        [Parameter(Mandatory)][string]$ProjectDirectory,
        [Parameter(Mandatory)][string]$ExportDirectory,
        [Parameter(Mandatory)][string[]]$Addons,
        [Parameter(Mandatory)][ValidateSet('Debug', 'Release')][string]$Configuration
    )
    $expected = @{}
    foreach ($addon in $Addons) {
        foreach ($dll in Get-ChildItem -LiteralPath (Join-Path $ProjectDirectory "addons\$addon\bin") -Filter *.dll) {
            if ($dll.Name -match '^godot_.*\.windows\.(debug|release)\.' -and
                $Matches[1] -ne $Configuration.ToLowerInvariant()) { continue }
            $hash = (Get-FileHash -LiteralPath $dll.FullName -Algorithm SHA256).Hash
            if ($expected.ContainsKey($dll.Name) -and $expected[$dll.Name] -ne $hash) {
                throw "Conflicting package dependency: $($dll.Name)"
            }
            $expected[$dll.Name] = $hash
        }
        if (-not $expected.ContainsKey("$addon.windows.$($Configuration.ToLowerInvariant()).x86_64.dll")) {
            throw "Package is missing the $Configuration extension DLL for $addon."
        }
    }
    foreach ($name in $expected.Keys) {
        $deployed = @(Get-ChildItem -LiteralPath $ExportDirectory -Recurse -File -Filter $name)
        if ($deployed.Count -eq 0) { throw "Export $Configuration omitted $name." }
        foreach ($dll in $deployed) {
            if ((Get-FileHash -LiteralPath $dll.FullName -Algorithm SHA256).Hash -ne $expected[$name]) {
                throw "Export $Configuration changed DLL bytes: $($dll.FullName)"
            }
        }
    }
    foreach ($dll in Get-ChildItem -LiteralPath $ExportDirectory -Recurse -File -Filter 'godot_*.dll') {
        if (-not $expected.ContainsKey($dll.Name)) {
            throw "Export $Configuration contains an unexpected addon DLL: $($dll.Name)"
        }
    }
    return @($expected.Keys | Sort-Object)
}

Export-ModuleMember -Function Test-AddonPackageEntries, Test-AddonExportDlls
