// Exports, configuration, logging and the load context of resource tags.
#include "common.h"
#include "scenario.h"
#include "d3d9proxy.h"

#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <shlobj.h>  // SHGetKnownFolderPath (chooseWriteDir)
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")  // OpenProcessToken (processElevated)

#include <algorithm>
#include <cstdarg>
#include <cwctype>  // towlower (the -BveVR check in readLiveSettings)
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace bl {

static HMODULE g_self = nullptr;
static HMODULE g_realD3D9 = nullptr;
static FILE* g_log = nullptr;
static std::mutex g_logMutex;
static LARGE_INTEGER g_qpcFreq{}, g_qpcStart{};
static Config g_config;
static LoadCounters g_loadCounters;
void startSettingsAssembly();  // clrhost.cpp: the settings window inside BVE's .NET runtime

Config& config() { return g_config; }
LoadCounters& loadCounters() { return g_loadCounters; }

// ---------------- the settings file ----------------
// BVELIGHTUE_INI=<file> names the settings file: the automated tests write their own file and pass it to
// the BVE they start, so the user's bvelightue.ini is never touched. Otherwise bvelightue.ini next to this
// DLL, or its copy in the user's folder when BVE's folder cannot be written to (chooseWriteDir, loadConfig).
// Set once (loadConfig); the settings window is handed the same path (clrhost.cpp) and the file
// watched while BVE runs is this one (settingsReload).
static std::wstring g_iniPath;
const std::wstring& settingsFile() { return g_iniPath; }

struct IniStamp {
    FILETIME time{};
    ULONGLONG size = 0;
    bool valid = false;
    bool operator==(const IniStamp& o) const {
        return valid == o.valid && size == o.size && time.dwLowDateTime == o.time.dwLowDateTime &&
               time.dwHighDateTime == o.time.dwHighDateTime;
    }
};
static IniStamp iniStamp(const std::wstring& path) {
    IniStamp s;
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return s;
    s.time = a.ftLastWriteTime;
    s.size = ((ULONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    s.valid = true;
    return s;
}

// Every read of the settings file by this DLL goes through iniFileValue (iniSetting, and the export
// BveLightUE_ReadIni). The file is decoded here, not by GetPrivateProfileStringW:
// that function reads a file without a UTF-16 BOM in the system code page, so a file saved as UTF-8 by
// Notepad or VS Code with a Japanese [UE] Path came out garbled (review 2026-12-04, DLL base B1).
// Taken: UTF-16 with a BOM (what the profile functions keep Unicode in) as a whole; any other file line
// by line - UTF-8 when the line is valid UTF-8 (a UTF-8 BOM is skipped), otherwise the system code page.
// Per line because the settings window writes through WritePrivateProfileStringW (Ini.cs), which puts
// system-code-page text into such a file: a file edited by both holds both. ASCII lines read the same
// either way. The rules otherwise follow GetPrivateProfileString: names compared without case, blanks
// around names and values dropped, a value in matching quotes loses them, the first section of a name.
struct IniData {
    std::wstring path;
    IniStamp stamp;
    bool loaded = false;
    std::vector<std::wstring> sections;
    struct Entry {
        size_t section;
        std::wstring key, value;
    };
    std::vector<Entry> entries;
};
static std::mutex g_iniMutex;
static IniData g_ini;  // the file as read last time (under g_iniMutex)

static void trimBlanks(std::wstring& s) {
    const size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos) {
        s.clear();
        return;
    }
    s = s.substr(b, s.find_last_not_of(L" \t\r\n") - b + 1);
}

static std::wstring decodeIniLine(const char* p, int n) {
    if (n <= 0) return {};
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int w = MultiByteToWideChar(cp, flags, p, n, nullptr, 0);
    if (w <= 0) {
        cp = CP_ACP;
        flags = 0;
        w = MultiByteToWideChar(cp, flags, p, n, nullptr, 0);
        if (w <= 0) return {};
    }
    std::wstring s((size_t)w, L'\0');
    MultiByteToWideChar(cp, flags, p, n, s.data(), w);
    return s;
}

static void parseIniLine(IniData& d, std::wstring line) {
    trimBlanks(line);
    if (line.empty()) return;
    if (line[0] == L'[') {
        const size_t close = line.rfind(L']');
        if (close != std::wstring::npos && close > 0) {
            std::wstring name = line.substr(1, close - 1);
            trimBlanks(name);
            d.sections.push_back(std::move(name));
            return;
        }
    }
    const size_t eq = line.find(L'=');
    if (eq == std::wstring::npos || d.sections.empty()) return;  // (keys before the first section are not found by the API either)
    std::wstring key = line.substr(0, eq), value = line.substr(eq + 1);
    trimBlanks(key);
    trimBlanks(value);
    if (key.empty()) return;
    if (value.size() >= 2 && (value.front() == L'"' || value.front() == L'\'') && value.back() == value.front())
        value = value.substr(1, value.size() - 2);
    d.entries.push_back({d.sections.size() - 1, std::move(key), std::move(value)});
}

static void parseIni(IniData& d, const std::string& bytes) {
    d.sections.clear();
    d.entries.clear();
    const unsigned char* b = (const unsigned char*)bytes.data();
    const size_t n = bytes.size();
    if (n >= 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF))) {
        const bool be = b[0] == 0xFE;
        std::wstring text;
        text.reserve(n / 2);
        for (size_t i = 2; i + 1 < n; i += 2)
            text.push_back(be ? (wchar_t)((b[i] << 8) | b[i + 1]) : (wchar_t)(b[i] | (b[i + 1] << 8)));
        for (size_t start = 0; start <= text.size();) {
            size_t end = text.find(L'\n', start);
            if (end == std::wstring::npos) end = text.size();
            parseIniLine(d, text.substr(start, end - start));
            start = end + 1;
        }
        return;
    }
    size_t i = (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) ? 3 : 0;
    while (i < n) {
        size_t end = bytes.find('\n', i);
        if (end == std::string::npos) end = n;
        parseIniLine(d, decodeIniLine(bytes.data() + i, (int)(end - i)));
        i = end + 1;
    }
}

// The whole file, opened with every sharing flag (a writer must never fail because we are looking).
static bool readIniBytes(const std::wstring& path, std::string& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE && size.QuadPart >= 0 && size.QuadPart < (16 << 20);
    if (ok && size.QuadPart > 0) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) != FALSE;
        out.resize(ok ? got : 0);
    }
    CloseHandle(h);
    return ok;
}

// [section] key of the settings file itself (no environment); false when the key is not there. The
// file is read again only when it has changed (its time or size).
static bool iniFileValue(const wchar_t* section, const wchar_t* key, std::wstring& out) {
    std::lock_guard<std::mutex> lock(g_iniMutex);
    const IniStamp s = iniStamp(g_iniPath);
    if (!g_ini.loaded || !(g_ini.stamp == s) || g_ini.path != g_iniPath) {
        std::string bytes;
        const bool ok = s.valid && readIniBytes(g_iniPath, bytes);
        parseIni(g_ini, ok ? bytes : std::string());
        g_ini.path = g_iniPath;
        g_ini.stamp = s;
        g_ini.loaded = ok || !s.valid;  // a read that failed is tried again by the next call
    }
    for (size_t i = 0; i < g_ini.sections.size(); ++i) {
        if (_wcsicmp(g_ini.sections[i].c_str(), section) != 0) continue;
        for (const IniData::Entry& e : g_ini.entries)
            if (e.section == i && _wcsicmp(e.key.c_str(), key) == 0) {
                out = e.value;
                return true;
            }
        return false;
    }
    return false;
}

