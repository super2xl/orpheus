use std::path::PathBuf;
use std::sync::{Mutex, OnceLock};

type OrpheusInitFn = unsafe extern "C" fn() -> i32;
type OrpheusStartServerFn = unsafe extern "C" fn(port: i32, api_key: *const std::os::raw::c_char) -> i32;
type OrpheusShutdownFn = unsafe extern "C" fn();
type OrpheusGetApiKeyFn = unsafe extern "C" fn() -> *const std::os::raw::c_char;

// Store shutdown function globally so we can call it from the exit handler
static SHUTDOWN_FN: OnceLock<OrpheusShutdownFn> = OnceLock::new();
// Keep library alive globally — must not drop before shutdown is called
static CORE_LIB: OnceLock<libloading::Library> = OnceLock::new();
// Store the auto-generated API key so the frontend can retrieve it via Tauri command
static API_KEY: OnceLock<String> = OnceLock::new();

fn log(msg: &str) {
    #[cfg(debug_assertions)]
    {
        use std::io::Write;
        let path = std::env::current_exe()
            .ok()
            .and_then(|e| e.parent().map(|p| p.join("orpheus-debug.log")))
            .unwrap_or_else(|| PathBuf::from("orpheus-debug.log"));
        if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(&path) {
            let _ = writeln!(f, "{}", msg);
        }
    }
}

fn find_core_dll() -> Option<PathBuf> {
    let dll_name = if cfg!(windows) { "orpheus_core.dll" } else { "liborpheus_core.so" };
    let exe_dir = std::env::current_exe().ok()?.parent()?.to_path_buf();

    let path = exe_dir.join(dll_name);
    if path.exists() { return Some(path); }

    let resource_path = exe_dir.join("resources").join(dll_name);
    if resource_path.exists() { return Some(resource_path); }

    None
}

fn init_backend() -> bool {
    let dll_path = match find_core_dll() {
        Some(p) => p,
        None => { log("DLL not found"); return false; }
    };

    unsafe {
        let lib = match libloading::Library::new(&dll_path) {
            Ok(l) => l,
            Err(e) => { log(&format!("DLL load failed: {}", e)); return false; }
        };

        let init: libloading::Symbol<OrpheusInitFn> = match lib.get(b"orpheus_init") {
            Ok(s) => s,
            Err(_) => { return false; }
        };
        let start_server: libloading::Symbol<OrpheusStartServerFn> = match lib.get(b"orpheus_start_server") {
            Ok(s) => s,
            Err(_) => { return false; }
        };
        let shutdown: libloading::Symbol<OrpheusShutdownFn> = match lib.get(b"orpheus_shutdown") {
            Ok(s) => s,
            Err(_) => { return false; }
        };

        // Cache shutdown fn globally before lib moves
        let _ = SHUTDOWN_FN.set(*shutdown);

        if init() != 0 {
            log("orpheus_init failed");
            return false;
        }

        // Start server with NULL api_key — server auto-generates one
        if start_server(8765, std::ptr::null()) != 0 {
            log("MCP server failed to start");
        } else {
            // Retrieve the auto-generated API key so the frontend can use it
            if let Ok(get_key) = lib.get::<OrpheusGetApiKeyFn>(b"orpheus_get_api_key") {
                let key_ptr = get_key();
                if !key_ptr.is_null() {
                    let key = std::ffi::CStr::from_ptr(key_ptr).to_string_lossy().to_string();
                    let _ = API_KEY.set(key);
                    log("API key retrieved from core");
                }
            }
        }

        // Store lib globally so it stays loaded
        let _ = CORE_LIB.set(lib);

        log("Backend initialized");
        true
    }
}

fn do_shutdown() {
    if let Some(shutdown_fn) = SHUTDOWN_FN.get() {
        log("Calling orpheus_shutdown");
        unsafe { shutdown_fn(); }
        log("Shutdown complete");
    }
}

