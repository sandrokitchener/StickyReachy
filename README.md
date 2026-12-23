<p align="center">
  <img src="desktop/src/assets/sticky-reachy.png" width="285" alt="Sticky Reachy surfing a wave on a StickS3">
  &nbsp;&nbsp;
  <img src="docs/assets/sticks3-preview.gif" width="137" alt="Animated StickS3 mockup cycling through seven Reachy expressions">
</p>

<h1 align="center">Sticky Reachy Standalone</h1>

<h2 align="center">Sponsored by <a href="https://bringthebots.com/">Robotainment LLC</a></h2>
<p align="center">
  <a href="https://bringthebots.com/"><img src="docs/assets/bring-the-bots-logo.png" width="210" alt="Bring the Bots by Robotainment LLC"></a>
</p>

<p align="center">
  <strong>Give your wired Reachy Mini Lite a Wi-Fi connection and a second little face.</strong><br>
  Windows x64 preview · M5Stack StickS3 · 2.4 GHz Wi-Fi<br>
  <a href="https://github.com/sandrokitchener/StickyReachy/releases/download/v0.9.36/Sticky-Reachy-Standalone-0.9.36-x64.msi"><strong>Download Sticky Reachy 0.9.36 for Windows</strong></a>
</p>

<p align="center">
  <a href="https://github.com/sandrokitchener/StickyReachy/stargazers"><img alt="GitHub stars" src="https://img.shields.io/github/stars/sandrokitchener/StickyReachy?style=flat"></a>
  &nbsp; <a href="#meet-the-sticks3">Hardware</a> · <a href="#read-the-face">Expressions</a> · <a href="#first-run">Setup</a> · <a href="#build-on-windows-x64">Build</a> · <a href="#star-history">Star history</a>
</p>

> [!IMPORTANT]
> **A powered USB dock is required.** Choose a dock with its own power input and a USB data port. A charge-only cable won’t carry motor commands.

The StickS3 plugs into the dock next to Reachy. Your PC sends motion commands over Wi-Fi, and the Stick passes them to the robot over USB. The desktop app guides you through flashing, pairing and playing the original animations.


