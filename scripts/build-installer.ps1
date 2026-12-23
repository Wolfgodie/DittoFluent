param(
    [string]$Version = "",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

if (-not $Version) {
    $models = Get-Content (Join-Path $RepoRoot "src\Models\ClipModels.h") -Raw
    if ($models -match 'kAppVersion\s*=\s*L"([^"]+)"') {
        $Version = $Matches[1]
    } else {
        throw "Unable to detect kAppVersion from src\Models\ClipModels.h"
    }
}

if (-not $SkipBuild) {
    $msbuild = @(
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\amd64\MSBuild.exe"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $msbuild) { throw "MSBuild.exe not found." }

    Write-Host "Building DittoFluent v$Version (Release|x64)..."
    & $msbuild (Join-Path $RepoRoot "DittoFluent.vcxproj") /p:Configuration=Release /p:Platform=x64 /m /v:minimal
    if ($LASTEXITCODE -ne 0) { throw "MSBuild failed with exit code $LASTEXITCODE" }
}

$iscc = @(
    "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe",
    "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
    "C:\Program Files\Inno Setup 6\ISCC.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $iscc) {
    throw "Inno Setup 6 (ISCC.exe) not found. Install via: winget install JRSoftware.InnoSetup --scope user"
}

$binDir = Join-Path $RepoRoot "bin\x64\Release"
Remove-Item (Join-Path $binDir "resources.*.pri") -Force -ErrorAction SilentlyContinue

$outDir = Join-Path $RepoRoot "releases"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$issFile = Join-Path $RepoRoot "installer\DittoFluent.iss"
Write-Host "Compiling Windows Installer (.exe) with Inno Setup..."
& $iscc "/DAppVersion=$Version" "/DSourceDir=$binDir" "/DOutputDir=$outDir" $issFile
if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed with exit code $LASTEXITCODE" }

$exePath = Join-Path $outDir "DittoFluent-Setup-v$Version-win-x64.exe"
$hash = (Get-FileHash $exePath -Algorithm SHA256).Hash
$sizeMB = [math]::Round((Get-Item $exePath).Length / 1MB, 2)

Write-Host ""
Write-Host "INSTALLER_READY=$exePath"
Write-Host "SIZE_MB=$sizeMB"
Write-Host "SHA256=$hash"
