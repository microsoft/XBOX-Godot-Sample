#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
Import-Module (Join-Path $repoRoot 'tools\ci\AddonPackageValidation.psm1') -Force
$fixture = Join-Path $repoRoot "build\export-contract-$([guid]::NewGuid().ToString('N'))"
$project = Join-Path $fixture 'project'
$export = Join-Path $fixture 'export'

function Write-Fixture([string]$Path, [string]$Content) {
    New-Item -ItemType Directory -Force -Path (Split-Path $Path -Parent) | Out-Null
    [IO.File]::WriteAllText($Path, $Content)
}
function Assert-Failure([scriptblock]$Action, [string]$Pattern) {
    $message = ''
    try { & $Action } catch { $message = $_.Exception.Message }
    if ($message -notmatch $Pattern) { throw "Expected '$Pattern', received '$message'." }
}
function Test-Export([string]$Configuration = 'Debug') {
    Test-AddonExportDlls -ProjectDirectory $project -ExportDirectory $export `
        -Addons @('godot_gdk', 'godot_playfab') -Configuration $Configuration
}
try {
    New-Item -ItemType Directory -Path $export -Force | Out-Null
    if ($IsWindows) {
        $runner = Join-Path $repoRoot 'tools\test_addon_packages.ps1'
        Assert-Failure {
            & $runner -PackageDirectory $fixture -Version test -GodotPath $fixture -ImportOnly
        } 'existing executable file'
        $pwsh = (Get-Command pwsh -ErrorAction Stop).Source
        Assert-Failure {
            & $runner -PackageDirectory (Join-Path $fixture 'absent') -Version test -GodotPath $pwsh -ImportOnly
        } 'existing directory'
        Assert-Failure {
            & $runner -PackageDirectory $fixture -Version test -GodotPath $pwsh -ExportTemplatesDirectory $fixture
        } 'template file is missing'
    }
    foreach ($addon in @('godot_gdk', 'godot_playfab')) {
        foreach ($config in @('debug', 'release')) {
            Write-Fixture (Join-Path $project "addons\$addon\bin\$addon.windows.$config.x86_64.dll") "$addon $config"
        }
        Write-Fixture (Join-Path $project "addons\$addon\bin\XCurl.dll") 'shared vendor bytes'
        Copy-Item -LiteralPath (Join-Path $project "addons\$addon\bin\$addon.windows.debug.x86_64.dll") -Destination $export
    }
    $vendor = Join-Path $export 'XCurl.dll'
    Write-Fixture $vendor 'shared vendor bytes'
    $verified = @(Test-Export)
    if ($verified.Count -ne 3) { throw 'Expected both Debug extensions and one shared vendor DLL.' }
    $wrongConfig = Join-Path $export 'godot_gdk.windows.release.x86_64.dll'
    Write-Fixture $wrongConfig 'unexpected Release extension'
    Assert-Failure { Test-Export } 'unexpected addon DLL'
    Remove-Item -LiteralPath $wrongConfig
    Assert-Failure { Test-Export 'Release' } 'omitted'
    Remove-Item -LiteralPath $vendor
    Assert-Failure { Test-Export } 'omitted XCurl'
    Write-Fixture $vendor 'mutated bytes'
    Assert-Failure { Test-Export } 'changed DLL bytes'
    Write-Fixture $vendor 'shared vendor bytes'
    Write-Fixture (Join-Path $export 'duplicate\XCurl.dll') 'conflicting deployed copy'
    Assert-Failure { Test-Export } 'changed DLL bytes'
    Remove-Item -LiteralPath (Join-Path $export 'duplicate\XCurl.dll')
    $playfabVendor = Join-Path $project 'addons\godot_playfab\bin\XCurl.dll'
    Write-Fixture $playfabVendor 'different SDK'
    Assert-Failure { Test-Export } 'Conflicting package dependency'
    Write-Fixture $playfabVendor 'shared vendor bytes'
    Remove-Item -LiteralPath (Join-Path $project 'addons\godot_gdk\bin\godot_gdk.windows.debug.x86_64.dll')
    Assert-Failure { Test-Export } 'missing the Debug extension'

    foreach ($entryName in @('addons/', 'addons/godot_gdk/plugin.cfg', '../escaped.dll',
        '.godot/extension_list.cfg', 'Addons/godot_playfab/plugin.cfg',
        'addons/godot_playfab/plugin.cfg', 'C:/absolute.dll', '/absolute.dll')) {
        $zip = Join-Path $fixture "$([guid]::NewGuid().ToString('N')).zip"
        $archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
        try { [void]$archive.CreateEntry($entryName) } finally { $archive.Dispose() }
        if ($entryName -in @('addons/', 'addons/godot_gdk/plugin.cfg')) {
            Test-AddonPackageEntries -Path $zip -Addon godot_gdk
        } else {
            Assert-Failure { Test-AddonPackageEntries -Path $zip -Addon godot_gdk } 'Unexpected ZIP entry'
        }
    }
    Write-Host 'PASS: missing, changed, conflicting and wrong-configuration export DLLs fail; ZIP traversal and cross-addon payloads fail.'
} finally {
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
