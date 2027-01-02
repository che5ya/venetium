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
$assemblyPatch = Join-Path $repo 'deps/rt81-assemble-without-sccache.patch'
Invoke-Native { git -C $src apply --whitespace=error $assemblyPatch }
$eigenPatch = Join-Path $repo 'deps/rt81-eigen-arm32-intrinsics.patch'
Invoke-Native { git -C "$src/third_party/eigen3/src" apply --whitespace=error $eigenPatch }
$ndfapiPatch = Join-Path $repo 'deps/rt81-ndfapi-sdk-compat.patch'
Invoke-Native { git -C $src apply --whitespace=error $ndfapiPatch }

$nativeMsePatch = Join-Path $repo 'patches/experimental/rt81-playready-native-mse.patch'
Invoke-Native { git -C $src apply --whitespace=error $nativeMsePatch }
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
# Build the pinned host bindgen with the compiler that will use its output.
# The previous CI artifact had a short retention period.
$bindgenSource = Join-Path $root 'bindgen-src'
$bindgenRevision = 'd874de8d646d9b8a3e7ba2db2bcd52f2fba8f1f5'
Invoke-Native { git init $bindgenSource }
Invoke-Native { git -C $bindgenSource fetch --quiet --depth=1 https://github.com/rust-lang/rust-bindgen.git $bindgenRevision }
Invoke-Native { git -C $bindgenSource checkout --quiet --detach FETCH_HEAD }
$env:RUSTC = Join-Path $rust 'bin/rustc.exe'
$env:LIBCLANG_PATH = Join-Path $llvm 'bin'
Push-Location -LiteralPath $bindgenSource
try {
    Invoke-Native { cargo build --release --locked --package bindgen-cli --target x86_64-pc-windows-msvc }
} finally {
    Pop-Location
    Remove-Item Env:RUSTC
    Remove-Item Env:LIBCLANG_PATH
}
New-Item -ItemType Directory -Path "$bindgen/bin" | Out-Null
Copy-Item -LiteralPath "$bindgenSource/target/x86_64-pc-windows-msvc/release/bindgen.exe" -Destination "$bindgen/bin"
Copy-Item -LiteralPath "$llvm/bin/libclang.dll" -Destination "$bindgen/bin"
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

# ANGLE copies its compiler from the SDK's redist directory. The hosted
# SDK omits ARM32, so use the build input from Venetium's Windows RT release.
$armCompiler = Join-Path $sdk 'Redist/D3D/arm/d3dcompiler_47.dll'
$armCompilerHash = '0b382d5c6c6a58bb87461cdc4527e73602c006ac17092014f1f78c8df76b5f7b'
if (-not (Test-Path -LiteralPath $armCompiler)) {
    $portableRelease = 'https://github.com/hamed7ir/venetium/releases/download/v1.4/venetium-150.0.7871.226-win8-8.1-arm32-thumb2.zip'
    $compressed = Join-Path $root 'd3dcompiler_47.deflate'
    $staged = Join-Path $root 'd3dcompiler_47.dll'
    # Request only the pinned DLL entry's compressed data from the ZIP.
    Invoke-Native {
        curl.exe --fail --silent --show-error --location --retry 2 --max-filesize 1449693 `
            --range 121196599-122646291 --output $compressed $portableRelease
    }
    Assert-FileHash $compressed 'b905900abad9655e423134b10069e7729f60b951a81dd3babfb162a7d857ff12'
    $source = [IO.MemoryStream]::new([IO.File]::ReadAllBytes($compressed))
    $inflate = [IO.Compression.DeflateStream]::new($source, [IO.Compression.CompressionMode]::Decompress)
    $payload = [IO.MemoryStream]::new()
    try {
        $inflate.CopyTo($payload)
        [IO.File]::WriteAllBytes($staged, $payload.ToArray())
    } finally {
        $inflate.Dispose()
        $payload.Dispose()
    }
    Assert-FileHash $staged $armCompilerHash
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $armCompiler) | Out-Null
    Copy-Item -LiteralPath $staged -Destination $armCompiler
}
Assert-FileHash $armCompiler $armCompilerHash

Set-Location -LiteralPath $src
# Chromium's default sync skips the V8 builtins profiles. The Thumb-2 recipe
# uses the x86 Windows profile even with Chrome PGO set to phase zero.
$profileUrl = 'https://storage.googleapis.com/chromium-v8-builtins-pgo/by-version/15.0.245.28'
$profileMetadata = Invoke-RestMethod -Uri "$profileUrl/meta.json"
$v8Revision = Invoke-Native { git -C "$src/v8" rev-parse HEAD }
if ($profileMetadata.revision -ne $v8Revision) {
    throw "The V8 builtins profiles do not match revision $v8Revision"
}
$profileHashes = @{
    'x86-rl.profile' = 'ed2d729d157c7392f89208cb286c1320447318c5a6744f80977596cfff07d4be'
    'x64-rl.profile' = 'cacf156761b098b950e723edd8cef7e6e3a0c66ee6971f02c9292558d7f49402'
}
foreach ($name in $profileHashes.Keys) {
    $destination = Join-Path "$src/v8/tools/builtins-pgo/profiles" $name
    Invoke-WebRequest -Uri "$profileUrl/$name" -OutFile $destination
    Assert-FileHash $destination $profileHashes[$name]
}
$out = 'out/arm-rt81'
New-Item -ItemType Directory -Path $out | Out-Null
$argsText = Get-Content -LiteralPath "$repo/args/out-arm-rt21.gn" -Raw
$overrides = @{
    clang_base_path = $llvm
    rust_sysroot_absolute = $rust
    rust_bindgen_root = $bindgen
    venetium_release_tag = ''
}
# The line tables are only used by PDBs and are not part of the portable ZIP.
$argsText = $argsText -replace '(?m)^symbol_level\s*=.*$', 'symbol_level = 0'
$argsText += "`ncc_wrapper = `"sccache`"`n"
foreach ($option in $overrides.Keys) {
    $pattern = "(?m)^$option\s*=.*$"
    if ([regex]::Matches($argsText, $pattern).Count -ne 1) { throw "Unexpected GN argument $option" }
    $value = $overrides[$option].Replace('\', '/') | ConvertTo-Json -Compress
    $argsText = $argsText -replace $pattern, "$option = $value"
}
Set-Content -LiteralPath "$out/args.gn" -Encoding utf8 -Value $argsText
Invoke-Native { gn gen $out }
"CHROMIUM_OUT=$out" >> $env:GITHUB_ENV
"VENETIUM_LLVM_READOBJ=$llvm/bin/llvm-readobj.exe" >> $env:GITHUB_ENV