/// Drop guard that calls shutdown when run() returns, even on force-close.
/// ExitRequested doesn't fire on all exit paths, so this is a safety net.
struct ShutdownGuard;
impl Drop for ShutdownGuard {
    fn drop(&mut self) {
        do_shutdown();
    }
}

/// Tauri command: returns the auto-generated API key to the frontend
#[tauri::command]
fn get_api_key() -> Option<String> {
    API_KEY.get().cloned()
}

#[derive(serde::Serialize, Clone)]
struct McpClientInfo {
    name: String,
    config_path: String,
    detected: bool,
    installed: bool,
}

/// Tauri command: detect installed MCP clients by checking known config paths
#[tauri::command]
fn detect_mcp_clients() -> Vec<McpClientInfo> {
    let mut clients = Vec::new();

    let home = dirs::home_dir().unwrap_or_default();
    let appdata = std::env::var("APPDATA").unwrap_or_default();

    // Claude Desktop
    let claude_config = PathBuf::from(&appdata).join("Claude").join("claude_desktop_config.json");
    clients.push(McpClientInfo {
        name: "Claude Desktop".into(),
        config_path: claude_config.to_string_lossy().into(),
        detected: claude_config.parent().map_or(false, |p| p.exists()),
        installed: false,
    });

    // Cursor
    let cursor_config = home.join(".cursor").join("mcp.json");
    clients.push(McpClientInfo {
        name: "Cursor".into(),
        config_path: cursor_config.to_string_lossy().into(),
        detected: cursor_config.parent().map_or(false, |p| p.exists()),
        installed: false,
    });

    // Claude Code / Claude CLI
    let claude_code_config = home.join(".claude").join("claude_code_config.json");
    clients.push(McpClientInfo {
        name: "Claude Code".into(),
        config_path: claude_code_config.to_string_lossy().into(),
        detected: claude_code_config.parent().map_or(false, |p| p.exists()),
        installed: false,
    });

    // VS Code (Cline extension)
    let vscode_config = home.join(".vscode").join("mcp.json");
    clients.push(McpClientInfo {
        name: "VS Code".into(),
        config_path: vscode_config.to_string_lossy().into(),
        detected: vscode_config.parent().map_or(false, |p| p.exists()),
        installed: false,
    });

    // Windsurf
    let windsurf_config = home.join(".windsurf").join("mcp_config.json");
    clients.push(McpClientInfo {
        name: "Windsurf".into(),
        config_path: windsurf_config.to_string_lossy().into(),
        detected: windsurf_config.parent().map_or(false, |p| p.exists()),
        installed: false,
    });

    // Check which ones already have Orpheus configured
    for client in &mut clients {
        if let Ok(content) = std::fs::read_to_string(&client.config_path) {
            client.installed = content.contains("orpheus");
        }
    }

    clients
}

