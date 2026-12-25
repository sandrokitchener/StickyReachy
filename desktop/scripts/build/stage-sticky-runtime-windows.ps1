<#
.SYNOPSIS
Stage the standalone Windows Sticky runtime for Tauri resource bundling.
.DESCRIPTION
Requires an existing CPython 3.12 x64 environment with Pollen 1.9.0, an
installed stable MSVC Rust toolchain, and cached Cargo dependencies. No
packages are installed. Only explicitly listed gateway sources are copied.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$PythonPath
)

$ErrorActionPreference = 'Stop'
if (-not $IsWindows -and $PSVersionTable.PSEdition -ne 'Desktop') {
    throw 'Run this script on Windows.'
}
$appRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$siblings = Split-Path $appRoot -Parent
$controller = Join-Path $siblings 'controller'
$sourceRoot = Join-Path $siblings 'runtime'
$python = (Resolve-Path $PythonPath).Path
$runtime = Join-Path $appRoot 'src-tauri/sticky-runtime'

# Check the existing environment before building anything.
& $python -I -B -c 'import struct,sys,importlib.metadata as m; assert sys.implementation.name=="cpython" and sys.version_info[:2]==(3,12) and struct.calcsize("P")==8; assert m.version("reachy-mini")=="1.9.0"'
if ($LASTEXITCODE -ne 0) { throw 'CPython 3.12 x64 with reachy-mini 1.9.0 is required.' }
$rustInfo = & rustup run stable rustc -vV
if ($LASTEXITCODE -ne 0 -or -not ($rustInfo -match '^host: x86_64-pc-windows-msvc$')) {
    throw 'An installed stable x64 Windows MSVC Rust toolchain is required.'
}
$sources = @('sticky/__init__.py','sticky/sticky_motion_daemon.py','sticky/sticky_gateway.py','sticky/lan_diagnostics.py','sticky/app_runner.py','sticky/camera.py')
$allowed = $sources + @('reachy_mini_motor_controller.pyd')
if (Test-Path -LiteralPath $runtime) {
    foreach ($item in Get-ChildItem -LiteralPath $runtime -Recurse -File -Force) {
        $relative = $item.FullName.Substring($runtime.Length + 1).Replace('\', '/')
        if ($relative -notin $allowed) { throw "Unexpected staged file: $relative" }
    }
}

$oldPython = $env:PYO3_PYTHON
$oldTarget = $env:CARGO_BUILD_TARGET
try {
    $env:PYO3_PYTHON = $python
    Remove-Item Env:CARGO_BUILD_TARGET -ErrorAction SilentlyContinue
    Push-Location $controller
    try {
        & rustup run stable cargo build --locked --release --lib --features pyo3/extension-module --target-dir (Join-Path $controller 'target')
        if ($LASTEXITCODE -ne 0) { throw 'Controller build failed. Check the existing toolchain and Cargo cache.' }
    } finally { Pop-Location }
} finally {
    $env:PYO3_PYTHON = $oldPython
    $env:CARGO_BUILD_TARGET = $oldTarget
}
$dll = Join-Path $controller 'target/release/reachy_mini_motor_controller.dll'
if (-not (Test-Path -LiteralPath $dll -PathType Leaf)) { throw 'Controller DLL was not produced.' }
New-Item -ItemType Directory -Path $runtime -Force | Out-Null
foreach ($relative in $sources) {
    $destination = Join-Path $runtime $relative
    New-Item -ItemType Directory -Path (Split-Path $destination -Parent) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $sourceRoot $relative) -Destination $destination -Force
}
Copy-Item -LiteralPath $dll -Destination (Join-Path $runtime 'reachy_mini_motor_controller.pyd') -Force

# Import only. Constructing a controller would open a transport.
& $python -I -B -c 'import sys; sys.path.insert(0,sys.argv[1]); import reachy_mini_motor_controller; from sticky import sticky_motion_daemon; print("Sticky runtime imports verified")' $runtime
if ($LASTEXITCODE -ne 0) { throw 'Staged runtime import verification failed.' }
Write-Host "Staged Windows resources in $runtime"
