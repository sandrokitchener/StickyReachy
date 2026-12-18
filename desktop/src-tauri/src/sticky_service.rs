use std::sync::Mutex;

#[cfg(windows)]
const STICKY_PORT: u16 = 18001;

#[cfg(windows)]
use {
    std::io::{Read, Write},
    std::net::{Ipv4Addr, SocketAddr, TcpStream},
    std::sync::atomic::{AtomicBool, Ordering},
    std::time::Duration,
    tauri::{path::BaseDirectory, Manager},
    tauri_plugin_shell::{
        process::{CommandChild, CommandEvent},
        ShellExt,
    },
};

#[cfg(windows)]
static MANAGED: AtomicBool = AtomicBool::new(false);

#[derive(Default)]
pub struct StickyService {
    state: Mutex<ServiceState>,
}

#[derive(Default)]
struct ServiceState {
    #[cfg(windows)]
    child: Option<CommandChild>,
    stopping: bool,
    phase: Option<&'static str>,
    error: Option<String>,
}

#[derive(serde::Serialize)]
pub struct StickyServiceStatus {
    supported: bool,
    configured: bool,
    running: bool,
    stopping: bool,
    phase: Option<&'static str>,
    error: Option<String>,
}

#[tauri::command]
pub fn sticky_service_status(service: tauri::State<StickyService>) -> Result<StickyServiceStatus, String> {
    let state = service.state.lock().map_err(|_| "Sticky service state unavailable")?;
    #[cfg(windows)]
    let running = state.child.is_some();
    #[cfg(not(windows))]
    let running = false;
    Ok(StickyServiceStatus {
        supported: cfg!(windows),
        configured: crate::paths::get_data_dir()
            .is_ok_and(|d| d.join("lan-motion.json").is_file()),
        running,
        stopping: state.stopping,
        phase: state.phase,
        error: state.error.clone(),
    })
}

#[cfg(windows)]
fn dial(port: u16) -> std::io::Result<TcpStream> {
    TcpStream::connect_timeout(&SocketAddr::from((Ipv4Addr::LOCALHOST, port)), Duration::from_millis(200))
}

