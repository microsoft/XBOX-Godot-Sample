#Requires -Version 7.0
param([Parameter(Mandatory)][string]$Root)
$ErrorActionPreference = 'Stop'
$rootPath = [IO.Path]::GetFullPath($Root).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
$records = @(Get-Content -LiteralPath (Join-Path $Root 'SHA256SUMS.txt'))
if ($records.Count -eq 0) { throw 'Package checksum manifest is empty.' }
$seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($record in $records) {
    if ($record -notmatch '^([0-9a-f]{64})  (.+)$') { throw 'Invalid checksum record.' }
    $expected = $Matches[1]
    $relative = $Matches[2]
    $file = [IO.Path]::GetFullPath((Join-Path $Root $relative))
    if ([IO.Path]::IsPathRooted($relative) -or
        -not $file.StartsWith($rootPath, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Checksum path outside package: $relative"
    }
    if (-not $seen.Add($file)) { throw "Duplicate checksum path: $relative" }
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant() -ne $expected) {
        throw "Package checksum mismatch: $relative"
    }
}
Write-Host 'Package checksums verified. A checksum manifest does not authenticate its source.'
