// sysmon.cpp — WallpaperMon C++ companion server
//
// Build (MSVC + vcpkg):
//   cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=[vcpkg]/scripts/buildsystems/vcpkg.cmake
//   cmake --build build --config Release
//
// Required vcpkg packages:
//   vcpkg install cpp-httplib nlohmann-json

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#define IDI_APP_ICON MAKEINTRESOURCEW(101)
#include <shellapi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "shell32.lib")

namespace fs = std::filesystem;
using json   = nlohmann::json;

// ─────────────────────────────────────────────────────────────────────────────
//  NVML — dynamic, zero hard dependency
// ─────────────────────────────────────────────────────────────────────────────
#define NVML_SUCCESS 0
struct nvmlUtilization_t { unsigned int gpu, memory; };
struct nvmlMemory_t     { unsigned long long total, free, used; };
using FnNvmlInit        = int(*)();
using FnNvmlShutdown    = int(*)();
using FnNvmlGetHandle   = int(*)(unsigned int, void**);
using FnNvmlGetUtil     = int(*)(void*, nvmlUtilization_t*);
using FnNvmlGetTemp     = int(*)(void*, int, unsigned int*);
using FnNvmlGetMemInfo  = int(*)(void*, nvmlMemory_t*);
#define NVML_TEMPERATURE_GPU 0

// ─────────────────────────────────────────────────────────────────────────────
//  Constants
// ─────────────────────────────────────────────────────────────────────────────
constexpr int  POLL_S_DEFAULT = 3; // default seconds between each stat sample
constexpr int  CONSEC_REQ  = 3;    // consecutive polls to trigger switch (3×10 = 30s)
constexpr int  PORT        = 8765;
constexpr UINT WM_TRAY     = WM_USER + 1;
constexpr UINT IDM_RELOAD  = 3001;
constexpr UINT IDM_EXIT    = 3002;

// ─────────────────────────────────────────────────────────────────────────────
//  Shared state  (all access under g_mtx except g_running)
// ─────────────────────────────────────────────────────────────────────────────
struct State {
    double cpu = 0, gpu = 0, memory = 0, disk = 0, disk_io = 0;
    double vram = -1.0;            // % of VRAM used, -1 = unavailable
    double cpu_temp = -1.0, gpu_temp = -1.0;  // °C, -1 = unavailable
    bool   high_load        = false;
    int    consecutive_hot  = 0;   // consecutive polls above threshold
    int    consecutive_cool = 0;   // consecutive polls below threshold
    int    threshold        = 70;
    int    poll_interval    = POLL_S_DEFAULT; // seconds between stat samples
    bool   wp_saved         = false;
    bool   gpu_avail        = false;
    bool   vram_avail       = false;
    std::string idle_wp_path;
    std::string high_wp_path;
};

std::mutex        g_mtx;
State             g_s;
std::string       g_exe_dir;
std::atomic<bool> g_running{true};

// NVML runtime handles
HMODULE         g_nvml_dll         = nullptr;
FnNvmlGetHandle g_nvml_get_handle  = nullptr;
FnNvmlGetUtil   g_nvml_get_util    = nullptr;
FnNvmlGetTemp   g_nvml_get_temp    = nullptr;
FnNvmlGetMemInfo g_nvml_get_mem_info = nullptr;
void*           g_nvml_dev         = nullptr;

// PDH handles for CPU and GPU
PDH_HQUERY   g_pdh_query      = nullptr;
PDH_HCOUNTER g_cpu_counter    = nullptr;
PDH_HCOUNTER g_disk_io_counter = nullptr;

PDH_HQUERY   g_gpu_pdh_query   = nullptr;
PDH_HCOUNTER g_gpu_pdh_counter = nullptr;

PDH_HQUERY   g_temp_query      = nullptr;
PDH_HCOUNTER g_temp_counter    = nullptr;

// Windows objects
HWND           g_hwnd = nullptr;
NOTIFYICONDATAW g_nid  = {};
httplib::Server g_svr;

// ─────────────────────────────────────────────────────────────────────────────
//  Config  (call with g_mtx held, or single-threaded startup/shutdown)
// ─────────────────────────────────────────────────────────────────────────────
static std::string cfg_path() { return g_exe_dir + "\\config.json"; }

