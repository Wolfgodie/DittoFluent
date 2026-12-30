param(
    [switch]$SkipBuild,
    [string]$VCRedistDir
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $SkipBuild) {
    $env:PATH = "$env:USERPROFILE\.cargo\bin;$env:PATH"
    cargo build --offline --locked -p ditto-core -p ditto-ai-worker -p ditto-app --release
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    # Build DittoFluentUpdater.exe with static CRT so it runs standalone on clean Windows with zero VCRUNTIME140.dll dependency.
    cargo rustc --offline --locked -p ditto-updater --bin DittoFluentUpdater --release -- -C target-feature=+crt-static
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$cargoToml = Get-Content "$root\Cargo.toml" -Raw
if ($cargoToml -notmatch 'version\s*=\s*"([^"]+)"') { throw "Could not determine version from Cargo.toml." }
$appVersion = $matches[1]

if (-not (Test-Path "$root\target\release\DittoFluent.exe") -or -not (Test-Path "$root\target\release\DittoFluentAI.exe") -or -not (Test-Path "$root\target\release\DittoFluentUpdater.exe")) {
    throw "Required release binaries (DittoFluent.exe, DittoFluentAI.exe, DittoFluentUpdater.exe) are missing under target\release."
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
                    Where-Object { $_.Name -match '^\d+\.\d+' } |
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
# Confirm DittoFluentUpdater.exe has ZERO VCRUNTIME140.dll import dependency.
$vswhereCheck = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path -LiteralPath $vswhereCheck) {
    $vsCheck = & $vswhereCheck -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vsCheck) {
        $dumpbin = Get-ChildItem -Path (Join-Path $vsCheck 'VC\Tools\MSVC') -Filter 'dumpbin.exe' -Recurse -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match 'Hostx64\\x64' } | Select-Object -First 1 -ExpandProperty FullName
        if ($dumpbin) {
            $deps = & $dumpbin /dependents "$root\target\release\DittoFluentUpdater.exe"
            if ($deps -match 'VCRUNTIME140') { throw "DittoFluentUpdater.exe must NOT import VCRUNTIME140.dll." }
        }
    }
}
& $iscc "/DVCRedistDir=$VCRedistDir" "$root\installer\DittoFluent.iss"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Get-Item "$root\releases\DittoFluent-Setup-v$appVersion-win-x64.exe"
$sha = (Get-FileHash $exe.FullName -Algorithm SHA256).Hash
Write-Output "INSTALLER_READY=$($exe.FullName)"
Write-Output ("SIZE_MB={0:N2}" -f ($exe.Length / 1MB))
Write-Output "SHA256=$sha"