/// Tauri command: install Orpheus MCP config into a client's config file
#[tauri::command]
fn install_mcp_config(
    config_path: String,
    server_url: String,
    api_key: String,
    bridge_path: String,
) -> Result<String, String> {
    // Ensure parent directory exists
    if let Some(parent) = std::path::Path::new(&config_path).parent() {
        if !parent.exists() {
            std::fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
    }

    // Read existing config or create new
    let mut config: serde_json::Value = if let Ok(content) = std::fs::read_to_string(&config_path) {
        serde_json::from_str(&content).unwrap_or(serde_json::json!({}))
    } else {
        serde_json::json!({})
    };

    // Add/update mcpServers.orpheus entry
    let mcp_servers = config
        .as_object_mut()
        .ok_or("Invalid config format")?
        .entry("mcpServers")
        .or_insert(serde_json::json!({}));

    mcp_servers["orpheus"] = serde_json::json!({
        "command": "node",
        "args": [bridge_path],
        "env": {
            "ORPHEUS_MCP_URL": server_url,
            "ORPHEUS_API_KEY": api_key
        }
    });

    // Write back with pretty formatting
    let formatted = serde_json::to_string_pretty(&config).map_err(|e| e.to_string())?;
    std::fs::write(&config_path, formatted).map_err(|e| e.to_string())?;

    Ok("Configured successfully".into())
}

/// Tauri command: get the path to mcp_bridge.js next to the executable
#[tauri::command]
fn get_bridge_path() -> Result<String, String> {
    let exe_dir = std::env::current_exe()
        .map_err(|e| e.to_string())?
        .parent()
        .ok_or("Cannot determine exe directory")?
        .to_path_buf();

    // Check next to exe first, then in resources/
    let bridge = exe_dir.join("mcp_bridge.js");
    if bridge.exists() {
        return Ok(bridge.to_string_lossy().into());
    }

    let bridge_res = exe_dir.join("resources").join("mcp_bridge.js");
    if bridge_res.exists() {
        return Ok(bridge_res.to_string_lossy().into());
    }

    // Fall back to project root (development mode)
    let project_bridge = exe_dir
        .ancestors()
        .find_map(|p| {
            let candidate = p.join("mcp_bridge.js");
            if candidate.exists() { Some(candidate) } else { None }
        });

    match project_bridge {
        Some(p) => Ok(p.to_string_lossy().into()),
        None => Err("mcp_bridge.js not found".into()),
    }
}

// ============================================================================
// Try Demo — download-on-demand sample memory dump
// ============================================================================
//
// A real, no-hardware on-ramp: the app downloads a genuine full-memory image
// (a public Windows 10 x64 capture), verifies it, unzips it to the app cache,
// and connects to it like any dump. Progress is polled via `demo_progress`.

const DEMO_NAME: &str = "Windows 10 x64 memory image";
const DEMO_URL: &str = "https://www.osforensics.com/downloads/WinDump.zip";
const DEMO_SIZE: u64 = 1_720_761_683;
// SHA-256 of the downloaded .zip (verified: unzips to WinDump.mem, a Win10 x64
// image vmm.dll parses — 136 processes). Empty = integrity check skipped.
const DEMO_SHA256: &str = "fad503f48f04b675b4e9285fbb63387ee4ded2a87a86ec38356bd446988d66f4";
const DEMO_DESC: &str =
    "A genuine full-memory capture of a Windows 10 x64 system (OSForensics public sample). \
     Downloaded, verified, and unzipped locally, then analyzed like any dump — no hardware needed.";

#[derive(Clone, serde::Serialize)]
struct DemoState {
    /// idle | downloading | extracting | verifying | done | error
    phase: &'static str,
    downloaded: u64,
    total: u64,
    message: String,
    /// Absolute path to the extracted dump once phase == "done".
    path: String,
}

impl DemoState {
    const fn new() -> Self {
        Self { phase: "idle", downloaded: 0, total: 0, message: String::new(), path: String::new() }
    }
}

static DEMO: Mutex<DemoState> = Mutex::new(DemoState::new());

/// Lock the demo state, recovering the guard even if a previous holder panicked.
/// A poisoned lock must never permanently wedge the feature (it would otherwise
/// leave `phase` stuck and block every retry).
fn demo_guard() -> std::sync::MutexGuard<'static, DemoState> {
    DEMO.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

fn demo_set(phase: &'static str, message: impl Into<String>) {
    let mut s = demo_guard();
    s.phase = phase;
    s.message = message.into();
}

fn demo_fail(message: impl Into<String>) {
    let mut s = demo_guard();
    s.phase = "error";
    s.message = message.into();
}

#[derive(serde::Serialize)]
struct DemoManifest {
    name: &'static str,
    url: &'static str,
    size: u64,
    description: &'static str,
}

/// Tauri command: static info about the demo image, for the confirm dialog.
#[tauri::command]
fn get_demo_manifest() -> DemoManifest {
    DemoManifest { name: DEMO_NAME, url: DEMO_URL, size: DEMO_SIZE, description: DEMO_DESC }
}

/// Tauri command: current download/extract progress snapshot.
#[tauri::command]
fn demo_progress() -> DemoState {
    demo_guard().clone()
}

/// Tauri command: start fetching the demo dump. Returns immediately; the work
/// runs on a background thread and is tracked via `demo_progress`. A restart
/// re-downloads from the beginning (there is no partial-resume).
#[tauri::command]
fn download_demo(app: tauri::AppHandle) -> Result<(), String> {
    {
        let mut s = demo_guard();
        // Already in flight — don't start a second download.
        if matches!(s.phase, "downloading" | "extracting" | "verifying") {
            return Ok(());
        }
        *s = DemoState { phase: "downloading", downloaded: 0, total: DEMO_SIZE, message: "Starting…".into(), path: String::new() };
    }

    use tauri::Manager;
    let cache_dir = app
        .path()
        .app_cache_dir()
        .map_err(|e| e.to_string())?
        .join("demo");

    std::thread::spawn(move || {
        // A panic in the worker would otherwise leave `phase` stuck at
        // "downloading" and block every retry — turn it into a recoverable error.
        let outcome = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            run_demo_download(&cache_dir)
        }));
        match outcome {
            Ok(Ok(())) => {}
            Ok(Err(e)) => demo_fail(e),
            Err(_) => demo_fail("the download crashed unexpectedly — please try again".to_string()),
        }
    });

    Ok(())
}

