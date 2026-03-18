param(
    [string]$VcpkgPath = "C:\vcpkg"
)

$ErrorActionPreference = "Stop"

function Title  ($msg) { Write-Host "" ; Write-Host $msg -ForegroundColor Cyan }
function OK     ($msg) { Write-Host "  [OK]  $msg" -ForegroundColor Green }
function Info   ($msg) { Write-Host "  [..]  $msg" -ForegroundColor DarkGray }
function Warn   ($msg) { Write-Host "  [!!]  $msg" -ForegroundColor Yellow }
function Fail   ($msg) { Write-Host "  [XX]  $msg" -ForegroundColor Red ; Read-Host "Press Enter to exit" ; exit 1 }
function Step   ($msg) { Write-Host "  -->  $msg"  -ForegroundColor White }

Clear-Host
Write-Host ""
Write-Host "  ============================================" -ForegroundColor DarkGray
Write-Host "   WallpaperMon  -  Setup and Build"           -ForegroundColor White
Write-Host "  ============================================" -ForegroundColor DarkGray
Write-Host ""

# -- 0. Must run from the project folder ---------------------
if (-not (Test-Path ".\sysmon.cpp")) {
    Fail "Run this script from inside the wallpapermon_cpp folder (where sysmon.cpp lives)."
}
$ProjectDir = (Get-Location).Path

# -- 1. Admin check ------------------------------------------
Title "Checking permissions..."
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Warn "Not running as Administrator. Some steps may fail."
} else {
    OK "Running as Administrator."
}

# -- 2. Find cmake using vswhere (works for any VS version) --
Title "Checking build tools..."

$cmakeExe = $null

# First try PATH (works if user already has cmake in PATH)
$cmakeInPath = Get-Command cmake -ErrorAction SilentlyContinue
if ($cmakeInPath) {
    $cmakeExe = $cmakeInPath.Source
    OK "cmake found in PATH: $cmakeExe"
}

# If not in PATH, use vswhere to locate the VS install dir,
# then search it for cmake.exe regardless of VS version number
if (-not $cmakeExe) {
    $vsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vsWhere)) {
        $vsWhere = "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
    }

    if (Test-Path $vsWhere) {
        Info "Using vswhere to locate Visual Studio install..."

        # Get all VS install paths (covers 2019, 2022, 2026, any future version)
        $vsInstalls = & $vsWhere -all -property installationPath 2>$null
        foreach ($vsDir in $vsInstalls) {
            if (-not $vsDir) { continue }
            Info "Searching in: $vsDir"
            $found = Get-ChildItem -Path $vsDir -Filter "cmake.exe" -Recurse -ErrorAction SilentlyContinue |
                     Where-Object { $_.FullName -notlike "*Linux*" -and $_.FullName -notlike "*arm*" } |
                     Select-Object -First 1
            if ($found) {
                $cmakeExe = $found.FullName
                OK "cmake found via vswhere: $cmakeExe"
                break
            }
        }
    } else {
        Warn "vswhere not found. Trying common fallback paths..."
    }
}

# Last resort: check common VS root paths for any version
if (-not $cmakeExe) {
    $vsRoots = @(
        "${env:ProgramFiles}\Microsoft Visual Studio",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio"
    )
    foreach ($root in $vsRoots) {
        if (-not (Test-Path $root)) { continue }
        $found = Get-ChildItem -Path $root -Filter "cmake.exe" -Recurse -ErrorAction SilentlyContinue |
                 Where-Object { $_.FullName -notlike "*Linux*" -and $_.FullName -notlike "*arm*" } |
                 Select-Object -First 1
        if ($found) {
            $cmakeExe = $found.FullName
            OK "cmake found via folder scan: $cmakeExe"
            break
        }
    }
}

if (-not $cmakeExe) {
    Fail "cmake.exe not found. In Visual Studio Installer go to Individual Components, search for 'cmake', and install 'C++ CMake tools for Windows'. Then re-run this script."
}