static void save_config() {
    try {
        json j;
        j["threshold"]      = g_s.threshold;
        j["poll_interval"]  = g_s.poll_interval;
        j["idle_wallpaper"] = g_s.idle_wp_path;
        j["high_wallpaper"] = g_s.high_wp_path;
        std::ofstream(cfg_path()) << j.dump(2);
    } catch (...) {}
}

static void load_config() {
    try {
        if (!fs::exists(cfg_path())) return;
        std::ifstream f(cfg_path());
        json j = json::parse(f);
        if (j.contains("threshold"))      g_s.threshold      = j["threshold"].get<int>();
        if (j.contains("poll_interval"))  g_s.poll_interval  = std::clamp(j["poll_interval"].get<int>(), 1, 60);
        if (j.contains("idle_wallpaper")) g_s.idle_wp_path   = j["idle_wallpaper"].get<std::string>();
        if (j.contains("high_wallpaper")) g_s.high_wp_path   = j["high_wallpaper"].get<std::string>();
    } catch (...) {}
}

// ─────────────────────────────────────────────────────────────────────────────
//  NVML init / shutdown
// ─────────────────────────────────────────────────────────────────────────────
static bool init_nvml() {
    g_nvml_dll = LoadLibraryA("nvml.dll");
    if (!g_nvml_dll) return false;

    // Prefer the versioned symbol, fall back to legacy
    auto init_fn = (FnNvmlInit)GetProcAddress(g_nvml_dll, "nvmlInit_v2");
    if (!init_fn) init_fn = (FnNvmlInit)GetProcAddress(g_nvml_dll, "nvmlInit");
    if (!init_fn || init_fn() != NVML_SUCCESS) {
        FreeLibrary(g_nvml_dll); g_nvml_dll = nullptr; return false;
    }

    g_nvml_get_handle = (FnNvmlGetHandle)GetProcAddress(g_nvml_dll, "nvmlDeviceGetHandleByIndex_v2");
    if (!g_nvml_get_handle)
        g_nvml_get_handle = (FnNvmlGetHandle)GetProcAddress(g_nvml_dll, "nvmlDeviceGetHandleByIndex");
    g_nvml_get_util     = (FnNvmlGetUtil)GetProcAddress(g_nvml_dll, "nvmlDeviceGetUtilizationRates");
    g_nvml_get_temp     = (FnNvmlGetTemp)GetProcAddress(g_nvml_dll, "nvmlDeviceGetTemperature");
    g_nvml_get_mem_info = (FnNvmlGetMemInfo)GetProcAddress(g_nvml_dll, "nvmlDeviceGetMemoryInfo");

    if (!g_nvml_get_handle || !g_nvml_get_util) {
        FreeLibrary(g_nvml_dll); g_nvml_dll = nullptr; return false;
    }
    if (g_nvml_get_handle(0, &g_nvml_dev) != NVML_SUCCESS) {
        FreeLibrary(g_nvml_dll); g_nvml_dll = nullptr; return false;
    }
    return true;
}

