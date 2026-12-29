param(
    [switch]$SkipBuild,
    [string]$VCRedistDir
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
# Use the official app-local redistributables from the installed MSVC toolchain.
if (-not $VCRedistDir) {
    if ($env:VCToolsRedistDir) {
        $candidate = Join-Path $env:VCToolsRedistDir 'x64\Microsoft.VC143.CRT'
        if (Test-Path -LiteralPath (Join-Path $candidate 'vcruntime140.dll')) {
            $VCRedistDir = $candidate
        }
    }
    if (-not $VCRedistDir) {
        $vswhere = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $vswhere) {
            $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if ($vs) {
                $VCRedistDir = Get-ChildItem -LiteralPath (Join-Path $vs 'VC\Redist\MSVC') -Directory |
                    Sort-Object { [version]$_.Name } -Descending |
                    ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } |
                    Where-Object { Test-Path -LiteralPath (Join-Path $_ 'vcruntime140.dll') } |
                    Select-Object -First 1
            }
        }
    }
}
if (-not $VCRedistDir -or -not (Test-Path -LiteralPath (Join-Path $VCRedistDir 'vcruntime140.dll'))) {
    throw "Official x64 MSVC redistributable folder not found. Install the Visual Studio C++ Build Tools or pass -VCRedistDir."
}
$VCRedistDir = (Resolve-Path -LiteralPath $VCRedistDir).Path
Get-ChildItem -LiteralPath $VCRedistDir -Filter '*.dll' -File | ForEach-Object {
    $signature = Get-AuthenticodeSignature -LiteralPath $_.FullName
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'Microsoft Corporation') {
        throw "Unsigned or non-Microsoft runtime: $($_.Name)"
    }
}
& $iscc "/DVCRedistDir=$VCRedistDir" "$root\installer\DittoFluent.iss"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Get-Item "$root\releases\DittoFluent-Setup-v$appVersion-win-x64.exe"
$sha = (Get-FileHash $exe.FullName -Algorithm SHA256).Hash
Write-Output "INSTALLER_READY=$($exe.FullName)"
Write-Output ("SIZE_MB={0:N2}" -f ($exe.Length / 1MB))
Write-Output "SHA256=$sha"