# Add cmake dir to PATH for this session so cmake calls work
$cmakeDir = Split-Path $cmakeExe
$env:PATH = "$cmakeDir;$env:PATH"

# -- 3. Check for MSVC (C++ compiler) -----------------------
$vsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vsWhere)) {
    $vsWhere = "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
}
if (Test-Path $vsWhere) {
    $vsInstall = & $vsWhere -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
    if ($vsInstall) {
        OK "MSVC C++ toolchain found at: $vsInstall"
    } else {
        Warn "MSVC C++ tools not detected. If the build fails, open Visual Studio Installer and install 'Desktop development with C++'."
    }
}

# -- 4. GPU detection ----------------------------------------
Title "Detecting GPU..."
try {
    $gpus = Get-WmiObject Win32_VideoController | Where-Object { $_.AdapterCompatibility -notlike "*Microsoft*" }
    foreach ($g in $gpus) {
        $name = $g.Name
        if ($name -like "*NVIDIA*") {
            OK "NVIDIA GPU detected: $name"
            Info "NVML will be loaded automatically at runtime."
        } elseif ($name -like "*AMD*" -or $name -like "*Radeon*") {
            OK "GPU detected: $name (AMD - GPU stats show 0%, not counted in threshold)"
        } elseif ($name -like "*Intel*") {
            OK "GPU detected: $name (Intel - GPU stats show 0%, not counted in threshold)"
        } else {
            Info "GPU: $name"
        }
    }
} catch {
    Warn "Could not query GPU info. Continuing anyway."
}

# -- 5. Git check --------------------------------------------
Title "Checking for Git..."
$git = Get-Command git -ErrorAction SilentlyContinue
if (-not $git) {
    Fail "Git is not installed. Download it from https://git-scm.com and re-run this script."
}
OK "Git found: $($git.Source)"

# -- 6. vcpkg install / verify -------------------------------
Title "Setting up vcpkg..."

if (Test-Path "$VcpkgPath\vcpkg.exe") {
    OK "vcpkg already installed at $VcpkgPath"
} else {
    Step "Cloning vcpkg into $VcpkgPath ..."
    if (Test-Path $VcpkgPath) { Remove-Item $VcpkgPath -Recurse -Force }
    & git clone https://github.com/microsoft/vcpkg.git $VcpkgPath
    if ($LASTEXITCODE -ne 0) { Fail "Git clone failed. Check your internet connection." }

    Step "Bootstrapping vcpkg..."
    Push-Location $VcpkgPath
    & .\bootstrap-vcpkg.bat -disableMetrics
    Pop-Location

    if (-not (Test-Path "$VcpkgPath\vcpkg.exe")) { Fail "vcpkg bootstrap failed." }
    OK "vcpkg bootstrapped successfully."
}

Step "Integrating vcpkg with Visual Studio..."
& "$VcpkgPath\vcpkg.exe" integrate install
if ($LASTEXITCODE -ne 0) {
    Warn "vcpkg integrate returned non-zero. Try running as Administrator."
} else {
    OK "vcpkg integrated with Visual Studio."
}

# -- 7. Install packages -------------------------------------
Title "Installing packages..."

$packages = @("cpp-httplib:x64-windows", "nlohmann-json:x64-windows")
foreach ($pkg in $packages) {
    $pkgShort = $pkg.Split(":")[0]

    # Capture both stdout and stderr, suppress error on empty list
    $listOutput = ""
    try {
        $listOutput = & "$VcpkgPath\vcpkg.exe" list 2>&1
    } catch { $listOutput = "" }

    $alreadyInstalled = ($listOutput | Out-String) -match $pkgShort

    if ($alreadyInstalled) {
        OK "$pkgShort already installed - skipping."
    } else {
        Step "Installing $pkg ..."
        & "$VcpkgPath\vcpkg.exe" install $pkg
        if ($LASTEXITCODE -ne 0) { Fail "Failed to install $pkg." }
        OK "$pkg installed."
    }
}