static void shutdown_nvml() {
    if (!g_nvml_dll) return;
    auto fn = (FnNvmlShutdown)GetProcAddress(g_nvml_dll, "nvmlShutdown");
    if (fn) fn();
    FreeLibrary(g_nvml_dll);
    g_nvml_dll = nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
//  PDH init
// ─────────────────────────────────────────────────────────────────────────────
static bool init_pdh() {
    if (PdhOpenQuery(nullptr, 0, &g_pdh_query) != ERROR_SUCCESS) return false;
    PdhAddEnglishCounterW(
        g_pdh_query,
        L"\\Processor(_Total)\\% Processor Time",
        0, &g_cpu_counter);
    PdhAddEnglishCounterW(
        g_pdh_query,
        L"\\PhysicalDisk(_Total)\\% Disk Time",
        0, &g_disk_io_counter);
    PdhCollectQueryData(g_pdh_query); // seed baseline reading (first result is always 0)
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  PDH GPU init  (fallback for non-NVIDIA — works on AMD, Intel, any GPU)
// ─────────────────────────────────────────────────────────────────────────────
static bool init_gpu_pdh() {
    if (PdhOpenQuery(nullptr, 0, &g_gpu_pdh_query) != ERROR_SUCCESS) return false;
    // Wildcard matches all processes/engines of type 3D; we sum them for total GPU load.
    PDH_STATUS s = PdhAddEnglishCounterW(
        g_gpu_pdh_query,
        L"\\GPU Engine(*engtype_3D)\\Utilization Percentage",
        0, &g_gpu_pdh_counter);
    if (s != ERROR_SUCCESS) {
        PdhCloseQuery(g_gpu_pdh_query);
        g_gpu_pdh_query = nullptr;
        return false;
    }
    PdhCollectQueryData(g_gpu_pdh_query); // seed baseline
    return true;
}

static double read_gpu_pdh() {
    if (!g_gpu_pdh_query) return 0.0;
    PdhCollectQueryData(g_gpu_pdh_query);

    DWORD bufSize = 0, count = 0;
    // First call to get required buffer size
    PdhGetFormattedCounterArrayW(g_gpu_pdh_counter, PDH_FMT_DOUBLE, &bufSize, &count, nullptr);
    if (bufSize == 0) return 0.0;

    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items(bufSize / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) + 1);
    PDH_STATUS s = PdhGetFormattedCounterArrayW(
        g_gpu_pdh_counter, PDH_FMT_DOUBLE, &bufSize, &count,
        items.data());
    if (s != ERROR_SUCCESS) return 0.0;

    double total = 0.0;
    for (DWORD i = 0; i < count; ++i) {
        if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA ||
            items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
            total += items[i].FmtValue.doubleValue;
    }
    return std::clamp(total, 0.0, 100.0);
}

// ─────────────────────────────────────────────────────────────────────────────
//  Read individual metrics
// ─────────────────────────────────────────────────────────────────────────────
static double read_cpu() {
    PdhCollectQueryData(g_pdh_query);
    PDH_FMT_COUNTERVALUE v;
    if (PdhGetFormattedCounterValue(g_cpu_counter, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS)
        return std::clamp(v.doubleValue, 0.0, 100.0);
    return 0.0;
}

static double read_disk_io() {
    // Shares the same PDH query/collect as read_cpu() — call after read_cpu()
    PDH_FMT_COUNTERVALUE v;
    if (PdhGetFormattedCounterValue(g_disk_io_counter, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS)
        return std::clamp(v.doubleValue, 0.0, 100.0);
    return 0.0;
}

static double read_memory() {
    MEMORYSTATUSEX ms{ sizeof(ms) };
    return GlobalMemoryStatusEx(&ms) ? (double)ms.dwMemoryLoad : 0.0;
}

static double read_disk() {
    ULARGE_INTEGER free_b{}, total_b{};
    if (!GetDiskFreeSpaceExW(L"C:\\", nullptr, &total_b, &free_b)) return 0.0;
    if (total_b.QuadPart == 0) return 0.0;
    double used = (double)(total_b.QuadPart - free_b.QuadPart);
    return std::clamp(used / (double)total_b.QuadPart * 100.0, 0.0, 100.0);
}

static double read_gpu() {
    // Prefer NVML (NVIDIA — most accurate)
    if (g_nvml_dll && g_nvml_dev) {
        nvmlUtilization_t u{};
        if (g_nvml_get_util(g_nvml_dev, &u) == NVML_SUCCESS)
            return std::clamp((double)u.gpu, 0.0, 100.0);
    }
    // Fallback: PDH GPU Engine counter (works on AMD, Intel, any GPU)
    return read_gpu_pdh();
}

// ─────────────────────────────────────────────────────────────────────────────
//  Temperature  (info only — not part of threshold)
// ─────────────────────────────────────────────────────────────────────────────
static bool init_temp_pdh() {
    if (PdhOpenQuery(nullptr, 0, &g_temp_query) != ERROR_SUCCESS) return false;
    PDH_STATUS s = PdhAddEnglishCounterW(
        g_temp_query,
        L"\\Thermal Zone Information(*)\\Temperature",
        0, &g_temp_counter);
    if (s != ERROR_SUCCESS) {
        PdhCloseQuery(g_temp_query); g_temp_query = nullptr; return false;
    }
    PdhCollectQueryData(g_temp_query);
    return true;
}

static double read_cpu_temp() {
    if (!g_temp_query) return -1.0;
    PdhCollectQueryData(g_temp_query);

    DWORD bufSize = 0, count = 0;
    PdhGetFormattedCounterArrayW(g_temp_counter, PDH_FMT_DOUBLE, &bufSize, &count, nullptr);
    if (bufSize == 0) return -1.0;

    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items(bufSize / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) + 1);
    if (PdhGetFormattedCounterArrayW(g_temp_counter, PDH_FMT_DOUBLE, &bufSize, &count, items.data()) != ERROR_SUCCESS)
        return -1.0;

    // PDH returns Kelvin; take the max across all thermal zones as the "hottest" reading
    double max_c = -1.0;
    for (DWORD i = 0; i < count; ++i) {
        if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA ||
            items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA) {
            double c = items[i].FmtValue.doubleValue - 273.15;
            if (c > max_c) max_c = c;
        }
    }
    return max_c;
}

static double read_gpu_temp() {
    if (!g_nvml_dll || !g_nvml_dev || !g_nvml_get_temp) return -1.0;
    unsigned int t = 0;
    return (g_nvml_get_temp(g_nvml_dev, NVML_TEMPERATURE_GPU, &t) == NVML_SUCCESS)
        ? (double)t : -1.0;
}

static double read_vram() {
    if (!g_nvml_dll || !g_nvml_dev || !g_nvml_get_mem_info) return -1.0;
    nvmlMemory_t mem{};
    if (g_nvml_get_mem_info(g_nvml_dev, &mem) == NVML_SUCCESS && mem.total > 0)
        return std::clamp((double)mem.used / (double)mem.total * 100.0, 0.0, 100.0);
    return -1.0;
}

// ─────────────────────────────────────────────────────────────────────────────
//  State machine tick  (called every POLL_S seconds)
// ─────────────────────────────────────────────────────────────────────────────
static void tick_state(double cpu, double gpu, double mem, double disk, double disk_io,
                       double vram, double cpu_temp, double gpu_temp) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_s.cpu = cpu; g_s.gpu = gpu; g_s.memory = mem; g_s.disk = disk; g_s.disk_io = disk_io;
    g_s.vram = vram;
    g_s.cpu_temp = cpu_temp; g_s.gpu_temp = gpu_temp;

    // Count how many components are above threshold (disk space excluded — stats only)
    int hot = (cpu     > g_s.threshold ? 1 : 0)
            + (gpu     > g_s.threshold ? 1 : 0)
            + (mem     > g_s.threshold ? 1 : 0)
            + (disk_io > g_s.threshold ? 1 : 0)
            + (g_s.vram_avail && vram > g_s.threshold ? 1 : 0);
    bool is_hot = (hot >= 2);

    // Advance the appropriate consecutive counter, reset the other
    if (is_hot) { g_s.consecutive_hot++;  g_s.consecutive_cool = 0; }
    else        { g_s.consecutive_cool++; g_s.consecutive_hot  = 0; }

    // Hysteresis: need CONSEC_REQ consecutive polls in the same direction to flip
    if (!g_s.high_load && g_s.consecutive_hot  >= CONSEC_REQ) g_s.high_load = true;
    if ( g_s.high_load && g_s.consecutive_cool >= CONSEC_REQ) g_s.high_load = false;
}

