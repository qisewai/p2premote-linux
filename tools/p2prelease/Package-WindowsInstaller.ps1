param(
    [Parameter(Mandatory)][string]$StageDir,
    [Parameter(Mandatory)][string]$OutputDirectory
)

$ErrorActionPreference = 'Stop'

$stage = (Resolve-Path -LiteralPath $StageDir).Path
foreach ($name in @('p2premote_qt.exe', 'p2premote_service.exe', 'p2premote_core.dll', 'p2premote_minirtc.dll')) {
    if ((Get-Item -LiteralPath (Join-Path $stage $name)).Length -le 0) {
        throw "Empty Windows runtime file: $name"
    }
}

$compiler = Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
$iscc = $compiler.Source
if (!$iscc) {
    $iscc = Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6/ISCC.exe'
    if (!(Test-Path -LiteralPath $iscc -PathType Leaf)) {
        throw 'Inno Setup 6.3 or newer is required. Add ISCC.exe to PATH or install Inno Setup 6 in its default location.'
    }
}

$version = (Get-Content -LiteralPath (Join-Path $PSScriptRoot '../../VERSION') -Raw).Trim()
$output = (New-Item -ItemType Directory -Path $OutputDirectory -Force).FullName
$recipe = Join-Path $PSScriptRoot 'WindowsInstaller.iss'
$installer = Join-Path $output "p2premote-$version-windows-x64-setup.exe"

& $iscc "/DAppVersion=$version" "/DStageDir=$stage" "/O$output" $recipe
if ($LASTEXITCODE -ne 0 -or (Get-Item -LiteralPath $installer -ErrorAction SilentlyContinue).Length -le 0) {
    throw 'Failed to build the Windows installer.'
}