std::wstring iniSetting(const wchar_t* section, const wchar_t* key, const wchar_t* fallback) {
    std::wstring env = std::wstring(L"BVELIGHTUE_") + section + L"_" + key;
    for (wchar_t& c : env) c = (wchar_t)towupper(c);
    // long enough for [UE] Args with many -Bl... arguments
    constexpr DWORD kLen = 4096;
    wchar_t buf[kLen];
    const DWORD n = GetEnvironmentVariableW(env.c_str(), buf, kLen);
    if (n > 0 && n < kLen) return buf;
    std::wstring v;
    if (iniFileValue(section, key, v)) return v;
    return fallback ? fallback : L"";
}

double nowSec() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_qpcStart.QuadPart) / double(g_qpcFreq.QuadPart);
}

std::string narrow(const wchar_t* w) {
    if (!w) return "(null)";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
std::string narrow(const std::wstring& w) { return narrow(w.c_str()); }

void log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_log) return;
    fprintf(g_log, "[%9.3f] ", nowSec());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
}

void logFlush() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_log) fflush(g_log);
}

const char* tagKindName(TagKind k) {
    switch (k) {
    case TagKind::MeshFile: return "mesh";
    case TagKind::MeshMemory: return "meshmem";
    case TagKind::MeshGenerated: return "meshgen";
    case TagKind::TextureFile: return "tex";
    case TagKind::TextureMemory: return "texmem";
    default: return "none";
    }
}

// ---------------- the load context of resource tags ----------------
// (the tags themselves are kept in the mirror registry: mirror.cpp)
static thread_local Tag t_context;
static thread_local bool t_contextActive = false;

void setLoadContext(TagKind kind, const std::wstring& name) {
    t_context.kind = kind;
    t_context.name = name;
    t_contextActive = true;
}

void endLoadContext() {
    t_contextActive = false;
    t_context = Tag{};
}

const Tag* loadContext() { return t_contextActive ? &t_context : nullptr; }

// ---------------- init ----------------
// A whole-number setting through iniSetting (the environment variable wins); `def` when the key is
// missing or empty.
int iniInt(const wchar_t* section, const wchar_t* key, int def) {
    const std::wstring v = iniSetting(section, key, L"");
    return v.empty() ? def : _wtoi(v.c_str());
}

// ---------------- the DLSS the user installed ----------------
// The settings window's installer (src\BveLightUESettings\DlssInstall.cs, docs/DLSS.md) puts NVIDIA's
// Streamline and DLSS DLLs, as NVIDIA publishes them, into <this DLL's folder>\BveLightUE-DLSS\ and
// writes its list, install.ini, last. To replace or remove an installation it first renames the folder
// to BveLightUE-DLSS.old. That works while BVE runs with DLLs of it loaded (frame generation here, DLSS
// in the Unreal application): the running processes keep using the renamed copy, and what of it could
// not be deleted then is deleted here at the next start. Only when another program holds one of the
// files open without delete sharing (a virus scanner, say) does the rename fail: a new installation then
// waits in BveLightUE-DLSS.new, a removal is marked with remove.pending, and both are carried out here at
// the next start, before anything of the folder is loaded (tested 2026-12-06, docs/DLSS.md).
static std::string g_dlssPendingNote;  // what applyPendingDlss did, for the log (opened after it)

static void applyPendingDlss(const std::wstring& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path cur = fs::path(dir) / L"BveLightUE-DLSS";
    const fs::path neu = fs::path(dir) / L"BveLightUE-DLSS.new";
    if (fs::exists(cur / L"remove.pending", ec)) {
        fs::remove_all(cur, ec);
        g_dlssPendingNote += ec ? "dlss: BveLightUE-DLSS could not be removed as the settings window asked: " + ec.message() + "\n"
                                : "dlss: BveLightUE-DLSS removed, as the settings window asked\n";
    }
    if (fs::exists(neu / L"install.ini", ec)) {
        fs::remove_all(cur, ec);
        if (!ec) fs::rename(neu, cur, ec);
        g_dlssPendingNote += ec ? "dlss: the new installation in BveLightUE-DLSS.new could not be moved into place: " + ec.message() + "\n"
                                : "dlss: the installation waiting in BveLightUE-DLSS.new moved into place\n";
    }
    // what the installer could not delete at once: an old installation moved aside, a broken download
    for (const wchar_t* left : {L"BveLightUE-DLSS.old", L"BveLightUE-DLSS.download"}) {
        if (fs::exists(fs::path(dir) / left, ec)) fs::remove_all(fs::path(dir) / left, ec);
    }
}