fn run_demo_download(cache_dir: &std::path::Path) -> Result<(), String> {
    use std::fs::File;
    use std::io::{Read, Write};
    use sha2::{Digest, Sha256};

    std::fs::create_dir_all(cache_dir).map_err(|e| format!("cache dir: {e}"))?;

    // Fast path: a previously extracted dump is still on disk AND the right size.
    // The marker stores "<path>\n<byte-len>"; a size mismatch (truncation/corruption
    // after extraction) falls through to a clean re-download instead of reusing a bad file.
    let marker = cache_dir.join("demo-dump.txt");
    if let Ok(contents) = std::fs::read_to_string(&marker) {
        let mut lines = contents.lines();
        let prev = lines.next().unwrap_or("").trim();
        let want_len: Option<u64> = lines.next().and_then(|l| l.trim().parse().ok());
        if !prev.is_empty() {
            let len_ok = match (want_len, std::fs::metadata(prev)) {
                (Some(want), Ok(m)) => m.len() == want,
                (None, Ok(_)) => true, // legacy marker without a stored size: accept if present
                _ => false,
            };
            if len_ok {
                let mut s = demo_guard();
                *s = DemoState { phase: "done", downloaded: DEMO_SIZE, total: DEMO_SIZE, message: "Ready".into(), path: prev.to_string() };
                return Ok(());
            }
        }
    }

    // 1) Download the zip, hashing as we stream.
    let zip_path = cache_dir.join("download.zip");
    // Timeouts so a stalled connection or mid-stream hang eventually errors (and
    // becomes retryable) instead of wedging the worker forever. read_timeout is
    // per-read inactivity, so a slow-but-progressing download is not killed.
    let client = reqwest::blocking::Client::builder()
        .user_agent("Orpheus-Demo/1.0")
        .connect_timeout(std::time::Duration::from_secs(30))
        .read_timeout(std::time::Duration::from_secs(120))
        .build()
        .map_err(|e| format!("http client: {e}"))?;
    let mut resp = client
        .get(DEMO_URL)
        .send()
        .map_err(|e| format!("request failed: {e}"))?;
    if !resp.status().is_success() {
        return Err(format!("download failed: HTTP {}", resp.status().as_u16()));
    }
    // Guard against a missing/zero Content-Length (a 0 total would make the UI
    // progress NaN); fall back to the known size.
    let total = resp.content_length().filter(|&n| n > 0).unwrap_or(DEMO_SIZE);
    {
        let mut s = demo_guard();
        s.total = total;
        s.message = "Downloading…".into();
    }

    let mut file = File::create(&zip_path).map_err(|e| format!("create zip: {e}"))?;
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; 1 << 16];
    let mut downloaded: u64 = 0;
    loop {
        let n = resp.read(&mut buf).map_err(|e| format!("read: {e}"))?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
        file.write_all(&buf[..n]).map_err(|e| format!("write: {e}"))?;
        downloaded += n as u64;
        {
            let mut s = demo_guard();
            s.downloaded = downloaded;
            if downloaded > s.total {
                s.total = downloaded; // keep progress ≤ 100% if Content-Length understated
            }
        }
    }
    file.flush().ok();
    drop(file);

    // 2) Verify integrity.
    demo_set("verifying", "Verifying…");
    let digest = hasher.finalize();
    let hex: String = digest.iter().map(|b| format!("{b:02x}")).collect();
    if !DEMO_SHA256.is_empty() && !hex.eq_ignore_ascii_case(DEMO_SHA256) {
        let _ = std::fs::remove_file(&zip_path);
        return Err("integrity check failed — the download was corrupted. Please try again.".into());
    }

    // 3) Extract the largest file in the archive (the raw memory image).
    demo_set("extracting", "Extracting…");
    let zf = File::open(&zip_path).map_err(|e| format!("open zip: {e}"))?;
    let mut archive = zip::ZipArchive::new(zf).map_err(|e| format!("bad zip: {e}"))?;
    let mut best: Option<(usize, u64, String)> = None;
    for i in 0..archive.len() {
        let entry = archive.by_index(i).map_err(|e| format!("zip entry: {e}"))?;
        if entry.is_file() && best.as_ref().map_or(true, |b| entry.size() > b.1) {
            let fname = std::path::Path::new(entry.name())
                .file_name()
                .map(|n| n.to_string_lossy().into_owned())
                .unwrap_or_else(|| "demo.raw".to_string());
            best = Some((i, entry.size(), fname));
        }
    }
    let (idx, _, fname) = best.ok_or_else(|| "archive is empty".to_string())?;
    let extract_dir = cache_dir.join("extract");
    std::fs::create_dir_all(&extract_dir).map_err(|e| format!("extract dir: {e}"))?;
    let out_path = extract_dir.join(&fname);
    {
        let mut entry = archive.by_index(idx).map_err(|e| format!("zip entry: {e}"))?;
        let mut out = File::create(&out_path).map_err(|e| format!("create dump: {e}"))?;
        std::io::copy(&mut entry, &mut out).map_err(|e| format!("extract: {e}"))?;
    }

    // Free the 1.7 GB zip now that the image is on disk.
    let _ = std::fs::remove_file(&zip_path);

    let out_str = out_path.to_string_lossy().into_owned();
    // Record the extracted size alongside the path so the fast path can detect
    // later truncation/corruption and re-download instead of reusing a bad file.
    let extracted_len = std::fs::metadata(&out_path).map(|m| m.len()).unwrap_or(0);
    let _ = std::fs::write(&marker, format!("{out_str}\n{extracted_len}"));

    {
        let mut s = demo_guard();
        *s = DemoState { phase: "done", downloaded: total, total, message: "Ready".into(), path: out_str };
    }
    Ok(())
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    init_backend();

    // Safety net: shutdown when run() returns, regardless of how it exits
    let _guard = ShutdownGuard;

    let app = tauri::Builder::default()
        .invoke_handler(tauri::generate_handler![get_api_key, detect_mcp_clients, install_mcp_config, get_bridge_path, get_demo_manifest, download_demo, demo_progress])
        .build(tauri::generate_context!())
        .expect("error building tauri application");

    app.run(|_handle, event| {
        if let tauri::RunEvent::ExitRequested { .. } = &event {
            do_shutdown();
        }
    });
}
