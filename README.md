# Sticky Reachy Standalone

Turn a wired Reachy Mini Lite into a Wi-Fi robot using an M5Stack StickS3, a powered USB dock and the modified Reachy Mini Control desktop app. This Windows x64 preview includes the desktop app, USB setup assistant, firmware, local gateway and Rust motor controller.

## First run

1. Install the Windows MSI and open **Sticky Reachy Standalone**. Allow internet access for the first download of USB tools, runtime dependencies and animations.
2. Connect a spare StickS3 directly to the PC with a USB data cable. Select **Find StickS3** and verify the selected device. Flashing replaces its firmware and settings. Keep any existing working device separate.
3. Enter the name and password of a trusted 2.4 GHz WPA2 network. Confirm the device and choose **Flash StickS3**. Leave USB connected until verification completes.
4. Move the StickS3 to the powered dock. Connect the Lite with its USB data cable and power it on. Keep the computer on the same network and choose **Run Sticky Reachy**.
5. On subsequent launches the app uses the saved pairing. To change networks, reconnect the paired Stick over USB and choose **Update paired Stick Wi-Fi**.

Connection leaves the motors off. Keep the robot clear of obstacles and wait for the app to prompt you before holding blue A for 1–3 seconds and releasing. Enable motors only when ready to move. Disable motors before releasing control.

## Compatibility and privacy

Use matching STICKY-DXL/2 firmware and controller builds. Other firmware may fail the handshake. The desktop gateway listens on 127.0.0.1 port 18001. No external robot service is required. The app keeps pairing data under `%LOCALAPPDATA%\Sticky Reachy Standalone`. Keep this folder and any device backups private. The Wi-Fi password is provisioned over USB and stored on the device. Treat physical access to its flash as access to the credentials.

## Build on Windows x64

Use a short checkout path. Install PowerShell 7, Visual Studio C++ build tools with Windows SDK, WebView2, Node 24.11.1, Yarn Classic, Rustup with stable and beta MSVC toolchains, and uv with uvx. The first build needs internet access for dependency and toolchain downloads.

```powershell
uv venv --python 3.12 .venv
$python = (Resolve-Path .venv\Scripts\python.exe).Path
uv pip install --python $python reachy-mini==1.9.0 httpx
rustup run stable cargo fetch --locked --manifest-path controller/Cargo.toml
$env:RUSTFLAGS = "--remap-path-prefix=$env:USERPROFILE=C:\build"
Set-Location desktop
yarn install --frozen-lockfile
./scripts/build/build-sticky-windows.ps1 -PythonPath $python
```

The script builds the controller, stages the desktop gateway, builds the PlatformIO relay-paired firmware, runs pairing tests and creates the MSI in `desktop/src-tauri/target/release/bundle/msi`. It does not flash a device.

## Offline checks

From the repository root with the environment above prepared, run the following commands.

```powershell
$env:PYO3_PYTHON = $python
$env:Path = (& $python -c 'import sys; print(sys.base_prefix)') + ';' + $env:Path
rustup run stable cargo test --locked --manifest-path controller/Cargo.toml --lib
& $python -B desktop/scripts/sticky/test_pair.py
& $python -B runtime/test_desktop.py
```

This preview has been tested with simulated motion. End-to-end flashing and physical motion with this standalone build still need validation. The preview installer is unsigned. Install updates manually.

## Credits

Based on Pollen Robotics Reachy Mini Control and Reachy Mini motor controller. See [the desktop licence](desktop/LICENCE) and the notices in the source tree. See the [repository license](LICENSE) for the Apache License 2.0.