# -- 8. CMake configure --------------------------------------
Title "Configuring project with CMake..."
$toolchain = "$VcpkgPath\scripts\buildsystems\vcpkg.cmake"

if (-not (Test-Path $toolchain)) {
    Fail "vcpkg toolchain file not found at: $toolchain"
}

$buildDir = "$ProjectDir\build"
if (Test-Path $buildDir) {
    Info "Removing old build directory..."
    Remove-Item $buildDir -Recurse -Force
}

Step "Running cmake configure..."
& $cmakeExe -B "$buildDir" -S "$ProjectDir" `
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
    "-DCMAKE_BUILD_TYPE=Release"

if ($LASTEXITCODE -ne 0) { Fail "CMake configure failed. See output above." }
OK "CMake configure complete."

# -- 9. Build ------------------------------------------------
Title "Building sysmon.exe..."
Step "Compiling (this may take a minute)..."

& $cmakeExe --build "$buildDir" --config Release

if ($LASTEXITCODE -ne 0) { Fail "Build failed. See output above." }

$exePath = "$buildDir\Release\sysmon.exe"
if (-not (Test-Path $exePath)) {
    Fail "Build reported success but sysmon.exe was not found. Check output above."
}
OK "Build complete!"

# -- 10. Copy exe to dist folder -----------------------------
Title "Copying sysmon.exe to dist..."
$distDir = "$ProjectDir\dist"
if (-not (Test-Path $distDir)) { New-Item -ItemType Directory -Path $distDir | Out-Null }
Copy-Item $exePath "$distDir\sysmon.exe" -Force
OK "sysmon.exe copied to: $distDir"

# -- 11. Auto-start on boot ----------------------------------
Title "Auto-start on boot (optional)..."
$answer = Read-Host "  Add sysmon.exe to Windows Startup so it runs on boot? (y/n)"
if ($answer -eq "y" -or $answer -eq "Y") {
    $startupFolder = [Environment]::GetFolderPath("Startup")
    $shell         = New-Object -ComObject WScript.Shell
    $shortcut      = $shell.CreateShortcut("$startupFolder\WallpaperMon.lnk")
    $shortcut.TargetPath       = "$distDir\sysmon.exe"
    $shortcut.WorkingDirectory = $distDir
    $shortcut.Description      = "WallpaperMon system monitor"
    $shortcut.Save()
    OK "Shortcut added to Startup folder."
} else {
    Info "Skipped. You can manually add a shortcut to dist\sysmon.exe in your Startup folder later."
}

# -- 12. Launch ----------------------------------------------
Title "Launch WallpaperMon..."
$answer2 = Read-Host "  Start sysmon.exe now? (y/n)"
if ($answer2 -eq "y" -or $answer2 -eq "Y") {
    Start-Process "$distDir\sysmon.exe"
    OK "sysmon.exe launched. Check your system tray (bottom-right, click ^ if needed)."
}

# -- Done ----------------------------------------------------
Write-Host ""
Write-Host "  ============================================" -ForegroundColor DarkGray
Write-Host "   All done! Next steps:"                       -ForegroundColor White
Write-Host "  ============================================" -ForegroundColor DarkGray
Write-Host ""
Write-Host "  1. Open dist\wallpapermon.html in your browser"        -ForegroundColor White
Write-Host "  2. Pick your idle and high-load wallpapers"            -ForegroundColor White
Write-Host "  3. Hit Start Monitoring"                                -ForegroundColor White
Write-Host "  4. Load dist\wallpapermon.html into Wallpaper Engine"  -ForegroundColor White
Write-Host ""
Write-Host "  Settings are shared between the browser and Wallpaper Engine via the server." -ForegroundColor DarkGray
Write-Host "  Open dist\wallpapermon.html in a browser for live stats and the state machine countdown." -ForegroundColor DarkGray
Write-Host ""
Read-Host "Press Enter to close"
