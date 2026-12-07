#Requires -Version 7.0
<#
.SYNOPSIS
    Check real unsigned or signed addon ZIPs with a supplied stock Windows Godot.
.DESCRIPTION
    Imports each ZIP into a new project, checks native loading, exports Debug and
    Release games, verifies deployed DLL bytes, and runs each exported game.
    No downloads, builds, signing, live-service tests, or machine configuration changes.
    Results and logs remain under a unique run directory, including on failure.
    This is developer-machine evidence, not proof of clean-machine prerequisites.
.PARAMETER ExportTemplatesDirectory
    Explicit directory for this engine version's windows_debug_x86_64.exe and
    windows_release_x86_64.exe. Required unless ImportOnly is set.
.PARAMETER ImportOnly
    Deliberately omit exported-game checks. The result records this reduced scope.
.EXAMPLE
    .\tools\test_addon_packages.ps1 -PackageDirectory .\build\dist -Version 1.0.0 `
        -GodotPath D:\approved\godot_console.exe `
        -ExportTemplatesDirectory D:\approved\templates\4.7.1.stable
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][ValidatePattern('^[0-9A-Za-z][0-9A-Za-z._-]*$')][string]$Version,
    [Parameter(Mandatory)][string]$GodotPath,
    [string]$ExportTemplatesDirectory,
    [string]$OutputDirectory,
    [ValidateSet('GDK', 'PlayFab', 'Combined', 'EditorTools')]
    [ValidateCount(1, 4)]
    [string[]]$Case = @('GDK', 'PlayFab', 'Combined', 'EditorTools'),
    [ValidateSet('Debug', 'Release')][ValidateCount(1, 2)][string[]]$Configuration = @('Debug', 'Release'),
    [ValidateRange(1, 1800)][int]$TimeoutSeconds = 120,
    [switch]$ImportOnly
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $IsWindows) { throw 'Real addon package checks require Windows.' }
$repoRoot = Split-Path $PSScriptRoot -Parent
Import-Module (Join-Path $PSScriptRoot 'ci\AddonPackageValidation.psm1') -Force
if (-not (Test-Path -LiteralPath $GodotPath -PathType Leaf)) {
    throw "-GodotPath must name an existing executable file: $GodotPath"
}
if (-not (Test-Path -LiteralPath $PackageDirectory -PathType Container)) {
    throw "-PackageDirectory must name an existing directory: $PackageDirectory"
}
$GodotPath = (Resolve-Path -LiteralPath $GodotPath).Path
$PackageDirectory = (Resolve-Path -LiteralPath $PackageDirectory).Path
$templates = @{}
if (-not $ImportOnly -and @($Case | Where-Object { $_ -ne 'EditorTools' }).Count -gt 0) {
    if (-not $ExportTemplatesDirectory) {
        throw '-ExportTemplatesDirectory is required; use -ImportOnly only for reduced checks.'
    }
    foreach ($config in $Configuration) {
        $path = Join-Path $ExportTemplatesDirectory "windows_$($config.ToLowerInvariant())_x86_64.exe"
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            throw "Required $config export template file is missing: $path"
        }
        $templates[$config] = (Resolve-Path -LiteralPath $path).Path
    }
}
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $repoRoot 'build\package-acceptance' }
$runRoot = Join-Path ([IO.Path]::GetFullPath($OutputDirectory)) ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $runRoot -Force | Out-Null
$results = [Collections.Generic.List[object]]::new()
$packages = @{
    godot_gdk = "godot-gdk-$Version-windows-x86_64.zip"
    godot_playfab = "godot-playfab-$Version-windows-x86_64.zip"
    godot_gdk_editortools = "godot-gdk-editortools-$Version.zip"
}
$caseAddons = @{
    GDK = @('godot_gdk')
    PlayFab = @('godot_playfab')
    Combined = @('godot_gdk', 'godot_playfab')
    EditorTools = @('godot_gdk_editortools')
}
$packageHashes = @{}

