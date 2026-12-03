param([string]$Xmake, [string]$Perl)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
& (Join-Path $root 'third_party/minirtc/Build-Windows.ps1') @PSBoundParameters `
    -DependenciesDirectory (Join-Path $root 'out/minirtc-deps') `
    -OutputDirectory (Join-Path $root 'out/minirtc') `
    -ProbeDirectory $PSScriptRoot -ProbeOutputDirectory (Join-Path $root 'out/minirtc-probe')
exit $LASTEXITCODE
