# WallpaperMon

A dynamic desktop wallpaper system that monitors your PC's real-time performance and automatically switches wallpapers when the system is under heavy load. Built on a C++ companion server and a self-contained HTML/JS frontend designed for Wallpaper Engine.

---

## How It Works

A lightweight C++ background process (`sysmon.exe`) polls system metrics at a configurable interval (default 3 seconds) and exposes them over a local HTTP server on port `8765`. The HTML frontend (`wallpapermon.html`) polls this server and displays a heads-up display (HUD) of live stats as a desktop wallpaper. When sustained high load is detected, the wallpaper switches automatically.

### Wallpaper Switch Logic

The switch uses a hysteresis state machine to avoid flickering:

- **Trigger:** 2 or more tracked components exceed the threshold for **3 consecutive polls** (configurable interval — ~9 seconds at the 3s default)
- **Recover:** Same rule in reverse — 3 consecutive polls below threshold before switching back
- **Tracked components:** CPU, GPU, RAM, Disk I/O, and VRAM (if a dedicated NVIDIA GPU is present)
- **Info-only (not tracked):** SSD storage usage, CPU temperature, GPU temperature

---

## Features

- Live HUD with stat bars for: CPU, GPU, VRAM, RAM, Disk I/O, SSD usage, CPU °C, GPU °C
- Automatic wallpaper switching based on sustained load
- Fully customisable appearance (colors, opacity, font size, clock size, bar dimensions, clock corner)
- Settings persist server-side and sync between browser and Wallpaper Engine automatically
- Clock with date display, moveable to any corner
- NVIDIA GPU support via NVML (utilisation + temperature + VRAM)
- Non-NVIDIA GPU support via Windows PDH GPU Engine counter
- CPU temperature via Windows PDH Thermal Zone counter
- Hot-reload: editing `wallpapermon.html` reloads Wallpaper Engine automatically
- Configurable poll interval (1–30 seconds, default 3s) — adjustable from the setup screen
- Single-instance enforcement (named Win32 mutex)
- System tray icon with status tooltip and right-click menu
- No console window, no installer, no external runtime dependencies beyond MSVC CRT

---

## Requirements

| Requirement | Notes |
|---|---|
| Windows 10 / 11 | 64-bit |
| Visual Studio 2022 | MSVC C++ toolchain required |
| CMake | Bundled with VS — install via VS Installer → Individual Components → "C++ CMake tools for Windows" |
| vcpkg | Installed automatically by `setup.ps1` if not present |
| Wallpaper Engine | Steam — required for desktop wallpaper mode |

> **NVIDIA GPU (optional):** If an NVIDIA GPU is present, NVML is loaded automatically at runtime from the standard NVIDIA driver. No separate installation needed. GPU utilisation, temperature, and VRAM are read via NVML. On non-NVIDIA systems, GPU utilisation is read via PDH (works on AMD and Intel); temperature and VRAM are unavailable.

---

## Project Structure

```
wallpaper-engine-v2/
├── sysmon.cpp               # C++ backend — all metrics, HTTP server, tray icon
├── CMakeLists.txt           # Build configuration (MSVC, Release, /O2 /GL /LTCG)
├── setup.ps1                # One-click build and setup script
├── sysmon.exe               # Compiled backend (output of build)
├── wallpapermon.html        # Frontend wallpaper — point Wallpaper Engine here
├── project.json             # Wallpaper Engine project descriptor
├── launch.bat               # Convenience launcher (starts server + opens HTML)
├── brotlicommon.dll         # Runtime dependency of cpp-httplib (vcpkg)
├── brotlidec.dll
├── brotlienc.dll
├── config.json              # Auto-generated: threshold, poll interval + wallpaper paths
├── appearance.json          # Auto-generated: HUD appearance settings
├── resources/
│   ├── icon.ico             # Application icon
│   └── sysmon.rc            # Windows resource file (embeds icon into exe)
└── wallpapers/
    ├── idle.<ext>           # Saved idle wallpaper (any format: jpg, png, webp, etc.)
    └── high.<ext>           # Saved high-load wallpaper
```

---

## Building

### Option A — Automated (recommended)

Run the setup script from the project root. It will install vcpkg, install dependencies, configure CMake, build, and copy the exe to the project root.

```powershell
.\setup.ps1
```

To use a custom vcpkg location:

```powershell
.\setup.ps1 -VcpkgPath "D:\tools\vcpkg"
```

### Option B — Manual

```powershell
# 1. Install vcpkg dependencies
vcpkg install cpp-httplib:x64-windows nlohmann-json:x64-windows

# 2. Configure
cmake -B build -S . `
  -DCMAKE_TOOLCHAIN_FILE="C:\vcpkg\scripts\buildsystems\vcpkg.cmake" `
  -DCMAKE_BUILD_TYPE=Release

# 3. Build
cmake --build build --config Release

# 4. Copy to dist
Copy-Item build\Release\sysmon.exe sysmon.exe -Force
```

---

## First Run

1. Start `sysmon.exe` — it runs silently. Look for the tray icon in the bottom-right taskbar (click `^` to expand if hidden).
2. Open `wallpapermon.html` in your browser.
3. On the setup screen:
   - Upload your **idle wallpaper** (shown during normal use)
   - Upload your **high-load wallpaper** (shown during heavy load)
   - Set your **trigger threshold** (default 70%)
   - Set your **poll interval** (default 3s — how often metrics are sampled)
   - Click **Start Monitoring**