function Invoke-Engine([string]$Executable, [string[]]$Arguments, [string]$Directory, [string]$Label) {
    $info = [Diagnostics.ProcessStartInfo]::new()
    $info.FileName = $Executable
    $info.WorkingDirectory = $Directory
    $info.UseShellExecute = $false
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $info
    try {
        [void]$process.Start()
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        $timedOut = -not $process.WaitForExit($TimeoutSeconds * 1000)
        if ($timedOut) { $process.Kill($true); $process.WaitForExit() }
        $output = $stdout.GetAwaiter().GetResult()
        $errors = $stderr.GetAwaiter().GetResult()
        [IO.File]::WriteAllText((Join-Path $Directory "$Label.stdout.log"), $output)
        [IO.File]::WriteAllText((Join-Path $Directory "$Label.stderr.log"), $errors)
        if ($timedOut) { throw "$Label timed out after $TimeoutSeconds seconds." }
        if ($process.ExitCode -ne 0 -or "$output`n$errors" -match '(?m)^(SCRIPT ERROR:|ERROR:)') {
            throw "$Label failed (exit $($process.ExitCode)); see $Directory\$Label.*.log."
        }
        return $output
    } finally { $process.Dispose() }
}

function Expand-Package([string]$Addon, [string]$Destination) {
    $path = Join-Path $PackageDirectory $packages[$Addon]
    $packageHashes[$packages[$Addon]] = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
    Test-AddonPackageEntries -Path $path -Addon $Addon
    Expand-Archive -LiteralPath $path -DestinationPath $Destination -Force
    if (-not (Test-Path -LiteralPath (Join-Path $Destination "addons\$Addon\plugin.cfg"))) {
        throw "Package has no addons\$Addon\plugin.cfg."
    }
}

function Assert-LoadedExtensions([string]$Output, [string[]]$Extensions) {
    foreach ($extension in $Extensions) {
        if (-not $Output.Contains("[package-load] OK loaded: $extension")) {
            throw "Game did not confirm that $extension loaded."
        }
    }
}

