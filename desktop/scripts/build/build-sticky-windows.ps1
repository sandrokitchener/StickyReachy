# Windows x64 contributor build. Run in PowerShell 7 with frontend dependencies installed.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$PythonPath
)
$ErrorActionPreference='Stop'
$repo=(Resolve-Path "$PSScriptRoot/../..").Path
Push-Location $repo
try {
    & "$PSScriptRoot/stage-sticky-runtime-windows.ps1" -PythonPath $PythonPath
    & "$PSScriptRoot/stage-sticky-pair.ps1"
    & $PythonPath -B scripts/sticky/test_pair.py
    if ($LASTEXITCODE) { throw 'Pairing tests failed' }
    cargo build --manifest-path uv-wrapper/Cargo.toml --locked --release --bin uv-trampoline --target-dir uv-wrapper/target
    if ($LASTEXITCODE) { throw 'Launcher build failed' }
    New-Item -ItemType Directory -Force src-tauri/binaries | Out-Null
    Copy-Item uv-wrapper/target/release/uv-trampoline.exe src-tauri/binaries/uv-trampoline-x86_64-pc-windows-msvc.exe
    & ./node_modules/.bin/tauri.cmd build --bundles msi --config scripts/build/sticky-windows.json
    if ($LASTEXITCODE) { throw 'MSI build failed' }
} finally {
    Pop-Location
}