// The installed folder with the trailing backslash, when it holds what one side needs (frameGen: DLSS
// frame generation here; otherwise DLSS super resolution, the Unreal application's), else empty.
std::wstring installedDlssDir(bool frameGen, const std::wstring& base) {
    const std::wstring d = (base.empty() ? g_config.dir : base) + L"BveLightUE-DLSS\\";
    auto has = [&](const wchar_t* f) { return GetFileAttributesW((d + f).c_str()) != INVALID_FILE_ATTRIBUTES; };
    if (!has(L"install.ini") || has(L"remove.pending")) return L"";
    static const wchar_t* const sr[] = {L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss.dll", L"nvngx_dlss.dll"};
    static const wchar_t* const fg[] = {L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll"};
    if (frameGen) {
        for (const wchar_t* f : fg) if (!has(f)) return L"";
    } else {
        for (const wchar_t* f : sr) if (!has(f)) return L"";
    }
    return d;
}

// The Unreal application's settings. Its own settings reach it as arguments (ueArgs): at its start on
// the command line, and while it runs through the shared memory (UeLink::syncSettings, blformat.h).
// The application applies what the engine can change while it runs and asks to be started again for
// the rest; UeLink also starts it again for another Path and stops / starts it for Enabled.
static void readUeSettings(Config& c) {
    c.ueEnabled = iniInt(L"UE", L"Enabled", 1) != 0;
    c.uePath = iniSetting(L"UE", L"Path", L"");
    // a relative Path is taken from this DLL's folder (a distribution unpacked anywhere: the application
    // in a folder next to d3d9.dll), not from BVE's working folder
    if (!c.uePath.empty() && !(c.uePath.size() > 1 && c.uePath[1] == L':') && c.uePath[0] != L'\\' && c.uePath[0] != L'/') {
        c.uePath = (!c.dir.empty() ? c.dir : g_config.dir) + c.uePath;
    }
    c.ueArgs = iniSetting(L"UE", L"Args", L"-RenderOffscreen");
    // [UE] Quality = low | medium | high | epic and ScreenPercent = 50..100 are handed on as arguments
    const std::wstring q = iniSetting(L"UE", L"Quality", L"");
    if (!q.empty()) c.ueArgs += L" -BlQuality=" + q;
    const int sp = iniInt(L"UE", L"ScreenPercent", 0);
    if (sp > 0) c.ueArgs += L" -BlScreenPercent=" + std::to_wstring(sp);
    // [UE] Dlss = off | dlaa | quality | balanced | performance | ultra (NVIDIA DLSS, docs/DLSS.md)
    // quality by default (2026-11-29): 2.4-2.8 ms less on the graphics card for about 5 % less edge
    // contrast while driving; without an RTX card the engine scales instead, at the same share
    const std::wstring dl = iniSetting(L"UE", L"Dlss", L"quality");
    if (!dl.empty()) c.ueArgs += L" -BlDlss=" + dl;
    // the DLSS the user installed, for the application's own DLSS (Plugins/BveDLSS): it is used in
    // place of a DLSS built into the application. [UE] DlssInstalled = 0 leaves it out (to compare with
    // NVIDIA's plug-in in the development package). The folder without its last backslash, which would
    // escape the closing quote.
    if (iniInt(L"UE", L"DlssInstalled", 1) != 0) {
        const std::wstring d = installedDlssDir(false, c.dir);
        if (!d.empty()) c.ueArgs += L" -BlDlssDir=\"" + d.substr(0, d.size() - 1) + L"\"";
    }
    // [UE] Fsr = off (default) | native | quality | balanced | performance | ultra (AMD FSR, docs/FSR.md):
    // AMD's plug-in in place of the engine's scaling, on any Direct3D 12 card; DLSS wins where it scales
    const std::wstring fsr = iniSetting(L"UE", L"Fsr", L"");
    if (!fsr.empty()) c.ueArgs += L" -BlFsr=" + fsr;
    // [UE] Look = bve | real (docs/U1_DESIGN.md: the game's own brightness, or closer to a photograph)
    const std::wstring lk = iniSetting(L"UE", L"Look", L"");
    if (!lk.empty()) c.ueArgs += L" -BlLook=" + lk;
    // Sky = engine (default since 2026-11-30, the user's wish: the engine's sky - atmosphere and
    // clouds, its colours follow the sun) | route (the route's own sky picture, as BVE draws it).
    // Weather, with the engine's sky: clear | fair | partly | cloudy | overcast | rain | heavyrain.
    const std::wstring sky = iniSetting(L"UE", L"Sky", L"engine");
    if (_wcsicmp(sky.c_str(), L"route") != 0) c.ueArgs += L" -BlUeSky";
    // Cine = 0 (default) | 1 | 2: lens flare, film grade, grain, motion blur (2: stronger, with depth of field)
    const std::wstring cine = iniSetting(L"UE", L"Cine", L"");
    if (!cine.empty() && cine != L"0") c.ueArgs += L" -BlCine=" + cine;
    // FogScale: how thick the route's fog is drawn (the application's default when empty)
    const std::wstring fogScale = iniSetting(L"UE", L"FogScale", L"");
    if (!fogScale.empty()) c.ueArgs += L" -BlFogScale=" + fogScale;
    // RouteFog = 1: the route's fog is drawn in the real look too (otherwise the application's default: drawn only in the game's look)
    const std::wstring routeFog = iniSetting(L"UE", L"RouteFog", L"");
    if (routeFog == L"1") c.ueArgs += L" -BlRouteFog=1";
    // EdgeFade = 1 (default): what comes into the game's drawing range far away fades in instead of appearing from
    // one frame to the next (docs/EDGE_FADE.md); 0: at once, as the game draws it. In both looks.
    c.ueArgs += iniInt(L"UE", L"EdgeFade", 1) != 0 ? L" -BlEdgeFade=1" : L" -BlEdgeFade=0";
    const std::wstring weather = iniSetting(L"UE", L"Weather", L"");
    if (!weather.empty()) c.ueArgs += L" -BlWeather=" + weather;
    // the lamps of the route (docs/LIGHTS.md): chosen on this side, every frame
    c.ueAutoLamps = iniInt(L"UE", L"AutoLamps", 1) != 0;
    c.ueMaxLights = iniInt(L"UE", L"MaxLights", 384);
    const std::wstring range = iniSetting(L"UE", L"LightRange", L"450");
    c.ueLightRange = range.empty() ? 450.0 : _wtof(range.c_str());
}

// The settings that may change while BVE runs (docs/U1_ROADMAP.md, "設定のその場での反映"): read at
// the start and again whenever the settings file changes (settingsReload). Everything here goes through
// iniSetting, so BVELIGHTUE_<SECTION>_<KEY> wins over the file in both cases.
static void readLiveSettings(Config& c) {
    // The developer's keys - the frame dump ([Phase0] DumpKey), the comparison images ([Render] CompareKey) and
    // the scene export ([Export] Key) - are off unless a key is given (2026-12-11): each writes megabytes and
    // stops BVE for a moment, and F10 / F11 / F12 are pressed by accident (F10 is the Windows menu key).
    c.dumpKey = iniInt(L"Phase0", L"DumpKey", 0);
    const int interval = iniInt(L"Phase0", L"StatsIntervalSec", 5);
    c.statsIntervalSec = interval > 0 ? interval : 5;
    // Diagnostics that cost BVE's thread time (2026-12-01 speed pass, when they ran on every 16th and every 32nd
    // frame: +4.7 ms on such a frame for the draw statistics, +1.5 ms for the hook timing, 0.3 ms on average):
    // off unless asked for, then on every Nth frame.
    c.drawStatsEvery = std::max(0, iniInt(L"Phase0", L"DrawStatsEvery", 0));
    c.hookProfileEvery = std::max(0, iniInt(L"Phase0", L"HookProfileEvery", 0));
    {
        // [UE] Cores = auto | all | N (UeLink::paceCores)
        const std::wstring v = iniSetting(L"UE", L"Cores", L"auto");
        if (_wcsicmp(v.c_str(), L"all") == 0 || v == L"0") c.ueCores = 0;
        else if (_wtoi(v.c_str()) > 0) c.ueCores = _wtoi(v.c_str());
        else c.ueCores = -1;
    }
    c.renderEnabled = iniInt(L"Render", L"Enabled", 1) != 0;
    c.toggleKey = iniInt(L"Render", L"ToggleKey", VK_F9);
    {
        // MaxFps = auto (the monitor's refresh rate, the default) | unlimited | a number
        const std::wstring v = iniSetting(L"Render", L"MaxFps", L"auto");
        if (!_wcsicmp(v.c_str(), L"unlimited") || !_wcsicmp(v.c_str(), L"off") || !_wcsicmp(v.c_str(), L"none")) c.maxFps = -1;
        else c.maxFps = std::max(0, _wtoi(v.c_str()));  // "auto" and anything that is not a number: 0
    }
    {
        // FrameGen = off (default) | 2x | 3x | 4x | auto: frame generation (docs/FRAMEGEN.md). The backend
        // is set up only when BVE starts with it on; after that the mode can change (Renderer::applySettings).
        // FrameGenType = auto (default) | dlss | fsr: NVIDIA DLSS frame generation through Streamline, or
        // AMD FSR frame generation (2x only); auto takes DLSS where DLSS-G runs and FSR everywhere else.
        const std::wstring fg = iniSetting(L"Render", L"FrameGen", L"off");
        if (!_wcsicmp(fg.c_str(), L"auto") || !_wcsicmp(fg.c_str(), L"dynamic")) c.frameGen = -1;
        else {
            const int n = _wtoi(fg.c_str());  // "2x" -> 2; "off" and anything else -> 0
            c.frameGen = (n >= 2 && n <= 4) ? n : 0;
        }
        // FrameGenFps = 1 (default): while generated frames are shown, a line above BVE's own
        // frame-rate line gives the rate that really reaches the screen
        c.frameGenFps = iniInt(L"Render", L"FrameGenFps", 1) != 0;
        const std::wstring ft = iniSetting(L"Render", L"FrameGenType", L"auto");
        c.frameGenType = !_wcsicmp(ft.c_str(), L"dlss") ? 1 : !_wcsicmp(ft.c_str(), L"fsr") ? 2 : 0;
    }
    c.showModeInTitle = iniInt(L"Render", L"ShowModeInTitle", 1) != 0;
    c.glassRain = iniInt(L"Glass", L"GlassRain", 1) != 0;
    c.compareKey = iniInt(L"Render", L"CompareKey", 0);
    c.mute = iniInt(L"Test", L"Mute", -1);
    c.exportKey = iniInt(L"Export", L"Key", 0);
    // head light of the own train (docs/LIGHTS.md)
    c.headlightKey = iniInt(L"UE", L"HeadlightKey", 'L');
    c.highBeamKey = iniInt(L"UE", L"HighBeamKey", 'K');
    const std::wstring hl = iniSetting(L"UE", L"Headlight", L"on");
    c.headlightStart = _wcsicmp(hl.c_str(), L"off") == 0 ? 0 : _wcsicmp(hl.c_str(), L"high") == 0 ? 2 : 1;
    c.shadowEnabled = iniInt(L"Shadow", L"Enabled", 1) != 0;
    c.shadowKey = iniInt(L"Shadow", L"Key", VK_F9);
    const int strength = iniInt(L"Shadow", L"StrengthPercent", 150);
    c.shadowStrength = (strength < 0 ? 0 : strength > 200 ? 200 : strength) / 100.0f;
    c.shadowAuto = iniInt(L"Shadow", L"Auto", 1) != 0;
    const int contrast = iniInt(L"Shadow", L"ContrastPercent", 350);
    c.shadowContrast = (contrast < 100 ? 100 : contrast > 1000 ? 1000 : contrast) / 100.0f;
    auto percent = [&](const wchar_t* key, int def, int lo, int hi) {
        const int v = iniInt(L"Post", key, def);
        return (v < lo ? lo : v > hi ? hi : v) / 100.0f;
    };
    c.postEnabled = iniInt(L"Post", L"Enabled", 1) != 0;
    c.postKey = iniInt(L"Post", L"Key", VK_F9);
    c.sunBoost = percent(L"SunBoostPercent", 175, 100, 400);
    c.skyBoost = percent(L"SkyBoostPercent", 130, 50, 400);
    c.bloomAmount = percent(L"BloomPercent", 100, 0, 500);
    c.aoStrength = percent(L"AoPercent", 80, 0, 100);
    c.aoRange = percent(L"AoRangeCm", 200, 20, 2000);
    readUeSettings(c);
    // VR display (docs/VR.md): frame generation is for the monitor picture. In VR mode the
    // headset's runtime does the reprojection, and the depth/motion it would be fed here are a
    // stereo view's, so it is forced off while [UE] Args carries -BveVR. The cab panel is then
    // also drawn apart and shared with the application, which puts it in the headset.
    // (After readUeSettings: ueArgs is this reading's, not the one before.)
    {
        std::wstring args = c.ueArgs;
        for (auto& ch : args) ch = (wchar_t)towlower(ch);
        c.vrMode = args.find(L"-bvevr") != std::wstring::npos;
        // -BlVrPanelScale=<n>: how large the cab panel picture shared with the application is drawn
        // against the BVE window (0 = automatic, docs/VR.md). The application ignores the token.
        c.vrPanelScale = 0;
        if (const size_t at = args.find(L"-blvrpanelscale="); at != std::wstring::npos) {
            const double v = wcstod(args.c_str() + at + 16, nullptr);
            c.vrPanelScale = (float)(v < 0 ? 0 : v > 4 ? 4 : v);
        }
        if (c.vrMode && c.frameGen != 0) {
            c.frameGen = 0;
            log("config: [Render] FrameGen is off while -BveVR is in [UE] Args (VR display, docs/VR.md)");
        }
    }
}

bool folderWritable(const std::wstring& dir) {
    // a name of this process and moment (the settings window's own probe has another name: DlssInstall.cs)
    wchar_t name[80];
    swprintf(name, 80, L"bvelightue-probe-%lu-%llu.tmp", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    const HANDLE h = CreateFileW((dir + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    // Only a refusal says "cannot be written to"; anything else (a file of that name, a virus scanner that
    // held it) is not about the folder's rights and keeps the folder as before.
    const DWORD e = GetLastError();
    return e != ERROR_ACCESS_DENIED && e != ERROR_WRITE_PROTECT;
}

// True when BVE runs as administrator (elevated): chooseWriteDir
static bool processElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION te{};
    DWORD got = 0;
    const bool elevated = GetTokenInformation(token, TokenElevation, &te, sizeof te, &got) && te.TokenIsElevated;
    CloseHandle(token);
    return elevated;
}

// What chooseWriteDir and the choice of the settings file decided, one log line each (the log opens after them)
static std::vector<std::string> g_writeDirNotes;

// Where BveLightUE writes its files (Config::writeDir): BVE's folder, as always; when that folder cannot be
// written to - Program Files lets users only read, unless BVE runs as administrator - the folder Windows
// keeps for each user's application data, %LOCALAPPDATA%\BveLightUE\ (FOLDERID_LocalAppData). The UE
// application puts its Saved folder there in the same case (uelink.cpp, -SaveToUserDir: UE's own
// UserSettingsDir is the same known folder, so it becomes %LOCALAPPDATA%\BveLightUE\Saved; a Shipping build
// puts it there always).
// The settings file moves with it: bvelightue.ini next to BVE is copied there the first time (with its
// comments), and that copy is the one read and saved from then on (loadConfig). A file already there wins,
// so the settings a user saved stay theirs; the log names the file in use.
// Run as administrator once (to install DLSS into BVE's folder, for one), BVE could write next to itself,
// and the user's settings and headings would seem lost for that run: when the user's folder already holds
// the settings file, an elevated BVE keeps using the user's folder.
static void chooseWriteDir(const std::wstring& dir) {
    g_config.writeDir = dir;
    const bool writable = folderWritable(dir);
    const bool elevated = writable && processElevated();
    if (!writable || elevated) {
        PWSTR known = nullptr;
        std::wstring user;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &known)) && known)
            user = std::wstring(known) + L"\\BveLightUE\\";
        CoTaskMemFree(known);
        if (elevated) {
            if (!user.empty() && GetFileAttributesW((user + L"bvelightue.ini").c_str()) != INVALID_FILE_ATTRIBUTES && folderWritable(user)) {
                g_config.writeDir = user;
                g_writeDirNotes.push_back("config: BVE runs as administrator; the user's folder holds the settings file, so the logs, the settings file and the heading window's files stay in " + narrow(user));
            }
        } else if (!user.empty() && (CreateDirectoryW(user.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS) && folderWritable(user)) {
            g_config.writeDir = user;
            g_writeDirNotes.push_back("config: BVE's folder cannot be written to (Program Files, or a folder without write rights): the logs, "
                                      "the settings file, the heading window's files and the UE application's Saved go to " + narrow(user));
        } else {
            g_writeDirNotes.push_back("config: BVE's folder cannot be written to, nor " + (user.empty() ? std::string("%LOCALAPPDATA%\\BveLightUE") : narrow(user)) +
                                      ": no log, and the settings cannot be saved");
        }
    }
    g_config.logDir = g_config.writeDir + L"BveLightUELogs\\";
}

static void loadConfig() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_self, path, MAX_PATH);
    std::wstring dir = path;
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    g_config.dir = dir;
    chooseWriteDir(dir);
    applyPendingDlss(dir);  // before the settings: readUeSettings looks at the installed folder

    // the settings file: BVELIGHTUE_INI (a full path, or one relative to BVE's working folder), else
    // bvelightue.ini in writeDir (chooseWriteDir: next to this DLL, or the user's copy of that file)
    g_iniPath = dir + L"bvelightue.ini";
    const DWORD need = GetEnvironmentVariableW(L"BVELIGHTUE_INI", nullptr, 0);
    if (need <= 1 && g_config.writeDir != dir) {
        const std::wstring own = g_config.writeDir + L"bvelightue.ini";
        const bool bveHas = GetFileAttributesW(g_iniPath.c_str()) != INVALID_FILE_ATTRIBUTES;
        bool ownHas = GetFileAttributesW(own.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!ownHas && bveHas) {
            if (CopyFileW(g_iniPath.c_str(), own.c_str(), TRUE)) {
                // (a read-only attribute would come along with the copy; the copy is there to be saved)
                const DWORD a = GetFileAttributesW(own.c_str());
                if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(own.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
                g_writeDirNotes.push_back("config: the settings file next to BVE was copied to " + narrow(own) + " (it is the one used from now on)");
            } else {
                const DWORD e = GetLastError();
                g_writeDirNotes.push_back("config: the settings file next to BVE could not be copied to " + narrow(own) + " (error " + std::to_string(e) +
                                          ") - it is read from BVE's folder, and the settings window cannot save");
            }
            // (another BVE that started at the same moment may have made it: then it is there now)
            ownHas = GetFileAttributesW(own.c_str()) != INVALID_FILE_ATTRIBUTES;
        }
        // no copy (and BVE's file there): BVE's file is read; the settings window says when it cannot save
        if (ownHas || !bveHas) g_iniPath = own;
    }
    if (need > 1) {
        std::wstring named(need, L'\0');
        const DWORD got = GetEnvironmentVariableW(L"BVELIGHTUE_INI", named.data(), need);
        if (got > 0 && got < need) {
            named.resize(got);
            const DWORD full = GetFullPathNameW(named.c_str(), 0, nullptr, nullptr);
            std::wstring fullPath(full, L'\0');
            const DWORD fn = full ? GetFullPathNameW(named.c_str(), full, fullPath.data(), nullptr) : 0;
            if (fn > 0 && fn < full) {
                fullPath.resize(fn);
                g_iniPath = fullPath;
            } else {
                g_iniPath = named;
            }
        }
    }

    readLiveSettings(g_config);

    g_config.rendererAvailable = iniInt(L"Render", L"Renderer", 1) != 0;
    g_config.autoCompareFrame = iniInt(L"Test", L"AutoCompareFrame", 0);
    g_config.autoCompareMinDraws = iniInt(L"Test", L"AutoCompareMinDraws", 100);
    // ([UE] keys: readUeSettings, through readLiveSettings above)
    g_config.autoShadowFrame = iniInt(L"Test", L"AutoShadowFrame", 0);
    g_config.autoExportFrame = iniInt(L"Test", L"AutoExportFrame", 0);
}

// ---------------- settings while BVE runs ----------------
// The keys of the settings window (src\BveLightUESettings\Settings.cs), with a few keys that have no row
// there (test and diagnostic keys), and when a change takes
// effect. Only for the log: what is applied is decided by readLiveSettings and the applySettings
// functions. 'L' = at once (here), 'W' = at once (the settings window's own code: borderless mode
// and the window's key), 'F' = at once when BVE
// was started with frame generation on, 'U' = the Unreal application's: at once, or by starting only
// the application again (UeLink::syncSettings decides with the application), 'R' = after restarting BVE.
struct WatchedKey {
    const wchar_t* section;
    const wchar_t* key;
    char when;
};
static const WatchedKey kWatched[] = {
    {L"Render", L"Enabled", 'L'}, {L"Render", L"MaxFps", 'L'}, {L"Render", L"FrameGen", 'F'}, {L"Render", L"FrameGenFps", 'L'},
    {L"Render", L"FrameGenType", 'R'},
    {L"Render", L"Borderless", 'W'}, {L"Render", L"BorderlessKey", 'W'}, {L"Render", L"ShowModeInTitle", 'L'},
    {L"Render", L"ToggleKey", 'L'}, {L"Render", L"CompareKey", 'L'}, {L"Settings", L"Key", 'W'}, {L"Settings", L"EmbedInBve", 'R'},
    {L"Shadow", L"Enabled", 'L'}, {L"Shadow", L"Key", 'L'}, {L"Shadow", L"Auto", 'L'}, {L"Shadow", L"ContrastPercent", 'L'},
    {L"Shadow", L"StrengthPercent", 'L'}, {L"Post", L"Enabled", 'L'}, {L"Post", L"Key", 'L'}, {L"Post", L"SunBoostPercent", 'L'},
    {L"Post", L"SkyBoostPercent", 'L'}, {L"Post", L"BloomPercent", 'L'}, {L"Post", L"AoPercent", 'L'}, {L"Post", L"AoRangeCm", 'L'},
    {L"UE", L"Enabled", 'U'}, {L"UE", L"Look", 'U'}, {L"UE", L"Quality", 'U'}, {L"UE", L"Dlss", 'U'}, {L"UE", L"Fsr", 'U'}, {L"UE", L"ScreenPercent", 'U'},
    {L"UE", L"Cine", 'U'}, {L"UE", L"FogScale", 'U'}, {L"UE", L"RouteFog", 'U'}, {L"UE", L"EdgeFade", 'U'}, {L"UE", L"AutoLamps", 'L'}, {L"UE", L"LightRange", 'L'}, {L"UE", L"MaxLights", 'L'},
    {L"UE", L"Sky", 'U'}, {L"UE", L"Weather", 'U'}, {L"Sun", L"ByTime", 'L'}, {L"UE", L"AtsClock", 'R'}, {L"Sun", L"TimeScale", 'L'},
    {L"Sun", L"TimeOffsetMin", 'L'}, {L"Sun", L"Date", 'L'}, {L"Sun", L"AskHeading", 'L'}, {L"UE", L"Headlight", 'L'}, {L"UE", L"HeadlightKey", 'L'}, {L"UE", L"HighBeamKey", 'L'},
    {L"Glass", L"GlassRain", 'L'}, {L"Glass", L"Wiper", 'L'}, {L"Glass", L"WiperPanel", 'L'}, {L"Glass", L"WiperImages", 'L'},{L"Test", L"OwnWiper", 'L'}, {L"Test", L"OwnWiperSpeed", 'L'}, {L"Test", L"OwnWiperBlades", 'L'},
    {L"Test", L"OwnWiperPivots", 'L'}, {L"Test", L"OwnWiperPivotY", 'L'}, {L"Test", L"OwnWiperLength", 'L'}, {L"Test", L"OwnWiperAngles", 'L'},
    {L"UE", L"Args", 'U'}, {L"UE", L"Path", 'U'}, {L"UE", L"TextureThreads", 'R'},
    {L"UE", L"NewPerFrameMs", 'R'}, {L"UE", L"LayerStepTenthMm", 'R'}, {L"Render", L"Renderer", 'R'}, {L"Render", L"DebugLayer", 'R'},
    {L"Export", L"Key", 'L'}, {L"Phase0", L"DumpKey", 'L'}, {L"Phase0", L"StatsIntervalSec", 'L'}, {L"Phase0", L"DrawStatsEvery", 'L'}, {L"Phase0", L"HookProfileEvery", 'L'}, {L"UE", L"Cores", 'L'}, {L"Test", L"Mute", 'L'},
    {L"Settings", L"Enabled", 'R'}, {L"Render", L"Adapter", 'R'}, {L"Log", L"DeleteOld", 'R'}, {L"Log", L"KeepRuns", 'R'},
};
constexpr size_t kWatchedCount = sizeof kWatched / sizeof kWatched[0];
static const wchar_t kAbsent[] = L"<absent>";  // fallback that tells a missing key from an empty one

// The file can be read and looks like a settings file (an editor may be half-way through writing it).
// Opened with every sharing flag: a writer must never fail because we are looking.
static bool iniComplete(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4096];
    DWORD n = 0;
    const bool ok = ReadFile(h, buf, sizeof buf, &n, nullptr) != FALSE;
    CloseHandle(h);
    if (!ok || n == 0) return false;
    for (DWORD i = 0; i < n; ++i)
        if (buf[i] == '[') return true;  // a section header (in UTF-16 text too)
    return false;
}

