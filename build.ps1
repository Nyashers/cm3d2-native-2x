param(
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "Release",
    [switch]$SkipTests,
    [string]$GameDir = ""
)

$ErrorActionPreference = "Stop"

function Resolve-Tool([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($vsPath) {
            $candidate = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\$Name.exe"
            if (Test-Path $candidate) { return $candidate }
        }
    }

    throw "$Name not found in PATH or Visual Studio installation."
}

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $Root "build"
$Cmake = Resolve-Tool "cmake"
$Ctest = Resolve-Tool "ctest"

if (-not (Test-Path (Join-Path $BuildDir "CMakeCache.txt"))) {
    & $Cmake -S $Root -B $BuildDir -A x64
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

& $Cmake --build $BuildDir --config $Config --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$OutDll = Join-Path $BuildDir "$Config\cm3d2_reconstructed.dll"
if (-not (Test-Path $OutDll)) {
    throw "Built DLL not found: $OutDll"
}

$hash = (Get-FileHash $OutDll -Algorithm SHA256).Hash
$len = (Get-Item $OutDll).Length
Write-Host "Built: $OutDll ($len B, SHA256: $hash)"

if (-not $SkipTests) {
    & $Ctest --test-dir $BuildDir -C $Config --output-on-failure
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($GameDir -ne "") {
    $Target = Join-Path $GameDir "COM3D2x64_Data\Plugins\cm3d2.dll"
    Copy-Item -Path $OutDll -Destination $Target -Force
    Write-Host "Deployed -> $Target"
}