// ─────────────────────────────────────────────────────────────────────────────
//  Stats poll thread
// ─────────────────────────────────────────────────────────────────────────────
static void update_tray_tooltip();   // forward declaration

static void poll_thread_fn() {
    while (g_running.load()) {
        double cpu     = read_cpu();      // also triggers PdhCollectQueryData
        double disk_io = read_disk_io();  // reads from same collect
        tick_state(cpu, read_gpu(), read_memory(), read_disk(), disk_io,
                   read_vram(), read_cpu_temp(), read_gpu_temp());
        update_tray_tooltip();
        // Sleep in 250ms slices so we can exit quickly and respect interval changes
        int interval;
        { std::lock_guard<std::mutex> lk(g_mtx); interval = g_s.poll_interval; }
        for (int i = 0; i < interval * 4 && g_running.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  HTTP helpers
// ─────────────────────────────────────────────────────────────────────────────
static void cors(httplib::Response& res) {
    res.set_header("Access-Control-Allow-Origin",  "*");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    res.set_header("Access-Control-Allow-Headers", "Content-Type");
}

static std::string mime(const std::string& path) {
    auto e = fs::path(path).extension().string();
    if (e == ".jpg" || e == ".jpeg") return "image/jpeg";
    if (e == ".png")  return "image/png";
    if (e == ".gif")  return "image/gif";
    if (e == ".webp") return "image/webp";
    if (e == ".bmp")  return "image/bmp";
    return "application/octet-stream";
}

// ─────────────────────────────────────────────────────────────────────────────
//  HTTP routes
// ─────────────────────────────────────────────────────────────────────────────
static void setup_routes() {
    g_svr.set_payload_max_length(64 * 1024 * 1024); // 64 MB max image upload

    // CORS preflight for all routes
    g_svr.Options(".*", [](const httplib::Request&, httplib::Response& res) {
        cors(res); res.status = 204;
    });

    // ── GET /stats ──────────────────────────────────────────────────────────
    g_svr.Get("/stats", [](const httplib::Request&, httplib::Response& res) {
        json j;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            j["cpu"]              = g_s.cpu;
            j["gpu"]              = g_s.gpu;
            j["memory"]           = g_s.memory;
            j["disk_io"]          = g_s.disk_io;
            j["disk"]             = g_s.disk;
            j["vram"]             = g_s.vram;
            j["cpu_temp"]         = g_s.cpu_temp;
            j["gpu_temp"]         = g_s.gpu_temp;
            j["state"]            = g_s.high_load ? "high_load" : "idle";
            j["consecutive_hot"]  = g_s.consecutive_hot;
            j["consecutive_cool"] = g_s.consecutive_cool;
            j["threshold"]        = g_s.threshold;
            j["poll_interval"]    = g_s.poll_interval;
            j["wallpapers_saved"] = g_s.wp_saved;
            j["gpu_available"]    = g_s.gpu_avail;
            j["vram_available"]   = g_s.vram_avail;
        }
        cors(res);
        res.set_content(j.dump(), "application/json");
    });

    // ── GET /status ─────────────────────────────────────────────────────────
    g_svr.Get("/status", [](const httplib::Request&, httplib::Response& res) {
        json j;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            j["state"]              = g_s.high_load ? "high_load" : "idle";
            j["consecutive_hot"]    = g_s.consecutive_hot;
            j["consecutive_cool"]   = g_s.consecutive_cool;
            j["threshold"]          = g_s.threshold;
            j["poll_interval_s"]    = g_s.poll_interval;
            j["consecutive_needed"] = CONSEC_REQ;
            // Seconds until the next possible state flip
            int remaining = g_s.high_load
                ? (CONSEC_REQ - g_s.consecutive_cool) * g_s.poll_interval
                : (CONSEC_REQ - g_s.consecutive_hot)  * g_s.poll_interval;
            j["seconds_until_switch"] = std::max(0, remaining);
        }
        cors(res);
        res.set_content(j.dump(), "application/json");
    });

    // ── POST /wallpaper/:slot  (raw binary body, ?ext=jpg) ──────────────────
    g_svr.Post("/wallpaper/:slot", [](const httplib::Request& req, httplib::Response& res) {
        auto slot = req.path_params.at("slot");
        if (slot != "idle" && slot != "high") {
            cors(res); res.status = 400;
            res.set_content("{\"error\":\"slot must be idle or high\"}", "application/json");
            return;
        }

        // Sanitise extension
        auto ext = req.get_param_value("ext");
        if (ext.empty()) ext = "jpg";
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        static const char* valid_exts[] = {"jpg","jpeg","png","gif","webp","bmp"};
        bool ok = false;
        for (auto* e : valid_exts) if (ext == e) { ok = true; break; }
        if (!ok) ext = "jpg";

        // Write file to wallpapers/ folder
        std::string wp_dir   = g_exe_dir + "\\wallpapers";
        fs::create_directories(wp_dir);
        std::string save_path = wp_dir + "\\" + slot + "." + ext;

        {
            std::ofstream f(save_path, std::ios::binary);
            if (!f) {
                cors(res); res.status = 500;
                res.set_content("{\"error\":\"could not write file\"}", "application/json");
                return;
            }
            f.write(req.body.data(), (std::streamsize)req.body.size());
        }

        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (slot == "idle") g_s.idle_wp_path = save_path;
            else                g_s.high_wp_path = save_path;
            g_s.wp_saved = !g_s.idle_wp_path.empty() && !g_s.high_wp_path.empty()
                         && fs::exists(g_s.idle_wp_path) && fs::exists(g_s.high_wp_path);
            save_config();
        }

        cors(res);
        res.set_content("{\"ok\":true}", "application/json");
    });

    // ── GET /wallpaper/:slot ────────────────────────────────────────────────
    g_svr.Get("/wallpaper/:slot", [](const httplib::Request& req, httplib::Response& res) {
        auto slot = req.path_params.at("slot");
        std::string path;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            path = (slot == "idle") ? g_s.idle_wp_path : g_s.high_wp_path;
        }
        if (path.empty() || !fs::exists(path)) {
            cors(res); res.status = 404; return;
        }
        std::ifstream f(path, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(f)), {});
        cors(res);
        res.set_content(body, mime(path));
    });

    // ── GET /appearance ──────────────────────────────────────────────────────
    g_svr.Get("/appearance", [](const httplib::Request&, httplib::Response& res) {
        std::string path = g_exe_dir + "\\appearance.json";
        json j;
        try {
            if (fs::exists(path)) {
                std::ifstream f(path);
                j = json::parse(f);
            }
        } catch (...) {}
        cors(res);
        res.set_content(j.dump(), "application/json");
    });

    // ── POST /appearance ─────────────────────────────────────────────────────
    g_svr.Post("/appearance", [](const httplib::Request& req, httplib::Response& res) {
        try {
            auto j = json::parse(req.body);
            std::ofstream(g_exe_dir + "\\appearance.json") << j.dump(2);
            cors(res);
            res.set_content("{\"ok\":true}", "application/json");
        } catch (...) {
            cors(res); res.status = 400;
            res.set_content("{\"error\":\"invalid json\"}", "application/json");
        }
    });

    // ── GET /version  (last-modified of wallpapermon.html for hot-reload) ──
    g_svr.Get("/version", [](const httplib::Request&, httplib::Response& res) {
        std::string html = g_exe_dir + "\\wallpapermon.html";
        json j;
        try {
            j["mtime"] = fs::exists(html)
                ? fs::last_write_time(html).time_since_epoch().count()
                : 0;
        } catch (...) { j["mtime"] = 0; }
        cors(res);
        res.set_content(j.dump(), "application/json");
    });

    // ── POST /config  { "threshold": N } ───────────────────────────────────
    g_svr.Post("/config", [](const httplib::Request& req, httplib::Response& res) {
        try {
            auto j = json::parse(req.body);
            std::lock_guard<std::mutex> lk(g_mtx);
            if (j.contains("threshold"))
                g_s.threshold = std::clamp(j["threshold"].get<int>(), 10, 100);
            if (j.contains("poll_interval"))
                g_s.poll_interval = std::clamp(j["poll_interval"].get<int>(), 1, 60);
            save_config();
            cors(res);
            res.set_content("{\"ok\":true}", "application/json");
        } catch (...) {
            cors(res); res.status = 400;
            res.set_content("{\"error\":\"invalid json\"}", "application/json");
        }
    });
}