static std::wstring g_rawValues[kWatchedCount];  // what each watched key said last time (kAbsent = not set)
static IniStamp g_appliedStamp, g_candidateStamp;

static void snapshotRawValues() {
    for (size_t i = 0; i < kWatchedCount; ++i) g_rawValues[i] = iniSetting(kWatched[i].section, kWatched[i].key, kAbsent);
}

bool settingsReload(Config* before) {
    static double lastCheck = 0;
    const double now = nowSec();
    if (now - lastCheck < 0.5) return false;
    lastCheck = now;
    const std::wstring& path = g_iniPath;
    const IniStamp s = iniStamp(path);
    if (s == g_appliedStamp) return false;
    // Changed: read it only once it has stood still for one check (the settings window writes one
    // key after another; an editor may write the file in pieces), and only when it is complete.
    if (!(s == g_candidateStamp)) {
        g_candidateStamp = s;
        return false;
    }
    if (!s.valid || !iniComplete(path)) return false;  // missing or half-written: look again at the next check
    Config next = g_config;
    readLiveSettings(next);
    std::wstring raw[kWatchedCount];
    for (size_t i = 0; i < kWatchedCount; ++i) raw[i] = iniSetting(kWatched[i].section, kWatched[i].key, kAbsent);
    if (!(iniStamp(path) == s)) return false;  // written again while we read: the next checks read it anew
    g_appliedStamp = s;
    int changes = 0;
    auto show = [](const std::wstring& v) { return v == kAbsent ? std::string("(default)") : "'" + narrow(v) + "'"; };
    for (size_t i = 0; i < kWatchedCount; ++i) {
        if (raw[i] == g_rawValues[i]) continue;
        const WatchedKey& k = kWatched[i];
        const char* when = k.when == 'R'   ? " - takes effect after restarting BVE"
                           : k.when == 'W' ? " (applied by the settings window)"
                           : k.when == 'F' ? " (at once when BVE was started with frame generation on)"
                           : k.when == 'U' ? " (handed to the Unreal application: at once, or it is started again)"
                                           : "";
        log("settings: reloaded - [%s] %s: %s -> %s%s", narrow(k.section).c_str(), narrow(k.key).c_str(),
            show(g_rawValues[i]).c_str(), show(raw[i]).c_str(), when);
        g_rawValues[i] = raw[i];
        ++changes;
    }
    if (changes == 0) log("settings: the settings file was written; no setting of the settings window changed");
    logFlush();
    *before = g_config;
    g_config = next;
    ++g_config.settingsVersion;  // (UeLink looks at it: the keys it reads itself, and a retry after it gave up)
    return true;
}

