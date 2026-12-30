param(
    [Parameter(Mandatory)]
    [ValidateSet('Install', 'Activate', 'Snapshot')]
    [string] $Phase
)

$ErrorActionPreference = 'Stop'
$live = Join-Path $env:RUNNER_TEMP 'rt81-sccache-live'
$snapshot = Join-Path $env:RUNNER_TEMP 'rt81-sccache'

if ($Phase -eq 'Install') {
    "SCCACHE_DIR=$live" >> $env:GITHUB_ENV
    'SCCACHE_CACHE_SIZE=6G' >> $env:GITHUB_ENV
    $name = 'sccache-v0.23.0-x86_64-pc-windows-msvc'
    $zip = Join-Path $env:RUNNER_TEMP "$name.zip"
    Invoke-WebRequest -Uri "https://github.com/mozilla/sccache/releases/download/v0.23.0/$name.zip" -OutFile $zip
    $expected = '7c206a459043cedd80071427ab405001db4dc839fef9eb39989f24246d3d201e'
    if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $expected) {
        throw 'Unexpected sccache SHA-256'
    }
    Expand-Archive -LiteralPath $zip -DestinationPath $env:RUNNER_TEMP
    (Join-Path $env:RUNNER_TEMP $name) >> $env:GITHUB_PATH
    return
}

if ($Phase -eq 'Activate') {
    if (Test-Path -LiteralPath $snapshot -PathType Container) {
        if (Test-Path -LiteralPath $live) { throw 'The live compiler cache already exists' }
        Move-Item -LiteralPath $snapshot -Destination $live
    }
    return
}

# The shutdown response includes statistics before the daemon exits.
$servers = @(Get-Process -Name sccache -ErrorAction SilentlyContinue)
if ($servers.Count -gt 0) {
    sccache --stop-server
    if ($LASTEXITCODE -ne 0) { throw 'Could not shut down sccache' }
    Wait-Process -InputObject $servers -Timeout 90
}

if (!(Test-Path -LiteralPath $live -PathType Container) -or
    !(Get-ChildItem -LiteralPath $live -File -Force -Recurse | Select-Object -First 1)) {
    Write-Output 'No compiler cache entries available to save'
    return
}
if (Test-Path -LiteralPath $snapshot) { throw 'The compiler cache snapshot already exists' }

# Archive a separate tree. The snapshot path also matches existing Actions
# caches so the new workflow can reuse the last successfully saved cache.
robocopy.exe $live $snapshot /E /COPY:DAT /DCOPY:DA /XJ /R:3 /W:1 /NP /NFL /NDL /NJH /NJS
if ($LASTEXITCODE -ge 8) { throw "Compiler cache snapshot failed with robocopy exit $LASTEXITCODE" }
# Robocopy uses nonzero exit codes for successful copies.
$global:LASTEXITCODE = 0
'available=true' >> $env:GITHUB_OUTPUT
Write-Output 'Created the compiler cache snapshot'
