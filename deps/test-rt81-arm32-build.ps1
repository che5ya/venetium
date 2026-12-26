$ErrorActionPreference = 'Stop'

function Invoke-Native([scriptblock] $Command) {
    & $Command
    if ($LASTEXITCODE -ne 0) { throw "Exit ${LASTEXITCODE}: $Command" }
}

function Assert-FileHash([string] $Path, [string] $Expected) {
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash -ne $Expected) {
        throw "Unexpected SHA-256 for $Path"
    }
}

$src = $env:CHROMIUM_SRC
$repo = $env:GITHUB_WORKSPACE
$root = Join-Path $env:RUNNER_TEMP 'c'
$overlay = Join-Path $root 'overlay'
$llvmName = 'rt2.4-23.1.1-rt2.4-arm32-win'
$rustName = 'rustc-rt2.4-1.100.0-nightly-win64'
$llvm = Join-Path $root $llvmName
$rust = Join-Path $root $rustName
$bindgen = Join-Path $root 'bindgen'
$release = 'https://github.com/hamed7ir/llvm-rt1/releases/download/rt2.4-23.1.1'

New-Item -ItemType Directory -Path $overlay, $bindgen | Out-Null
Invoke-Native { tar -xf "$repo/deps/rt81-ci-overlay.tar.gz" -C $overlay }
foreach ($entry in (Import-Csv -LiteralPath "$overlay/repositories.csv")) {
    $directory = Join-Path $src $entry.directory
    $patch = Join-Path $overlay $entry.patch
    $revision = Invoke-Native { git -C $directory rev-parse HEAD }
    if ($revision -ne $entry.revision) { throw "Unexpected revision under $directory" }
    Invoke-Native { git -C $directory apply --whitespace=nowarn --check $patch }
    Invoke-Native { git -C $directory apply --whitespace=nowarn $patch }
}
Invoke-Native { git -C $src diff --exit-code HEAD -- chrome/browser/os_crypt components/os_crypt crypto }
foreach ($entry in (Import-Csv -LiteralPath "$overlay/inputs.csv")) {
    $inputPath = Join-Path "$overlay/files" $entry.file
    $destination = Join-Path $src $entry.file
    Assert-FileHash $inputPath $entry.sha256
    New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
    Copy-Item -LiteralPath $inputPath -Destination $destination
}

$hashes = @{
    $llvmName = '842b017095eb7790d1674a7870b02ee68799ae27e4b99bd4cf6f22c7f9d8f437'
    $rustName = '10a1a4d85ffc560af85f0e550b1023ea92f7b806163a1c3ca2adae1837e7a515'
}
foreach ($name in @($llvmName, $rustName)) {
    $archive = Join-Path $root "$name.tar.gz"
    Invoke-WebRequest -Uri "$release/$name.tar.gz" -OutFile $archive
    Assert-FileHash $archive $hashes[$name]
    Invoke-Native { tar -xf $archive -C $root }
}
Invoke-Native { gh run download 51886504469 --repo $env:GITHUB_REPOSITORY --name rt81-windows-bindgen --dir $bindgen }
Remove-Item Env:GH_TOKEN
Assert-FileHash "$bindgen/bin/bindgen.exe" 'c962b504c37c9d031bdc5acc4e902486be221e06ed8c58b01d9b0f5868384f43'
$rustfmt = Invoke-Native { rustup which --toolchain stable rustfmt }
$rustfmtBin = Split-Path -Parent $rustfmt
Copy-Item -LiteralPath $rustfmt -Destination "$bindgen/bin/rustfmt.exe"
Get-ChildItem -LiteralPath $rustfmtBin -Filter '*.dll' -File | ForEach-Object {
    if ($_.Name -ne 'libclang.dll') {
        Copy-Item -LiteralPath $_.FullName -Destination "$bindgen/bin"
    }
}
Assert-FileHash "$bindgen/bin/libclang.dll" (Get-FileHash "$llvm/bin/libclang.dll").Hash
$formatProbe = Join-Path $root 'rustfmt-probe.rs'
'pub fn probe() {}' | Set-Content -LiteralPath $formatProbe -Encoding utf8
Invoke-Native { & "$bindgen/bin/rustfmt.exe" --version }
Invoke-Native { & "$bindgen/bin/rustfmt.exe" $formatProbe '--config=normalize_doc_attributes=true' }

$sdk = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10'
foreach ($required in @('Include/10.0.26100.0/um/mfmediaengine.h', 'Lib/10.0.19041.0/um/arm/mfuuid.lib')) {
    if (-not (Test-Path -LiteralPath (Join-Path $sdk $required))) { throw "Windows SDK is missing $required" }
}

Set-Location -LiteralPath $src
$out = 'out/arm-rt81'
New-Item -ItemType Directory -Path $out | Out-Null
$argsText = Get-Content -LiteralPath "$repo/args/out-arm-rt21.gn" -Raw
$overrides = @{
    clang_base_path = $llvm
    rust_sysroot_absolute = $rust
    rust_bindgen_root = $bindgen
    venetium_release_tag = ''
}
foreach ($option in $overrides.Keys) {
    $pattern = "(?m)^$option\s*=.*$"
    if ([regex]::Matches($argsText, $pattern).Count -ne 1) { throw "Unexpected GN argument $option" }
    $value = $overrides[$option].Replace('\', '/') | ConvertTo-Json -Compress
    $argsText = $argsText -replace $pattern, "$option = $value"
}
Set-Content -LiteralPath "$out/args.gn" -Encoding utf8 -Value $argsText
Invoke-Native { gn gen $out }

$sources = @('media_foundation_cdm', 'media_foundation_cdm_factory', 'media_foundation_cdm_session')
$objects = foreach ($name in $sources) { "obj/media/cdm/cdm/$name.obj" }
Invoke-Native { autoninja -C $out @objects }
foreach ($object in $objects) {
    $headers = Invoke-Native { & "$llvm/bin/llvm-readobj.exe" --file-headers "$out/$object" }
    if (($headers -join "`n") -notmatch 'Machine: IMAGE_FILE_MACHINE_ARMNT') {
        throw "Expected Thumb-2 object $object"
    }
    "Verified Windows ARM32 object $object"
}