static bool loadRealD3D9() {
    if (g_realD3D9) return true;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring path = std::wstring(sys) + L"\\d3d9.dll";
    g_realD3D9 = LoadLibraryW(path.c_str());
    if (!g_realD3D9) log("ERROR: failed to load %s (err=%lu)", narrow(path).c_str(), GetLastError());
    return g_realD3D9 != nullptr;
}

static FARPROC realProc(const char* name) {
    if (!loadRealD3D9()) return nullptr;
    return GetProcAddress(g_realD3D9, name);
}

// ---------------- old logs ----------------
// Every start of BVE writes a new log, and the developer's keys and the test aids write pictures and dumps
// beside it; nothing removed them, so they pile up over the months. At
// every start, once the new log is open, what this DLL wrote into its log folder is deleted except for the
// newest runs: [Log] DeleteOld = 1 (the default; 0 keeps everything) and KeepRuns = 10, read when BVE starts.
// - Ours: only names this DLL makes. "BveLightUE_native_<yyyyMMdd>-<HHmmss>" (the run's tag, Config::runTag)
//   followed by ".log" (the log), or by "_", a name of the DLL's and one of the endings it writes beside a
//   log: .txt (the frame dumps, _frameNNN), .bmp (the comparison images _cmpNNN_..., the test aids' images
//   _shadow, _at..., _t...), .bin (their frame generation and glass dumps), .part (a glass dump being
//   written). Everything else stays: the Streamline folder (streamline.cpp keeps its own last 10), what the
//   user or another program put there (the PNGs the test scripts make of the BMPs, say), the names of
//   older versions.
// - A run is the files of one tag; the newest are those with the newest tags (the time BVE was started).
// - KeepRuns = 10: as many as Streamline keeps. A user who reports a problem after a few more tries still
//   has the run it happened in; ten ordinary runs are some 10 to 70 MB.
// - The current run is never touched, nor a run whose log another BVE still writes: that BVE holds its log
//   open without delete sharing (_wfopen: the C runtime opens with read and write sharing only), so the log
//   cannot be deleted, and then the run's other files are left as well. A run whose log is gone already
//   (deleted by hand) is dealt with by the same rule: its files go only when its tag is older than the runs
//   kept, and never when it is the current run's tag - a BVE running now writes its log, so its run always has
//   one. Any failure is silent: the file stays for the next start. log() and logFlush() hold the log's mutex
//   and the log is opened once and never closed or reopened, so the thread may write to it at any time.
// - On a thread of its own at background priority (also for the disk): the folder is read once, with no
//   call per file but the delete, yet the first start after an update may delete thousands of files. The
//   thread holds a reference on this DLL (FreeLibraryAndExitThread) and nobody waits for it: when the
//   process ends, Windows ends it wherever it is, which leaves at most some files for the next start.
struct LogCleanup {
    HMODULE self;
    std::wstring dir, currentTag;
    int keepRuns;
};

