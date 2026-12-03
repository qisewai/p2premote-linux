# Build the Intel dispatcher locally; AMD's runtime is supplied by its driver.
$encoderSdkDir = Join-Path $deps 'encoder-sdk'
[void](New-Item -ItemType Directory -Force -Path $encoderSdkDir)

function Get-EncoderSdkArchive([string]$name, [string]$url, [string]$hash) {
    $archive = Join-Path $encoderSdkDir $name
    if (!(Test-Path -LiteralPath $archive)) {
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile "$archive.download"
        if ((Get-FileHash -LiteralPath "$archive.download").Hash -ne $hash) {
            throw "The downloaded $name does not match the pinned SHA-256."
        }
        Move-Item -LiteralPath "$archive.download" -Destination $archive
    }
    if ((Get-FileHash -LiteralPath $archive).Hash -ne $hash) {
        throw "The cached $name does not match the pinned SHA-256."
    }
    return $archive
}

$amf = @{
    name = 'AMF-v1.4.33.tar.gz'
    url = 'https://codeload.github.com/GPUOpen-LibrariesAndSDKs/AMF/tar.gz/refs/tags/v1.4.33'
    hash = '86B39D5BD4652338BF7B4E48EFEC58472BB57A985250BC149E7908534A915C8E'
}
$amfArchive = Get-EncoderSdkArchive @amf
$amfSource = Join-Path $encoderSdkDir 'AMF-1.4.33'
if (!(Test-Path -LiteralPath (Join-Path $amfSource 'amf/public/include/components/VideoEncoderVCE.h'))) {
    tar.exe -xf $amfArchive -C $encoderSdkDir -- 'AMF-1.4.33/amf/public/include' 'AMF-1.4.33/LICENSE.txt'
    if ($LASTEXITCODE) { throw 'Cannot extract the AMD AMF headers.' }
}

$vpl = @{
    name = 'libvpl-v2.14.0.tar.gz'
    url = 'https://codeload.github.com/intel/libvpl/tar.gz/refs/tags/v2.14.0'
    hash = '7C6BFF1C1708D910032C2E6C44998FFFF3F5FDBF06B00972BC48BF2DD9E5AC06'
}
$vplArchive = Get-EncoderSdkArchive @vpl
$vplSource = Join-Path $encoderSdkDir 'libvpl-2.14.0'
$vplBuild = Join-Path $encoderSdkDir 'libvpl-build-static'
$vplPatch = Join-Path $PSScriptRoot 'IntelVplDriverStore.patch'
$patchHash = (Get-FileHash -LiteralPath $vplPatch).Hash
$patchStamp = Join-Path $vplSource '.p2premote-driver-store'
if (!(Test-Path -LiteralPath $patchStamp) -or (Get-Content -Raw -LiteralPath $patchStamp).Trim() -ne $patchHash) {
    tar.exe -xf $vplArchive -C $encoderSdkDir
    if ($LASTEXITCODE) { throw 'Cannot extract the Intel oneVPL SDK.' }
    git -C $vplSource init --quiet
    if ($LASTEXITCODE) { throw 'Cannot initialize the generated Intel SDK work directory.' }
    git -C $vplSource apply $vplPatch
    if ($LASTEXITCODE) { throw 'Cannot apply the Intel driver search adaptation.' }
    Set-Content -LiteralPath $patchStamp -Value $patchHash -Encoding ASCII
}

$sdkCMake = (Get-Command cmake.exe -ErrorAction SilentlyContinue).Source
if (!$sdkCMake) {
    $programFiles86 = [Environment]::GetEnvironmentVariable('ProgramFiles(x86)')
    $vswhere = Join-Path $programFiles86 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $sdkCMake = & $vswhere -latest -products '*' -find '**\CMake\bin\cmake.exe' | Select-Object -First 1
    }
}
if (!$sdkCMake) { throw 'CMake is required to build the Intel oneVPL dispatcher.' }
$vplOptions = @(
    '-DBUILD_SHARED_LIBS=OFF', '-DBUILD_TESTS=OFF', '-DBUILD_EXPERIMENTAL=OFF',
    '-DINSTALL_DEV=OFF', '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW', '-DUSE_MSVC_STATIC_RUNTIME=ON'
)
& $sdkCMake -S $vplSource -B $vplBuild -G 'Visual Studio 17 2022' -A x64 @vplOptions
if ($LASTEXITCODE) { throw 'Cannot configure the Intel oneVPL dispatcher.' }
& $sdkCMake --build $vplBuild --config Release --target VPL --parallel 4
if ($LASTEXITCODE) { throw 'Cannot build the Intel oneVPL dispatcher.' }
