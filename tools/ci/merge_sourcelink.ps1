#Requires -Version 7.0
param(
    [Parameter(Mandatory)][string]$Producer,
    [Parameter(Mandatory)][string]$Consumer,
    [Parameter(Mandatory)][string]$Destination
)
$ErrorActionPreference = 'Stop'
$documents = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
foreach ($path in @($Producer, $Consumer)) {
    $map = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json -AsHashtable
    if (-not $map.documents -or $map.documents -isnot [Collections.IDictionary]) {
        throw "SourceLink documents missing: $path"
    }
    foreach ($key in $map.documents.Keys) {
        $value = $map.documents[$key]
        $url = $null
        if ($value -isnot [string] -or
            -not [Uri]::TryCreate($value, [UriKind]::Absolute, [ref]$url) -or
            $url.Scheme -ne 'https' -or -not $url.Host) {
            throw "Invalid SourceLink URL for $key"
        }
        if ($documents.ContainsKey($key) -and $documents[$key] -cne $value) {
            throw "Conflicting SourceLink mapping: $key"
        }
        $documents[$key] = $value
    }
}
@{ documents = $documents } | ConvertTo-Json -Depth 4 |
    Set-Content -LiteralPath $Destination -Encoding utf8