static bool allDigits(const wchar_t* s, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (s[i] < L'0' || s[i] > L'9') return false;  // (the terminating 0 fails here too: never read past it)
    return true;
}

// A file this DLL wrote into its log folder: true with its run's tag ("native_<yyyyMMdd>-<HHmmss>") and
// whether it is the run's log; false for every other name.
static bool ownLogFile(const wchar_t* name, std::wstring& tag, bool& isLog) {
    if (wcsncmp(name, L"BveLightUE_native_", 18) != 0) return false;
    const wchar_t* t = name + 11;  // the tag
    if (!allDigits(t + 7, 8) || t[15] != L'-' || !allDigits(t + 16, 6)) return false;
    const wchar_t* rest = t + 22;
    tag.assign(t, 22);
    isLog = wcscmp(rest, L".log") == 0;
    if (isLog) return true;
    if (rest[0] != L'_') return false;
    const size_t n = wcslen(rest);
    for (const wchar_t* end : {L".txt", L".bmp", L".bin", L".part"}) {
        const size_t e = wcslen(end);
        if (n > e + 1 && wcscmp(rest + n - e, end) == 0) return true;
    }
    return false;
}

static void cleanOldLogs(const LogCleanup& job) {
    const double t0 = nowSec();
    struct File {
        std::wstring name;
        uint64_t bytes;
    };
    struct Run {
        File log{};  // (name empty: the run's log is gone already)
        std::vector<File> others;
    };
    std::map<std::wstring, Run> runs;  // by tag: the oldest first
    WIN32_FIND_DATAW f{};
    const HANDLE h = FindFirstFileExW((job.dir + L"BveLightUE_native_*").c_str(), FindExInfoBasic, &f, FindExSearchNameMatch, nullptr,
                                      FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring tag;
        bool isLog = false;
        if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !ownLogFile(f.cFileName, tag, isLog)) continue;
        File file{f.cFileName, ((uint64_t)f.nFileSizeHigh << 32) | f.nFileSizeLow};
        Run& r = runs[tag];
        if (isLog) r.log = std::move(file);
        else r.others.push_back(std::move(file));
    } while (FindNextFileW(h, &f));
    FindClose(h);

    const size_t keep = (size_t)job.keepRuns;
    const size_t oldEnd = runs.size() > keep ? runs.size() - keep : 0;  // runs [0, oldEnd) go
    size_t index = 0, files = 0, gone = 0, left = 0;
    uint64_t bytes = 0;
    for (const auto& [tag, run] : runs) {
        if (index++ >= oldEnd) break;
        if (tag == job.currentTag) continue;  // (a clock set back: the current run can sort as an old one)
        if (!run.log.name.empty()) {
            // the log first: while another BVE writes it, it cannot be deleted, and its run stays whole
            if (!DeleteFileW((job.dir + run.log.name).c_str())) {
                ++left;
                continue;
            }
            ++files, bytes += run.log.bytes;
        }
        for (const File& o : run.others)
            if (DeleteFileW((job.dir + o.name).c_str())) ++files, bytes += o.bytes;
        ++gone;
    }
    log("logs: %zu old files deleted (%.1f MB) of %zu earlier runs in %.2f s; the newest %zu runs are kept ([Log] KeepRuns = %d)%s", files,
        bytes / 1048576.0, gone, nowSec() - t0, std::min(runs.size(), keep), job.keepRuns,
        left ? (", " + std::to_string(left) + " older runs left (their log is open in another BVE, or it cannot be deleted)").c_str() : "");
    logFlush();
}

