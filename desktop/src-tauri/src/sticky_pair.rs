use serde_json::Value;
use std::sync::atomic::{AtomicBool, Ordering};

static WRITING: AtomicBool = AtomicBool::new(false);

pub fn writing() -> bool {
    WRITING.load(Ordering::Acquire)
}

#[cfg(windows)]
struct WriteGuard;

#[cfg(windows)]
impl Drop for WriteGuard {
    fn drop(&mut self) {
        WRITING.store(false, Ordering::Release);
    }
}

#[tauri::command]
pub async fn sticky_pair(
    app: tauri::AppHandle,
    action: String,
    settings: Value,
) -> Result<Value, String> {
    #[cfg(not(windows))]
    {
        let _ = (app, action, settings);
        Err("Stick pairing is available on Windows.".into())
    }
    #[cfg(windows)]
    {
        use tauri::{path::BaseDirectory, Manager};
        use tauri_plugin_shell::{process::CommandEvent, ShellExt};

        if !matches!(action.as_str(), "list" | "install" | "reconfigure" | "firmware")
            || !settings.is_object()
        {
            return Err("Invalid Stick pairing request.".into());
        }
        if action != "list" {
            let configured = crate::paths::get_data_dir()?
                .join("lan-motion.json")
                .try_exists()
                .map_err(|_| "Cannot check the Stick profile.")?;
            if action == "install" && configured {
                return Err("A Stick profile already exists on this PC.".into());
            }
            if action != "install" && !configured {
                return Err("Pair a Stick before updating it.".into());
            }
            if crate::sticky_service::protects_daemon_port() {
                return Err("Stop the Stick service before pairing or updating the Stick.".into());
            }
        }

        let _guard = if action == "list" {
            None
        } else {
            WRITING.compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
                .map_err(|_| "A Stick write is already in progress.")?;
            Some(WriteGuard)
        };
        // Neither the executable nor the script path comes from the WebView.
        let script = app
            .path()
            .resolve("sticky-pair/pair.py", BaseDirectory::Resource)
            .map_err(|_| "Cannot locate the Stick pairing helper.")?;
        if !script.is_file() {
            return Err("The Stick pairing helper is missing from this installation.".into());
        }
        let script = script.to_str().ok_or("Unsupported pairing helper path.")?;
        let mut input = serde_json::to_vec(&settings).map_err(|_| "Invalid pairing settings.")?;
        input.push(b'\n');
        if input.len() > 4096 {
            return Err("Pairing settings are too long.".into());
        }
        let (mut events, mut child) = app
            .shell()
            .sidecar("uv-trampoline")
            .map_err(|_| "The Stick launcher is missing.")?
            .args(["--sticky-pair", script, action.as_str()])
            .spawn()
            .map_err(|_| "Could not start Stick pairing.")?;
        // Credentials only travel over stdin. Do not forward output to app logs.
        let sent = child.write(&input);
        input.fill(0);
        drop(child);
        sent.map_err(|_| "Could not send pairing settings.")?;

        let mut reply = None;
        while let Some(event) = events.recv().await {
            match event {
                CommandEvent::Stdout(line) => {
                    if let Ok(value) = serde_json::from_slice::<Value>(&line) {
                        if value["ok"].is_boolean() {
                            reply = Some(value);
                        }
                    }
                }
                CommandEvent::Terminated(result) => {
                    if result.code == Some(0) {
                        if let Some(value) = reply {
                            return Ok(value);
                        }
                    }
                    break;
                }
                _ => {}
            }
        }
        Err("Stick pairing could not finish. Check internet access and close any other pairing window.".into())
    }
}
