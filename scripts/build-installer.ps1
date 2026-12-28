param(
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $SkipBuild) {
    $env:PATH = "$env:USERPROFILE\.cargo\bin;$env:PATH"
    cargo build --release --workspace
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$cargoToml = Get-Content "$root\Cargo.toml" -Raw
if ($cargoToml -notmatch 'version\s*=\s*"([^"]+)"') { throw "Could not determine version from Cargo.toml." }
$appVersion = $matches[1]

if (-not (Test-Path "$root\target\release\DittoFluent.exe") -or -not (Test-Path "$root\target\release\DittoFluentAI.exe")) {
    throw "Required release binaries (DittoFluent.exe and DittoFluentAI.exe) are missing under target\release."
}

$iscc = Get-ChildItem "$env:LOCALAPPDATA\Programs\Inno Setup*", "${env:ProgramFiles(x86)}\Inno Setup*", "${env:ProgramFiles}\Inno Setup*" -Filter 'ISCC.exe' -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
if (-not $iscc) { throw "Inno Setup 6 (ISCC.exe) not found." }

New-Item -ItemType Directory -Force -Path "$root\releases" | Out-Null
& $iscc "$root\installer\DittoFluent.iss"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Get-Item "$root\releases\DittoFluent-Setup-v$appVersion-win-x64.exe"
$sha = (Get-FileHash $exe.FullName -Algorithm SHA256).Hash
Write-Output "INSTALLER_READY=$($exe.FullName)"
Write-Output ("SIZE_MB={0:N2}" -f ($exe.Length / 1MB))
Write-Output "SHA256=$sha"
