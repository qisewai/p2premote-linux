param(
    [string]$Xmake,
    [string]$Perl,
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'out/minirtc'),
    [string]$DependenciesDirectory = (Join-Path $PSScriptRoot 'out/deps'),
    [string]$ProbeDirectory,
    [string]$ProbeOutputDirectory
)

$ErrorActionPreference = 'Stop'
$deps = (New-Item -ItemType Directory -Force -Path $DependenciesDirectory).FullName
$output = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName
if (!$Xmake) {
    $portable = Join-Path $deps 'xmake-3.1.1/xmake/xmake.exe'
    $Xmake = if (Test-Path -LiteralPath $portable) { $portable } else { (Get-Command xmake.exe).Source }
}
$Xmake = (Resolve-Path -LiteralPath $Xmake).Path
$probe = if ($ProbeDirectory) { (Resolve-Path -LiteralPath $ProbeDirectory).Path }
$probeOutput = if ($probe) {
    if (!$ProbeOutputDirectory) { $ProbeOutputDirectory = Join-Path $output 'probe' }
    (New-Item -ItemType Directory -Force -Path $ProbeOutputDirectory).FullName
}

$nvencDir = Join-Path $deps 'nv-codec-headers-12.2.72.0'
$nvencHeader = Join-Path $nvencDir 'nvEncodeAPI.h'
$nvencHash = '4677A397E3EC5300A6B38BF49CBA42BB63A922AB26F24BC63A05ED08857CBA16'
if (!(Test-Path -LiteralPath $nvencHeader)) {
    [void](New-Item -ItemType Directory -Force -Path $nvencDir)
    $url = 'https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/n12.2.72.0/include/ffnvcodec/nvEncodeAPI.h'
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile "$nvencHeader.download"
    if ((Get-FileHash -LiteralPath "$nvencHeader.download").Hash -ne $nvencHash) {
        throw 'The downloaded NVENC header does not match the pinned SHA-256.'
    }
    Move-Item -LiteralPath "$nvencHeader.download" -Destination $nvencHeader
}
if ((Get-FileHash -LiteralPath $nvencHeader).Hash -ne $nvencHash) {
    throw "Unexpected content in $nvencHeader. Remove the cached header and rebuild."
}

. (Join-Path $PSScriptRoot 'build-support/PrepareWindowsEncoderSdks.ps1')

$settings = @{
    P2PREMOTE_MINIRTC_DEPS = $deps
    P2PREMOTE_MINIRTC_BUILD_OUTPUT = $output
    P2PREMOTE_MINIRTC_PROBE_DIR = $probe
    P2PREMOTE_MINIRTC_PROBE_OUTPUT = $probeOutput
}
if ($Perl) {
    $perlDir = Split-Path -Parent (Resolve-Path -LiteralPath $Perl).Path
    $settings.PATH = "$perlDir;$env:PATH"
    $settings.P2PREMOTE_MINIRTC_SYSTEM_PERL = '1'
}
$previous = @{}
Push-Location -LiteralPath $PSScriptRoot
try {
    foreach ($name in $settings.Keys) {
        $previous[$name] = [Environment]::GetEnvironmentVariable($name)
        [Environment]::SetEnvironmentVariable($name, $settings[$name])
    }
    & $Xmake f -p windows -a x64 -m release --USE_CUDA=false -y
    if ($LASTEXITCODE) { throw "MiniRTC configuration failed with exit code $LASTEXITCODE." }
    & $Xmake b -y p2premote_minirtc
    if ($LASTEXITCODE) { throw "MiniRTC build failed with exit code $LASTEXITCODE." }
    if ($probe) {
        & $Xmake b -y p2premote_minirtc_probe
        if ($LASTEXITCODE) { throw "MiniRTC probe build failed with exit code $LASTEXITCODE." }
        Get-Item -LiteralPath (Join-Path $probeOutput 'p2premote_minirtc_probe.exe')
    }
} finally {
    foreach ($name in $previous.Keys) { [Environment]::SetEnvironmentVariable($name, $previous[$name]) }
    Pop-Location
}

Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'src/api/minirtc.h') -Destination $output
foreach ($name in 'managed_api.h', 'dxgi_nv12_frame.h') {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "include/$name") -Destination $output
}
$licenses = (New-Item -ItemType Directory -Force -Path (Join-Path $output 'licenses')).FullName
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'LICENSE') -Destination (Join-Path $licenses 'minirtc-lgpl-3.0.txt')
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'THIRD_PARTY_NOTICES.md') -Destination (Join-Path $licenses 'minirtc-third-party.md')
Copy-Item -LiteralPath (Join-Path $amfSource 'LICENSE.txt') -Destination (Join-Path $licenses 'amd-amf.txt')
Copy-Item -LiteralPath (Join-Path $vplSource 'LICENSE') -Destination (Join-Path $licenses 'intel-libvpl.txt')
Copy-Item -LiteralPath (Join-Path $vplSource 'third-party-programs.txt') -Destination (Join-Path $licenses 'intel-libvpl-third-party.txt')
Get-Item -LiteralPath (Join-Path $output 'p2premote_minirtc.dll')