static DWORD WINAPI logCleanupThread(void* p) {
    std::unique_ptr<LogCleanup> job(static_cast<LogCleanup*>(p));
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    cleanOldLogs(*job);
    const HMODULE self = job->self;
    job.reset();  // (before the DLL may go: FreeLibraryAndExitThread does not come back)
    FreeLibraryAndExitThread(self, 0);
}

// After the new log is open (initOnce). The settings are read here, before anything is deleted, through
// iniInt, so BVELIGHTUE_LOG_DELETEOLD / BVELIGHTUE_LOG_KEEPRUNS win over the file as for every key.
static void startLogCleanup() {
    if (iniInt(L"Log", L"DeleteOld", 1) == 0) {
        const bool fromEnv = GetEnvironmentVariableW(L"BVELIGHTUE_LOG_DELETEOLD", nullptr, 0) > 1;  // (as iniSetting: a set, non-empty variable)
        log("logs: old logs are kept - [Log] DeleteOld = 0 (from %s)", fromEnv ? "the environment variable BVELIGHTUE_LOG_DELETEOLD" : "the settings file");
        return;
    }
    const int keep = std::clamp(iniInt(L"Log", L"KeepRuns", 10), 1, 1000);
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&logCleanupThread), &self)) {
        log("logs: old logs are not deleted this time (no reference on the DLL, error %lu)", GetLastError());
        return;
    }
    auto* job = new LogCleanup{self, g_config.logDir, g_config.runTag, keep};
    const HANDLE t = CreateThread(nullptr, 0, logCleanupThread, job, 0, nullptr);
    if (!t) {
        log("logs: old logs are not deleted this time (no thread, error %lu)", GetLastError());
        delete job;
        FreeLibrary(self);
        return;
    }
    CloseHandle(t);
}

void initOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        QueryPerformanceFrequency(&g_qpcFreq);
        QueryPerformanceCounter(&g_qpcStart);
        loadConfig();
        snapshotRawValues();
        g_appliedStamp = g_candidateStamp = iniStamp(g_iniPath);
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t tag[64];
        // ("native_": the file names of the logs keep the prefix of the time there was a second backend)
        swprintf(tag, 64, L"native_%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        g_config.runTag = tag;
        CreateDirectoryW(g_config.logDir.c_str(), nullptr);
        std::wstring logPath = g_config.logDir + L"BveLightUE_" + g_config.runTag + L".log";
        g_log = _wfopen(logPath.c_str(), L"w");
        if (!g_log) {
            // nowhere to write the log: said (with why) where a debugger or DebugView sees it, not silently lost
            std::string m = "BveLightUE: the log cannot be written: " + narrow(logPath) + " (error " + std::to_string(GetLastError()) + ")\n";
            for (const std::string& n : g_writeDirNotes) m += "BveLightUE: " + n + "\n";
            OutputDebugStringA(m.c_str());
        }
        log("BveLightUE %s (d3d9.dll proxy)  %04d-%02d-%02d %02d:%02d:%02d", kProductVersion, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        for (const std::string& n : g_writeDirNotes) log("%s", n.c_str());
        log("config: renderer=%d enabled=%d toggleKey=0x%X compareKey=0x%X dumpKey=0x%X exportKey=0x%X statsInterval=%.0fs",
            g_config.rendererAvailable ? 1 : 0, g_config.renderEnabled ? 1 : 0, g_config.toggleKey, g_config.compareKey,
            g_config.dumpKey, g_config.exportKey, g_config.statsIntervalSec);
        if (!g_dlssPendingNote.empty()) {
            std::string note = g_dlssPendingNote;
            note.pop_back();  // the last line's end
            log("%s", note.c_str());
        }
        {
            const bool sr = !installedDlssDir(false, g_config.dir).empty(), fg = !installedDlssDir(true, g_config.dir).empty();
            log("config: DLSS installed by the user (BveLightUE-DLSS): %s", sr && fg ? "super resolution and frame generation" : sr ? "super resolution only"
                : fg ? "frame generation only" : "no");
        }
        if (_wcsicmp(iniSetting(L"Phase0", L"Backend", L"native").c_str(), L"native") != 0)
            log("config: [Phase0] Backend is no longer read (the D3D9On12 backend was removed on 2026-12-04): the Direct3D 9 driver is used");
        {
            const bool named = GetEnvironmentVariableW(L"BVELIGHTUE_INI", nullptr, 0) > 1;
            log("config: settings file %s%s%s", narrow(g_iniPath).c_str(), named ? " (named by BVELIGHTUE_INI)" : "",
                iniStamp(g_iniPath).valid ? "" : " - not found, the defaults are used");
        }
        if (g_log) startLogCleanup();  // (no log: the folder could not be written to; nothing is deleted where nothing would say so)
        loadRealD3D9();
        installD3DXHooks();
        installFileHook();
        if (_wtoi(iniSetting(L"UE", L"AtsClock", L"1").c_str()) != 0) installAtsHook();  // via iniSetting: tests can turn it off
        logFlush();
    });
}

} // namespace bl

using namespace bl;

// Mutes or unmutes this process in the Windows volume mixer (used by automated test runs).
void bl::setProcessMute(bool mute) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) && en) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) && dev) {
            IAudioSessionManager* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, (void**)&mgr)) && mgr) {
                ISimpleAudioVolume* vol = nullptr;
                if (SUCCEEDED(mgr->GetSimpleAudioVolume(nullptr, FALSE, &vol)) && vol) {
                    HRESULT hr = vol->SetMute(mute ? TRUE : FALSE, nullptr);
                    log("audio: process %s (hr=0x%08lX)", mute ? "muted" : "unmuted", hr);
                    vol->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        en->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

// Made for the settings window (BveLightUESettings.dll, P/Invoke by module name): [section] key of the
// settings file read by the same reader as every setting here (no environment), so that both sides can
// decode the file alike. The window does not call it yet: it reads with GetPrivateProfileStringW (Ini.cs),
// which shows UTF-8 values wrongly (docs/OPEN_ISSUES.md). Returns the value's length (buf gets at most
// size - 1 characters and a 0), or -1 when the key is not in the file.
extern "C" __declspec(dllexport) int WINAPI BveLightUE_ReadIni(const wchar_t* section, const wchar_t* key, wchar_t* buf, int size) {
    std::wstring v;
    const bool found = section && key && bl::iniFileValue(section, key, v);
    if (buf && size > 0) {
        const size_t n = found ? std::min(v.size(), (size_t)size - 1) : 0;
        if (n) wmemcpy(buf, v.c_str(), n);
        buf[n] = 0;
    }
    return found ? (int)v.size() : -1;
}

// ---------------- exports (names mapped in d3d9.def) ----------------
extern "C" {

IDirect3D9* WINAPI Proxy_Direct3DCreate9(UINT sdkVersion) {
    initOnce();
    using Fn = IDirect3D9*(WINAPI*)(UINT);
    auto fn = (Fn)realProc("Direct3DCreate9");
    if (!fn) return nullptr;
    IDirect3D9* real = fn(sdkVersion);
    log("Direct3DCreate9(sdk=%u) -> %p", sdkVersion, (void*)real);
    logFlush();
    // BVE creates Direct3D on its UI thread: a good moment to start the settings window (once)
    startSettingsAssembly();
    return real ? new Direct3D9Proxy(real) : nullptr;
}

HRESULT WINAPI Proxy_Direct3DCreate9Ex(UINT sdkVersion, IDirect3D9Ex** out) {
    initOnce();
    using Fn = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
    auto fn = (Fn)realProc("Direct3DCreate9Ex");
    log("WARNING: Direct3DCreate9Ex called - passed through without logging");
    return fn ? fn(sdkVersion, out) : E_FAIL;
}

int WINAPI Proxy_D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR name) {
    using Fn = int(WINAPI*)(D3DCOLOR, LPCWSTR);
    auto fn = (Fn)realProc("D3DPERF_BeginEvent");
    return fn ? fn(col, name) : 0;
}
int WINAPI Proxy_D3DPERF_EndEvent() {
    using Fn = int(WINAPI*)();
    auto fn = (Fn)realProc("D3DPERF_EndEvent");
    return fn ? fn() : 0;
}
void WINAPI Proxy_D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR name) {
    using Fn = void(WINAPI*)(D3DCOLOR, LPCWSTR);
    if (auto fn = (Fn)realProc("D3DPERF_SetMarker")) fn(col, name);
}
void WINAPI Proxy_D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR name) {
    using Fn = void(WINAPI*)(D3DCOLOR, LPCWSTR);
    if (auto fn = (Fn)realProc("D3DPERF_SetRegion")) fn(col, name);
}
BOOL WINAPI Proxy_D3DPERF_QueryRepeatFrame() {
    using Fn = BOOL(WINAPI*)();
    auto fn = (Fn)realProc("D3DPERF_QueryRepeatFrame");
    return fn ? fn() : FALSE;
}
void WINAPI Proxy_D3DPERF_SetOptions(DWORD options) {
    using Fn = void(WINAPI*)(DWORD);
    if (auto fn = (Fn)realProc("D3DPERF_SetOptions")) fn(options);
}
DWORD WINAPI Proxy_D3DPERF_GetStatus() {
    using Fn = DWORD(WINAPI*)();
    auto fn = (Fn)realProc("D3DPERF_GetStatus");
    return fn ? fn() : 0;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        bl::g_self = inst;
        DisableThreadLibraryCalls(inst);
    } else if (reason == DLL_PROCESS_DETACH) {
        bl::log("process detach");
        bl::logFlush();
    }
    return TRUE;
}
