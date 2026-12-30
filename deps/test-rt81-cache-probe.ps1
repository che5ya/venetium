param(
    [Parameter(Mandatory)]
    [ValidateSet('hit', 'miss')]
    [string] $Expected
)

$ErrorActionPreference = 'Stop'
$clang = (Get-Command clang-cl.exe -ErrorAction Stop).Source
$probe = Join-Path $env:RUNNER_TEMP 'rt81-cache-probe'
New-Item -ItemType Directory -Path $probe | Out-Null
Set-Location -LiteralPath $probe
'int cache_probe(int n) { return n * 11; }' | Set-Content -LiteralPath probe.c -Encoding ascii
sccache $clang /nologo /c /O2 /Foprobe.obj probe.c
if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath probe.obj)) {
    throw 'The compile probe failed'
}
$stats = sccache --show-stats
if ($LASTEXITCODE -ne 0) { throw 'Could not read sccache stats' }
$stats
$counter = if ($Expected -eq 'hit') { 'Cache hits' } else { 'Cache misses' }
if (!($stats -match "^$counter\s+1$")) { throw "Expected one compiler cache $Expected" }