$engineVersion = ''
$failure = ''
try {
    $engineVersion = (Invoke-Engine $GodotPath @('--version') $runRoot 'version').Trim()
    if ($engineVersion -notmatch '^4\.(\d+)\.' -or [int]$Matches[1] -lt 5) {
        throw "Expected a Godot 4.5+ version, received '$engineVersion'."
    }
    foreach ($config in $templates.Keys) {
        $templateVersion = (Invoke-Engine $templates[$config] @('--version') $runRoot "template-$config-version").Trim()
        if ($templateVersion -ne $engineVersion) {
            throw "$config template version '$templateVersion' differs from editor '$engineVersion'."
        }
    }
    foreach ($selectedCase in ($Case | Select-Object -Unique)) {
        $root = Join-Path $runRoot $selectedCase
        New-Item -ItemType Directory -Path $root | Out-Null
        try {
            foreach ($addon in $caseAddons[$selectedCase]) { Expand-Package $addon $root }
            $plugins = if ($selectedCase -eq 'EditorTools') {
                '[editor_plugins]' + "`n" + 'enabled=PackedStringArray("res://addons/godot_gdk_editortools/plugin.cfg")'
            } else { '' }
            [IO.File]::WriteAllText((Join-Path $root 'project.godot'), @"
config_version=5
[application]
config/name="Addon package acceptance"
run/main_scene="res://main.tscn"
[rendering]
renderer/rendering_method="gl_compatibility"
$plugins
"@)
            [IO.File]::WriteAllText((Join-Path $root 'main.tscn'), @'
[gd_scene load_steps=2 format=3]
[ext_resource type="Script" path="res://package_load_check.gd" id="1"]
[node name="Main" type="Node"]
script = ExtResource("1")
'@)
            Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'ci\addon_package_load_check.gd') `
                -Destination (Join-Path $root 'package_load_check.gd')
            try {
                [void](Invoke-Engine $GodotPath @('--headless', '--editor', '--path', $root, '--import', '--quit') $root 'fresh-import')
                $results.Add(@{ Case = $selectedCase; Step = 'fresh-import'; Status = 'passed' })
            } catch {
                $results.Add(@{ Case = $selectedCase; Step = 'fresh-import'; Status = 'failed'; Error = $_.Exception.Message })
                Write-Warning "$selectedCase first import failed: $($_.Exception.Message)"
            }
            if ($selectedCase -eq 'EditorTools') { continue }
            $extensions = @($caseAddons[$selectedCase] | ForEach-Object { "res://addons/$_/$_.gdextension" })
            $loadArguments = @('--headless', '--path', $root, '--') + $extensions
            $loadOutput = Invoke-Engine $GodotPath $loadArguments $root 'native-load'
            Assert-LoadedExtensions $loadOutput $extensions
            $results.Add(@{ Case = $selectedCase; Step = 'native-load'; Status = 'passed' })
            if ($ImportOnly) { continue }
            $debugTemplate = if ($templates.ContainsKey('Debug')) { $templates.Debug.Replace('\', '/') } else { '' }
            $releaseTemplate = if ($templates.ContainsKey('Release')) { $templates.Release.Replace('\', '/') } else { '' }
            [IO.File]::WriteAllText((Join-Path $root 'export_presets.cfg'), @"
[preset.0]
name="Windows Desktop"
platform="Windows Desktop"
runnable=true
export_filter="all_resources"
include_filter=""
exclude_filter="*.log"
export_path=""
[preset.0.options]
custom_template/debug="$debugTemplate"
custom_template/release="$releaseTemplate"
binary_format/architecture="x86_64"
codesign/enable=false
application/modify_resources=false
"@)
            foreach ($config in $Configuration) {
                try {
                    $export = Join-Path $runRoot "$selectedCase-$config"
                    New-Item -ItemType Directory -Path $export | Out-Null
                    $executable = Join-Path $export 'package-test.exe'
                    [void](Invoke-Engine $GodotPath @('--headless', '--path', $root, "--export-$($config.ToLowerInvariant())", 'Windows Desktop', $executable) $root "export-$config")
                    $verifiedDlls = @(Test-AddonExportDlls -ProjectDirectory $root -ExportDirectory $export `
                        -Addons $caseAddons[$selectedCase] -Configuration $config)
                    $exportedOutput = Invoke-Engine $executable (@('--headless', '--') + $extensions) $export 'exported-load'
                    Assert-LoadedExtensions $exportedOutput $extensions
                    $results.Add(@{ Case = $selectedCase; Step = "export-$config"; Status = 'passed'; VerifiedDlls = $verifiedDlls })
                } catch {
                    $results.Add(@{ Case = $selectedCase; Step = "export-$config"; Status = 'failed'; Error = $_.Exception.Message })
                    Write-Warning "$selectedCase $config failed: $($_.Exception.Message)"
                }
            }
        } catch {
            $results.Add(@{ Case = $selectedCase; Step = 'acceptance'; Status = 'failed'; Error = $_.Exception.Message })
            Write-Warning "$selectedCase failed: $($_.Exception.Message)"
        }
    }
} catch { $failure = $_.Exception.Message; Write-Warning $failure }
$failed = $failure -ne '' -or @($results | Where-Object { $_.Status -eq 'failed' }).Count -gt 0
$templateHashes = @{}
foreach ($config in $templates.Keys) {
    $templateHashes[$config] = @{ Path = $templates[$config]; Sha256 = (Get-FileHash -LiteralPath $templates[$config] -Algorithm SHA256).Hash }
}
$summary = [ordered]@{
    Status = if ($failed) { 'failed' } else { 'passed' }
    Version = $Version
    GodotVersion = $engineVersion
    GodotPath = $GodotPath
    GodotSha256 = (Get-FileHash -LiteralPath $GodotPath -Algorithm SHA256).Hash
    ImportOnly = $ImportOnly.IsPresent
    CleanMachineVerified = $false
    SigningVerified = $false
    PackageSha256 = $packageHashes
    ExportTemplates = $templateHashes
    Results = @($results.ToArray())
    Error = $failure
}
$summary | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $runRoot 'summary.json')
Write-Host "Package acceptance $($summary.Status): $runRoot\summary.json"
if ($failed) { exit 1 }