#[cfg(windows)]
fn sticky_listener() -> Option<()> {
    let mut stream = dial(STICKY_PORT).ok()?;
    let timeout = Some(Duration::from_millis(250));
    stream.set_read_timeout(timeout).ok()?;
    stream.set_write_timeout(timeout).ok()?;
    stream.write_all(b"GET /api/sticky/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ok()?;
    let mut response = String::new();
    stream.take(4096).read_to_string(&mut response).ok()?;
    let (headers, body) = response.split_once("\r\n\r\n")?;
    let status: serde_json::Value = serde_json::from_str(body).ok()?;
    (headers.lines().next()?.split_whitespace().nth(1)? == "200"
        && status.get("protocol")?.as_str()? == "sticky-reachy-v1").then_some(())
}

pub fn protects_daemon_port() -> bool {
    #[cfg(windows)]
    { MANAGED.load(Ordering::Acquire) || sticky_listener().is_some() }
    #[cfg(not(windows))]
    { false }
}

// Called once by native setup, independent of WebView reloads. Manual stop
// remains effective for this app session. Never acquire movement ownership.
#[cfg(windows)]
pub fn start_configured(app: &tauri::AppHandle) {
    let result = crate::paths::get_data_dir().and_then(|dir| {
        start_if_configured(&dir, || {
            if protects_daemon_port() {
                return Ok(()); // An existing relay stays under its original owner.
            }
            start_sticky_service(app.clone(), app.state())
        })
    });
    if let Err(error) = result {
        log::warn!("[sticky-service] {error}");
        if let Ok(mut state) = app.state::<StickyService>().state.lock() {
            state.error = Some(error);
        }
    }
}

#[cfg(windows)]
fn start_if_configured(dir: &std::path::Path, start: impl FnOnce() -> Result<(), String>) -> Result<(), String> {
    if dir.join("lan-motion.json").is_file() {
        start()?;
    }
    Ok(())
}

#[tauri::command]
pub fn start_sticky_service(app: tauri::AppHandle, service: tauri::State<StickyService>) -> Result<(), String> {
    #[cfg(not(windows))]
    {
        let _ = (app, service);
        Err("The bundled Stick service is available on Windows.".into())
    }
    #[cfg(windows)]
    {
        let mut state = service.state.lock().map_err(|_| "Sticky service state unavailable")?;
        if state.stopping {
            return Err("The Stick service is still stopping.".into());
        }
        if state.child.is_some() {
            return Ok(());
        }
        if dial(STICKY_PORT).is_ok() {
            return Err(format!("A local Reachy service is already using port {}. Check the existing connection.", STICKY_PORT));
        }
        let profile = crate::paths::get_data_dir()?.join("lan-motion.json");
        if !profile.is_file() {
            return Err("The Stick has no LAN profile. Provision the Stick before starting the service.".into());
        }
        let runtime = app.path().resolve("sticky-runtime", BaseDirectory::Resource)
            .map_err(|_| "The Stick runtime could not be located.")?;
        if !runtime.join("sticky/sticky_motion_daemon.py").is_file() {
            return Err("The Sticky Reachy installer is missing the bundled Stick runtime.".into());
        }
        let command = app.shell().sidecar("uv-trampoline").map_err(|_| "The Stick service launcher is unavailable.")?;
        let runtime = runtime.to_str().ok_or("The Stick runtime path is not supported.")?;
        let (mut events, child) = command
            .args(["--sticky-motion", runtime]).spawn()
            .map_err(|_| "The Stick service launcher could not start.")?;
        state.child = Some(child);
        state.phase = Some("Starting the local service…");
        state.error = None;
        MANAGED.store(true, Ordering::Release);
        tauri::async_runtime::spawn(async move {
            let mut error = None;
            while let Some(event) = events.recv().await {
                match event {
                    CommandEvent::Terminated(result) => {
                        if result.code != Some(0) {
                            error = Some("Stick service exited. Check the LAN profile, Wi-Fi and dock.".to_string());
                        }
                        break;
                    }
                    CommandEvent::Error(_) => {
                        error = Some("The Stick service could not start.".to_string());
                    }
                    CommandEvent::Stdout(line) => {
                        let line = String::from_utf8_lossy(&line);
                        if line.starts_with("[Sticky]") {
                            let phase = if line.starts_with("[Sticky] Installing") {
                                "Installing the motion runtime…"
                            } else if line.starts_with("[Sticky] Checking the built-in") {
                                "Preparing the original animations…"
                            } else {
                                "Connecting to the Stick and checking the motors…"
                            };
                            if let Ok(mut state) = app.state::<StickyService>().state.lock() {
                                state.phase = Some(phase);
                            }
                            log::info!("[sticky-service] {}", line.trim_end());
                        }
                    }
                    CommandEvent::Stderr(line) => {
                        let line = String::from_utf8_lossy(&line);
                        if !line.starts_with("INFO:") {
                            log::warn!("[sticky-service] {}", line.trim_end());
                        }
                    }
                    _ => {}
                }
            }
            if let Ok(mut state) = app.state::<StickyService>().state.lock() {
                state.child = None;
                state.phase = None;
                state.stopping = false;
                state.error = error;
                MANAGED.store(false, Ordering::Release);
            }
        });
        Ok(())
    }
}

#[tauri::command]
pub fn stop_sticky_service(service: tauri::State<StickyService>) -> Result<(), String> {
    #[cfg(not(windows))]
    let _ = service;
    #[cfg(windows)]
    {
        let mut state = service.state.lock().map_err(|_| "Sticky service state unavailable")?;
        if let Some(child) = state.child.as_mut() {
            child.write(b"\n").map_err(|_| "The Stick service has already exited.")?;
            state.stopping = true;
        }
    }
    Ok(())
}

#[cfg(all(test, windows))]
mod tests {
    use super::start_if_configured;

    #[test]
    fn autostart_only_for_provisioned_stick_and_no_retry_on_failure() {
        let dir = std::env::temp_dir().join(format!("sticky-start-{}", std::process::id()));
        std::fs::create_dir(&dir).unwrap();
        start_if_configured(&dir, || panic!("unconfigured start")).unwrap();
        let profile = dir.join("lan-motion.json");
        std::fs::write(&profile, b"{}").unwrap();
        let mut attempts = 0;
        let result = start_if_configured(&dir, || {
            attempts += 1;
            Err("busy".into())
        });
        std::fs::remove_file(profile).unwrap();
        std::fs::remove_dir(dir).unwrap();
        assert_eq!(attempts, 1);
        assert_eq!(result, Err("busy".into()));
    }
}
