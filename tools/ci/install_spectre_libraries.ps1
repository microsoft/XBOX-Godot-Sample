#Requires -Version 7.0
[CmdletBinding()]
param(
    [string]$InstallationPath,
    [string]$VisualStudioVersion = '[17.0,19.0)',
    [string]$ToolsetVersion,
    [switch]$Install
)
$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'Spectre runtime installation requires Windows.' }
$installerRoot = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer'
if (-not $InstallationPath) {
    $vswhere = Join-Path $installerRoot 'vswhere.exe'
    $InstallationPath = & $vswhere -latest -products '*' -version $VisualStudioVersion `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -ne 0 -or -not $InstallationPath) {
        throw 'Could not locate the selected Visual Studio C++ installation.'
    }
}
if (-not $ToolsetVersion) {
    $ToolsetVersion = (Get-Content -LiteralPath (Join-Path $InstallationPath `
        'VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt') -Raw).Trim()
}
if ($ToolsetVersion -notmatch '^\d+\.\d+\.\d+$') { throw 'Invalid MSVC toolset version.' }
$toolset = Join-Path $InstallationPath "VC\Tools\MSVC\$ToolsetVersion"
function Get-MissingSpectreLibraries {
    foreach ($name in @('msvcrt.lib', 'msvcprt.lib', 'vcruntime.lib')) {
        $path = Join-Path $toolset "lib\spectre\x64\$name"
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { $path }
    }
}
$missing = @(Get-MissingSpectreLibraries)
if ($missing.Count -gt 0 -and $Install) {
    $installer = Join-Path $installerRoot 'vs_installer.exe'
    if (-not (Test-Path -LiteralPath $installer -PathType Leaf)) { throw 'Visual Studio installer missing.' }
    $component = 'Microsoft.VisualStudio.Component.VC.Runtimes.x86.x64.Spectre'
    $arguments = "modify --installPath `"$InstallationPath`" --add $component --downloadThenInstall --quiet --norestart"
    $process = Start-Process -FilePath $installer -ArgumentList $arguments -Wait -PassThru
    if ($process.ExitCode -eq 3010) { throw 'Spectre installation requires a restart.' }
    if ($process.ExitCode -ne 0) { throw "Spectre installation failed: $($process.ExitCode)." }
    $missing = @(Get-MissingSpectreLibraries)
}
if ($missing.Count -gt 0) {
    throw "Matching Spectre libraries missing: $($missing -join ', '). Install the component for toolset $ToolsetVersion."
}
Write-Host "Verified matching x64 Spectre runtimes: $toolset"
$global:LASTEXITCODE = 0
