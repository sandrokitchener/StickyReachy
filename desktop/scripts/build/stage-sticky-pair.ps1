# Stage only the public image and its setup helper, never a provisioned device dump.
[CmdletBinding()]
param()
$ErrorActionPreference='Stop'
$repo=(Resolve-Path "$PSScriptRoot/../..").Path
$firmware=Join-Path (Split-Path $repo -Parent) firmware
$stage=Join-Path $repo src-tauri/sticky-pair
$names='firmware.bin','bootloader.bin','partitions.bin'
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($file in Get-ChildItem -Force $stage) {
    if ($file.PSIsContainer -or ($file.Name -notin $names -and $file.Name -ne 'pair.py') -or
        ($file.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw "Unexpected pairing resource $($file.Name)" }
}
Push-Location $firmware
try {
    uvx --with intelhex --from platformio==6.2.0 pio run -e relay-paired
    if ($LASTEXITCODE) { throw 'Public firmware build failed' }
    foreach ($name in $names) {
        Copy-Item -LiteralPath ".pio/build/relay-paired/$name" -Destination $stage
    }
} finally { Pop-Location }
Copy-Item -LiteralPath "$repo/scripts/sticky/pair.py" -Destination $stage
uv run --no-project --python 3.12 python -I -B -c 'import runpy,sys; assert len(runpy.run_path(sys.argv[1])["images"]()) == 3' "$stage/pair.py"
if ($LASTEXITCODE) { throw 'Unexpected ESP32-S3 image or pairing partition' }