// ─────────────────────────────────────────────────────────────────────────────
//  System tray
// ─────────────────────────────────────────────────────────────────────────────
static void update_tray_tooltip() {
    if (!g_hwnd) return;
    std::string label;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        label = g_s.high_load
            ? "WallpaperMon  —  HIGH LOAD"
            : "WallpaperMon  —  Idle  (" + std::to_string((int)g_s.cpu) + "% CPU)";
    }
    std::wstring tip(label.begin(), label.end());
    wcsncpy_s(g_nid.szTip, tip.c_str(), 127);
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void show_tray_menu() {
    POINT pt; GetCursorPos(&pt);
    HMENU hMenu = CreatePopupMenu();

    // Info line (greyed, not clickable)
    std::string info;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        info = g_s.high_load
            ? "State: HIGH LOAD  |  Consecutive cool: " + std::to_string(g_s.consecutive_cool) + "/" + std::to_string(CONSEC_REQ)
            : "State: Idle  |  CPU: " + std::to_string((int)g_s.cpu) + "%  RAM: " + std::to_string((int)g_s.memory) + "%";
    }
    std::wstring winfo(info.begin(), info.end());
    AppendMenuW(hMenu, MF_STRING | MF_GRAYED, 0, winfo.c_str());
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_RELOAD, L"Reload config");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"Exit");

    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(hMenu);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) show_tray_menu();
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_RELOAD:
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                load_config();
                g_s.wp_saved = !g_s.idle_wp_path.empty() && !g_s.high_wp_path.empty()
                             && fs::exists(g_s.idle_wp_path) && fs::exists(g_s.high_wp_path);
            }
            update_tray_tooltip();
            break;
        case IDM_EXIT:
            g_running.store(false);
            g_svr.stop();
            PostQuitMessage(0);
            break;
        }
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool create_tray(HINSTANCE hInst) {
    WNDCLASSW wc{};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"WallpaperMonTray";
    wc.hIcon         = LoadIconW(hInst, IDI_APP_ICON);
    if (!RegisterClassW(&wc)) return false;

    g_hwnd = CreateWindowW(L"WallpaperMonTray", L"WallpaperMon",
                           0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    if (!g_hwnd) return false;

    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_hwnd;
    g_nid.uID              = 1;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon            = LoadIconW(hInst, IDI_APP_ICON);
    wcscpy_s(g_nid.szTip, L"WallpaperMon — Starting…");
    return Shell_NotifyIconW(NIM_ADD, &g_nid) == TRUE;
}

// ─────────────────────────────────────────────────────────────────────────────
//  WinMain
// ─────────────────────────────────────────────────────────────────────────────
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    // ── Single-instance guard ─────────────────────────────────────────────
    HANDLE h_mutex = CreateMutexW(nullptr, TRUE, L"WallpaperMonSingleInstance");
    if (!h_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (h_mutex) CloseHandle(h_mutex);
        return 0;
    }

    // ── Resolve exe directory ──────────────────────────────────────────────
    wchar_t exe_buf[MAX_PATH];
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    g_exe_dir = fs::path(exe_buf).parent_path().string();

    // ── Load config & check saved wallpapers ──────────────────────────────
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        load_config();
        g_s.wp_saved = !g_s.idle_wp_path.empty() && !g_s.high_wp_path.empty()
                     && fs::exists(g_s.idle_wp_path) && fs::exists(g_s.high_wp_path);
    }

    // ── GPU: try NVML (NVIDIA), fall back to PDH GPU Engine counter ───────
    {
        bool gpu_ok = init_nvml();
        if (!gpu_ok) gpu_ok = init_gpu_pdh();
        std::lock_guard<std::mutex> lk(g_mtx);
        g_s.gpu_avail  = gpu_ok;
        g_s.vram_avail = (g_nvml_dll != nullptr && g_nvml_get_mem_info != nullptr);
    }

    // ── PDH (CPU counter + disk I/O) ──────────────────────────────────────
    init_pdh();

    // ── PDH (CPU temperature) ─────────────────────────────────────────────
    init_temp_pdh();

    // ── Ensure wallpapers directory exists ────────────────────────────────
    fs::create_directories(g_exe_dir + "\\wallpapers");

    // ── Start HTTP server on a background thread ─────────────────────────
    setup_routes();
    std::thread http_thread([]() { g_svr.listen("localhost", PORT); });

    // ── Start stats polling thread ────────────────────────────────────────
    std::thread poll_thread(poll_thread_fn);

    // ── Create tray icon ─────────────────────────────────────────────────
    create_tray(hInst); // non-fatal if this fails

    // ── Windows message loop (runs on main thread) ────────────────────────
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // ── Graceful shutdown ─────────────────────────────────────────────────
    g_running.store(false);
    g_svr.stop();
    if (g_pdh_query)     PdhCloseQuery(g_pdh_query);
    if (g_gpu_pdh_query) PdhCloseQuery(g_gpu_pdh_query);
    if (g_temp_query)    PdhCloseQuery(g_temp_query);
    shutdown_nvml();

    http_thread.join();
    poll_thread.join();
    ReleaseMutex(h_mutex);
    CloseHandle(h_mutex);
    return 0;
}
