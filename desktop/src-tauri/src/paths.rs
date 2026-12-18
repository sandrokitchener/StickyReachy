use std::path::PathBuf;

/// Returns the platform-specific writable data directory for the app.
/// This is where uv-trampoline creates venvs at first run.
///
/// - macOS: ~/Library/Application Support/com.stickyreachy.standalone/
/// - Windows: %LOCALAPPDATA%\Sticky Reachy\
/// - Linux: $XDG_DATA_HOME/sticky-reachy/ or ~/.local/share/sticky-reachy/
pub fn get_data_dir() -> Result<PathBuf, String> {
    #[cfg(target_os = "macos")]
    {
        std::env::var("HOME")
            .map(|home| {
                PathBuf::from(home)
                    .join("Library")
                    .join("Application Support")
                    .join("com.stickyreachy.standalone")
            })
            .map_err(|_| "HOME not set".to_string())
    }

    #[cfg(target_os = "windows")]
    {
        std::env::var("LOCALAPPDATA")
            .map(|local| PathBuf::from(local).join("Sticky Reachy Standalone"))
            .map_err(|_| "LOCALAPPDATA not set".to_string())
    }

    #[cfg(target_os = "linux")]
    {
        if let Ok(xdg) = std::env::var("XDG_DATA_HOME") {
            return Ok(PathBuf::from(xdg).join("sticky-reachy-standalone"));
        }
        std::env::var("HOME")
            .map(|home| PathBuf::from(home).join(".local/share/sticky-reachy"))
            .map_err(|_| "HOME not set".to_string())
    }
}