4. Wallpapers are saved to `wallpapers\` on the server for persistence. Any image format is supported (jpg, png, webp, gif, bmp).

### Auto-start on Boot

The `setup.ps1` script offers to add a startup shortcut automatically. To do it manually:

1. Press `Win + R`, type `shell:startup`, press Enter
2. Create a shortcut to `sysmon.exe` in that folder

---

## Wallpaper Engine Setup

1. Open Wallpaper Engine
2. Click the folder icon → **Open Wallpaper from Disk**
3. Navigate to the project root folder and select `wallpapermon.html`
4. Wallpaper Engine will recognise it as a Web type via `project.json`

When running inside Wallpaper Engine:
- The setup overlay and settings button are hidden automatically
- The state machine countdown panel is hidden
- Alert banners (wallpaper switch notifications) are suppressed
- The HUD and clock are always visible
- The settings button reappears when opened in a browser

### Appearance Settings (Wallpaper Engine Sidebar)

The WE sidebar exposes four quick properties: **Text Color**, **Text Opacity**, **Bar Color**, **Bar Opacity**. These sync with the in-page settings panel.

For full control (font size, clock size, bar dimensions, clock position) open `wallpapermon.html` in a browser and use the **⚙ Settings** panel. All settings are saved to `appearance.json` on the server and loaded by both the browser and Wallpaper Engine on startup.

---

## HUD Reference

| Bar | Source | Included in threshold |
|---|---|---|
| CPU | PDH `\Processor(_Total)\% Processor Time` | Yes |
| GPU | NVML (NVIDIA) or PDH GPU Engine (all GPUs) | Yes |
| VRAM | NVML `nvmlDeviceGetMemoryInfo` | Yes (NVIDIA only) |
| RAM | `GlobalMemoryStatusEx` | Yes |
| DISK | PDH `\PhysicalDisk(_Total)\% Disk Time` | Yes |
| SSD | `GetDiskFreeSpaceExW` on C:\ | No — info only |
| CPU °C | PDH `\Thermal Zone Information(*)\Temperature` (max, Kelvin→°C) | No — info only |
| GPU °C | NVML `nvmlDeviceGetTemperature` | No — info only |

**Bar colour** changes dynamically based on load relative to your threshold:
- Below threshold → your chosen bar colour
- Threshold to threshold+15% → orange
- Above threshold+15% → red

---

## Appearance Settings

Open the **⚙ Settings** panel (visible in browser, hidden in Wallpaper Engine) to customise:

| Setting | Description |
|---|---|
| Text Color | Color of all HUD labels and values (color picker or HEX input) |
| Text Opacity | Opacity of all HUD text (0–1) |
| Bar Color | Base color of stat bars when below threshold |
| Bar Opacity | Opacity of stat bars |
| Text Size | Font size for HUD stat labels and values (8–18px) |
| Clock Size | Font size for the clock and date display (8–28px) |
| Bar Width | Width of each stat bar track (40–160px) |
| Bar Height | Height of each stat bar track (2–10px) |
| Clock Position | Corner of the screen: ↖ ↗ ↙ ↘ |

All settings are saved to `dist\appearance.json` via the backend and automatically applied the next time either the browser or Wallpaper Engine loads the page.

---

## API Reference

All endpoints are on `http://localhost:8765`. CORS is enabled for all origins.

| Method | Endpoint | Description |
|---|---|---|
| GET | `/stats` | Live metrics: cpu, gpu, vram, memory, disk_io, disk, cpu_temp, gpu_temp, state, threshold, poll_interval, consecutive counts, wallpapers_saved, gpu_available, vram_available |
| GET | `/status` | State machine detail: consecutive counts, seconds until next switch |
| GET | `/wallpaper/:slot` | Serve saved wallpaper image (`slot` = `idle` or `high`) |
| POST | `/wallpaper/:slot?ext=jpg` | Upload and save a wallpaper image (raw binary body) |
| POST | `/config` | Update config: `{ "threshold": 75, "poll_interval": 3 }` |
| GET | `/appearance` | Read saved appearance settings as JSON |
| POST | `/appearance` | Save appearance settings (full `appear` object as JSON) |
| GET | `/version` | Returns `last_write_time` of `wallpapermon.html` for hot-reload detection |

---

## Hot Reload

Any time `wallpapermon.html` is modified, Wallpaper Engine reloads it automatically within 3 seconds. The frontend polls `/version` every 3 seconds and calls `location.reload()` when the file's modification time changes.

This means you can edit the HTML file, save, and see the result in Wallpaper Engine without touching WE at all.

---

## Tray Icon

Right-click the tray icon for:
- Current state and CPU/RAM stats
- **Reload config** — re-reads `config.json` from disk (useful if you manually edit it)
- **Exit** — gracefully shuts down the server and all threads

---

## Troubleshooting

**Server not connecting**
- Make sure `sysmon.exe` is running (check the system tray)
- Ensure nothing else is using port `8765`
- Windows Firewall: `sysmon.exe` only binds to `localhost` so no inbound rule is needed

**HUD not visible in Wallpaper Engine**
- Confirm `sysmon.exe` is running before WE loads the wallpaper
- The HUD only appears after a successful `/stats` response

**GPU showing 0%**
- NVIDIA: driver must be installed; NVML loads automatically from the driver
- AMD/Intel: uses PDH GPU Engine counter which requires Windows 10 1903 or later

**VRAM bar not showing**
- VRAM is only available on NVIDIA GPUs via NVML; hidden automatically on all other systems

**Multiple instances**
- A named Win32 mutex (`WallpaperMonSingleInstance`) prevents this; if `sysmon.exe` is already running, a second launch exits immediately