Sticky Reachy is an independent community project built on [Pollen Robotics’ Reachy Mini](https://github.com/pollen-robotics/reachy_mini) and [M5Stack’s StickS3](https://docs.m5stack.com/en/core/StickS3). [Meet the teams behind the hardware, software and animations](#credits).

## Or just tell your AI agent

Copy this into an agent that can use your Windows PC.

```text
Set up Sticky Reachy Standalone for my Reachy Mini Lite and StickS3.
Follow https://github.com/sandrokitchener/StickyReachy and check for an
existing installation and pairing first. Keep any working pairing intact.
If I need the Windows MSI, download it from the project's GitHub Releases
and verify its SHA-256 before installing.

Open the app and walk me through any USB and powered dock steps.
Ask before flashing a Stick and let me enter my Wi-Fi password in the app.
Verify that Reachy connects and the controls open. Leave the motors off.
```

## Meet the StickS3

<p align="center">
  <a href="https://docs.m5stack.com/en/core/StickS3"><img width="265" src="https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/1207/K150-stickS3_main-products_02.webp" alt="Front view of the M5Stack StickS3 with its display and blue A button"></a>
  <a href="https://docs.m5stack.com/en/core/StickS3"><img width="265" src="https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/1207/K150-stickS3_main-products_01.webp" alt="M5Stack diagram showing the StickS3 buttons, connectors and internal electronics"></a>
  <br><sub>Product photo and hardware diagram by <a href="https://docs.m5stack.com/en/core/StickS3">M5Stack</a>. Click either image for the hardware guide.</sub>
</p>

You’ll need a **Reachy Mini Lite**, a **StickS3**, a **powered USB dock** and a **USB data cable**. The blue button below the screen is **A**. Press it to stop the motors in an emergency.

## Read the face

<p align="center">
  <img src="docs/assets/stick-idle.gif" width="162" alt="An idle Reachy glances sideways, twitches its antennae and blinks. A lightning bolt beside 4.09 V indicates charging.">
</p>

While Reachy waits for a session, the little face looks around, blinks and flicks its antennae. Only the pixels move. The animation pauses during motor preparation, motion, stopping and faults.

The number between the antennae is the **StickS3 battery voltage**. A lightning bolt means the Stick is charging. The display checks power locally about every ten seconds while idle. It hides the reading if the power chip is unavailable.

![Seven firmware screens from left to right showing waiting, no session, connected, armed, torque on, stopping and a timeout on motor 13](docs/assets/stick-faces.png)

The animated Stick above is a mockup. These are the actual 135 × 240 pixel layouts rendered by the firmware with sample data.

| Look | What Reachy is telling you |
| --- | --- |
| Sleepy eyes | Still waiting for Wi-Fi or USB. Check the first two rows. |
| Looking sideways | Both links are ready. Waiting for the desktop app. |
| Mint eyes | Connected or torque confirmed off. Read the motion row for the exact state. |
| Gold rings | The Stick is checking motor positions before enabling torque. |
| Smiling eyes | Torque is on. The robot can move. |
| Pause bars | Stopping is in progress. Wait for **TORQUE OFF**. |
| Red crosses | Check the last row for the fault and motor ID, when available. |


## Daily use

Power the dock and Reachy, then open **Sticky Reachy Standalone**. The app starts its own service, finds the paired Stick over Wi-Fi and opens the controls. No separate robot app, server or terminal is required.

When Reachy has room to move, click **Enable motors** once. Choose **Expressions** to play a movement. Press **A** to stop. This app controls motion only.

If the dock is slow to appear, leave it plugged in while the app checks. Choose **Reconnect** if the connection fails. Use **Stick settings** for Wi-Fi changes and diagnostics. Use the gear menu for other connection modes.

## First run

**Already using 0.9.35?** Keep your existing installation if your Stick runs STICKY-DXL/2. This preview requires STICKY-DXL/3. The Wi-Fi update only changes network settings. In-place firmware upgrades for previously paired Sticks are not supported.

1. Download the [Windows x64 installer](https://github.com/sandrokitchener/StickyReachy/releases/tag/v0.9.36) and install the MSI. Open **Sticky Reachy Standalone**. Allow internet access for the first download of USB tools, runtime dependencies and animations.
2. Connect the StickS3 you want to provision directly to the PC with a USB data cable. Select **Find StickS3** and verify the selected device. Flashing replaces its firmware and settings. Use a dedicated StickS3 and leave any other Stick disconnected.
3. Enter the name and password of a trusted 2.4 GHz WPA2 network. Confirm the device and choose **Flash StickS3**. Leave USB connected until verification completes.
4. Connect the **powered USB dock** to its power supply. Unplug the StickS3 from the PC and plug it into the dock. Connect the Lite to the dock’s USB data port and power on the Lite. Keep the computer on the same network and choose **Run Sticky Reachy**.
5. On subsequent launches the app uses the saved pairing. To change networks, reconnect the paired Stick over USB and open **Stick settings**, stop the service if running and choose **Update paired Stick Wi-Fi**.

### If the dock takes time to connect

Leave the powered dock connected for about 35 seconds. When the Stick sees
power but no USB devices, the paired firmware can rescan up to three times.
It waits 3, 8 and 20 seconds between attempts. The first recovery shortens
the USB attach delay to 110 ms. Recovery skips a busy bus, a live motor
session or a pending stop. It never enables motors.

The authenticated `/status` response includes `root_connected` (the current
USB connection signal) and `usb_retries` (successful controller resets since
boot). A brief connection signal alone does not mean Reachy is ready. Check
`usb_connected` for the motor interface.

## Play an expression

Connection leaves the motors off. Clear the area around Reachy, release the blue A button and click **Enable motors** once. Wait for **TORQUE ON**. Open **Expressions** and choose a movement. You can play more expressions without enabling again.

Use **Disable motors** when finished. **Press blue A to stop in an emergency.** After an emergency stop, reconnect and enable again.

**Building from main** — The updated desktop controller and paired firmware work together. The Stick buffers motion and reads motor positions locally. If Wi-Fi drops during an active movement, the Stick discards queued targets and can keep the motors powered. The same controller can resume automatically from the measured pose when the connection returns. Press **A** before handling Reachy if you lose the connection. An antenna at the encoder boundary can stay unpowered while the other joints move.

The 0.9.36 installer predates this change. With older firmware, a lost session still requires reconnecting and enabling again.

The desktop player uses Pollen’s original recordings. When a sample exceeds calibrated travel, the player reduces the head pose toward neutral as a unit and limits antenna travel. The files and timing stay intact. The Stick still checks the targets independently.

## Desktop apps

Browse the catalog and install trusted apps on the Windows PC. Apps use a separate Python environment and run with your Windows account’s permissions. Enable motors before starting a motion app. Stop the app before returning to manual control. This build supports the motion path. Wireless camera, microphone and speaker streaming are unavailable. Apps requiring those features or a hardcoded port may not work.

## Compatibility and privacy

Use matching STICKY-DXL/3 firmware and controller builds. Other firmware may fail the handshake. The desktop gateway listens on 127.0.0.1 port 18001. No external robot service is required. The app keeps pairing data under `%LOCALAPPDATA%\Sticky Reachy Standalone`. Keep this folder and any device backups private. The Wi-Fi password is provisioned over USB and stored on the device. Treat physical access to its flash as access to the credentials.

## Roadmap

- **Video streaming** — Explore a live preview from Reachy’s USB camera through the StickS3 to the desktop app over local Wi-Fi. Keep the camera off by default, show when streaming is active and provide a stop control. Test frame rate and latency during motion before enabling it in a release.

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
# After downloading the animation libraries
& $python -B runtime/test_recordings.py
```

This preview has been tested with simulated motion. End-to-end flashing and physical motion with this standalone build still need validation. The preview installer is unsigned. Install updates manually.

## Star history

[Follow Sticky Reachy on Star History](https://www.star-history.com/#sandrokitchener/StickyReachy&Date) or [see who’s starred the project](https://github.com/sandrokitchener/StickyReachy/stargazers).

<details>
  <summary>Show the star chart</summary>

  <a href="https://www.star-history.com/#sandrokitchener/StickyReachy&amp;Date">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=sandrokitchener/StickyReachy&amp;type=Date&amp;theme=dark">
      <img src="https://api.star-history.com/svg?repos=sandrokitchener/StickyReachy&amp;type=Date" alt="Sticky Reachy GitHub stars over time" width="720">
    </picture>
  </a>
</details>


## Credits

**Pollen Robotics and the Reachy Mini contributors** created the robot and the software that makes it move. We adapted [Reachy Mini Control](https://github.com/pollen-robotics/reachy-mini-desktop-app) for the desktop app and [Reachy Mini Motor Controller](https://github.com/pollen-robotics/reachy-mini-motor-controller) for wireless motor communication. The gateway uses the [Reachy Mini SDK and daemon](https://github.com/pollen-robotics/reachy_mini).

The original animations come from Pollen Robotics’ [Emotions Library](https://huggingface.co/datasets/pollen-robotics/reachy-mini-emotions-library) and [Dances Library](https://huggingface.co/datasets/pollen-robotics/reachy-mini-dances-library), hosted on Hugging Face. Thank you to the people who created and recorded those movements.

**M5Stack** designed the [StickS3](https://docs.m5stack.com/en/core/StickS3). Its Wi-Fi radio, display and physical buttons let us connect the Lite to the network, show connection status and stop motion at the device.

We also thank the teams behind the tools and components we use.

- **Espressif Systems** provides the ESP32-S3 chip, [ESP-IDF](https://github.com/espressif/esp-idf), the [USB host driver](https://components.espressif.com/components/espressif/usb_host_cdc_acm) and [esptool](https://github.com/espressif/esptool) for flashing.
- **ROBOTIS** makes the DYNAMIXEL motors. The controller uses [RustyPot](https://github.com/pollen-robotics/rustypot) to communicate over [DYNAMIXEL Protocol 2.0](https://emanual.robotis.com/docs/en/dxl/protocol2/).
- **[PlatformIO](https://platformio.org/)** builds the firmware. **[Tauri](https://tauri.app/)** and **[React](https://react.dev/)** power the desktop app. **[Astral’s uv](https://github.com/astral-sh/uv)** sets up the Python runtime.
- **Nonpolynomial and the [btleplug contributors](https://github.com/deviceplug/btleplug)** developed the Bluetooth library included in the desktop source.

Sticky Reachy adds the StickS3 firmware, Wi-Fi motor transport, local gateway and guided USB setup. This community adaptation is independent of the original manufacturers.

## License and notices

See the [repository license](LICENSE), [Reachy Mini Control license](desktop/LICENCE) and [btleplug copyright and license](desktop/src-tauri/btleplug-patch/LICENSE.md). The linked animation datasets and third-party dependencies have their own license terms.
