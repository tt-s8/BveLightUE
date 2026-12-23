// BveLightUE - d3d9.dll proxy for BVE Trainsim: own Direct3D 12 renderer and the link to the Unreal application
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace bl {

// Version of the release (Semantic Versioning), shown in the log; the settings DLL has the same in its
// AssemblyInformationalVersion (src\BveLightUESettings\Entry.cs) and the UE application in ProjectVersion.
constexpr const char* kProductVersion = "0.2.4";

struct Config {
    int dumpKey = 0;              // [Phase0] DumpKey (a developer's key: 0 = none, the default)
    double statsIntervalSec = 5.0;
    int drawStatsEvery = 0;       // [Phase0] DrawStatsEvery: draw statistics on every Nth frame (0 = off; diagnostics only)
    int hookProfileEvery = 0;     // [Phase0] HookProfileEvery: time inside the hooks on every Nth frame (0 = off)
    std::wstring dir;             // directory of this DLL, with trailing backslash
    // Where BveLightUE writes its own files (the settings file, the heading window's files, the scene export):
    // dir, or - when dir cannot be written to, as under Program Files without administrator rights -
    // %LOCALAPPDATA%\BveLightUE\ (main.cpp chooseWriteDir). With trailing backslash.
    std::wstring writeDir;
    std::wstring logDir;          // writeDir + "BveLightUELogs\": the logs, the comparison images, the dumps
    std::wstring runTag;          // "native_<yyyyMMdd-HHmmss>", used in output file names

    // Phase 1: Direct3D 12 renderer
    bool rendererAvailable = true;  // [Render] Renderer=0 turns BveLightUE into a pure logging proxy
    int maxFps = 0;                 // [Render] MaxFps: 0 = the monitor's refresh rate, -1 = no limit, N = at most N a second
    bool renderEnabled = true;      // [Render] Enabled: start with the Direct3D 12 output shown
    int toggleKey = VK_F9;          // [Render] ToggleKey: switch between Direct3D 12 and original output
    int frameGen = 0;               // [Render] FrameGen: 0 = off, 2 / 3 / 4 = frame generation at that multiple, -1 = auto
    int frameGenType = 0;           // [Render] FrameGenType: 0 = auto (DLSS where DLSS-G runs, else FSR), 1 = DLSS, 2 = FSR (framegen.h)
    bool frameGenFps = true;        // [Render] FrameGenFps: show the rate frame generation really presents above BVE's own line
    bool showModeInTitle = true;    // [Render] ShowModeInTitle: BveLightUE's state in the title bar of the game window
    int compareKey = 0;             // [Render] CompareKey: render one frame with both and save images (developer's key, 0 = none)
    int autoCompareFrame = 0;       // [Test] AutoCompareFrame: compare automatically at this scene frame
    int autoCompareMinDraws = 100;  // [Test] AutoCompareMinDraws: draws a frame needs to count as a scene frame
    int mute = -1;                  // [Test] Mute: 1 mutes / 0 unmutes this process, -1 leaves audio alone

    // Phase 2: ray-traced sun shadows
    bool shadowEnabled = true;      // [Shadow] Enabled: start with shadows on
    int shadowKey = VK_F9;          // [Shadow] Key: switch shadows (with Shift when it equals ToggleKey)
    float shadowStrength = 1.0f;    // [Shadow] StrengthPercent / 100
    bool shadowAuto = true;         // [Shadow] Auto: derive the strength from the route's light
    float shadowContrast = 3.5f;    // [Shadow] ContrastPercent / 100
    int autoShadowFrame = 0;        // [Test] AutoShadowFrame: save the shadowed image of this scene frame
    bool postEnabled = true;        // [Post] Enabled: start with HDR / bloom on
    int postKey = VK_F9;            // [Post] Key: switch HDR / bloom (with Ctrl when it equals ToggleKey)
    float sunBoost = 1.75f;         // [Post] SunBoostPercent / 100
    float skyBoost = 1.3f;          // [Post] SkyBoostPercent / 100
    float bloomAmount = 1.0f;       // [Post] BloomPercent / 100
    float aoStrength = 0.8f;        // [Post] AoPercent / 100 (0 = no ambient occlusion)
    float aoRange = 2.0f;           // [Post] AoRangeCm / 100
    // [Glass] GlassRain: drops on the cab's front glass when it rains (Renderer::readGlassSettings). While it is
    // on, the Unreal application shares the scene's depth (UeLink::createImages): the glass's refraction reads it
    bool glassRain = true;

    // U1: Unreal Engine as the renderer of the 3D scene. All of these may change while BVE runs
    // (readUeSettings in main.cpp, UeLink::running / syncSettings).
    int ueCores = -1;               // [UE] Cores: auto (-1, default) | all (0) | N = always on the last N logical processors
    bool ueEnabled = true;          // [UE] Enabled (while BVE runs: stops / starts the application, when BVE started with it)
    std::wstring uePath;            // [UE] Path: BveLightUE.exe of the packaged application
    std::wstring ueArgs;            // [UE] Args and the [UE] keys mapped to -Bl... arguments: the application's settings
    bool vrMode = false;            // [UE] Args carries -BveVR (the VR fork, docs/VR.md): frame generation off,
                                    // and the cab panel is shared with the application for the headset
    float vrPanelScale = 0;         // [UE] Args -BlVrPanelScale=: the cab panel picture's size against the
                                    // BVE window's (docs/VR.md). 0 = automatic (2560 px wide, so the board
                                    // in the headset is not limited by a small window), 1 = the window's
                                    // own size; read by the BVE side, which draws the panel apart
    bool ueAutoLamps = true;        // [UE] AutoLamps: lamps found by their looks become lights
    int ueMaxLights = 384;          // [UE] MaxLights
    double ueLightRange = 450;      // [UE] LightRange, metres ahead of the camera
    uint32_t settingsVersion = 0;   // counts the reloads of the settings while BVE runs (settingsReload)
    int headlightKey = 'L';         // [UE] HeadlightKey: head light on / off
    int highBeamKey = 'K';          // [UE] HighBeamKey: low / high beam (with Shift when it equals HeadlightKey)
    int headlightStart = 1;         // [UE] Headlight = off | on | high (blf::HeadlightState)

    // scene export for the UE5 experiment
    int exportKey = 0;              // [Export] Key: write the 3D scene of the next frame as glTF (developer's key, 0 = none)
    int autoExportFrame = 0;        // [Test] AutoExportFrame: export automatically at this scene frame
};

Config& config();
void initOnce();                  // loads config, opens log, installs hooks (idempotent)
// Settings while BVE runs: checks the settings file (settingsFile) about twice a second (call it on BVE's thread at a frame
// boundary). When the file has changed, has stood still since the last check and is complete, the
// settings that can change live are read again (iniSetting: the environment still wins), every
// change of a key of the settings window is logged ("settings: reloaded - ..."), config() gets the new
// values and true is returned with the old ones in *before. The caller applies the differences.
bool settingsReload(Config* before);

void log(const char* fmt, ...);
void logFlush();
// The settings file: the file named by the environment variable BVELIGHTUE_INI (the automated tests pass
// their own file this way and never touch the user's), otherwise bvelightue.ini next to this DLL - or, when
// BVE's folder cannot be written to, the copy of that file in the user's folder (main.cpp: chooseWriteDir, loadConfig).
const std::wstring& settingsFile();
// A setting of the settings file. Every setting is read through here. The environment variable
// BVELIGHTUE_<SECTION>_<KEY> (upper case) wins over the file. The file may be UTF-16 (with BOM), UTF-8
// (with or without BOM) or in the system code page (main.cpp, iniFileValue).
std::wstring iniSetting(const wchar_t* section, const wchar_t* key, const wchar_t* fallback);
// A whole number through iniSetting; `def` when the key is missing or empty.
int iniInt(const wchar_t* section, const wchar_t* key, int def);
// The folder of the DLSS the user installed (<base>BveLightUE-DLSS\, base = this DLL's folder when
// empty), with the trailing backslash, when it holds what frame generation (true) or the Unreal
// application's super resolution (false) needs; else empty (main.cpp, docs/DLSS.md).
std::wstring installedDlssDir(bool frameGen, const std::wstring& base = std::wstring());
// True when a new file can be made in the folder (dir with the trailing backslash): a file that goes away
// when it is closed is made there and closed (main.cpp; Program Files lets users read only).
bool folderWritable(const std::wstring& dir);
double nowSec();                 // seconds since process start of logging
// Time of the frame spent in calls that are rare but can be slow (loading and creating resources): a
// frame that takes long is logged with these (device.cpp, "hitch"). Kinds: 0 texture loaded by D3DX
// (the decoding is D3DX's own work), 1 mesh loaded or created by D3DX, 2 Create* of the device,
// 3 Unlock of a buffer or texture (with our copy), 4 preparing things for the Unreal application.
struct SlowCalls {
    double ms[5] = {};
    uint32_t n[5] = {};
};
inline SlowCalls g_slowCalls;
struct SlowScope {
    int kind;
    double t0;
    explicit SlowScope(int k) : kind(k), t0(nowSec()) {}
    ~SlowScope() { g_slowCalls.ms[kind] += (nowSec() - t0) * 1000.0, ++g_slowCalls.n[kind]; }
};
std::string narrow(const std::wstring& w);
std::string narrow(const wchar_t* w);

// ---- resource tags: which file a vertex/index buffer or texture came from ----
enum class TagKind : uint8_t {
    None,
    MeshFile,       // created inside D3DXLoadMeshFromXW
    MeshMemory,    // created inside D3DXLoadMeshFromXInMemory
    MeshGenerated,  // created inside D3DXCreateMesh / D3DXCreateMeshFVF
    TextureFile,    // D3DXCreateTextureFromFileExW
    TextureMemory,  // D3DXCreateTextureFromFileInMemoryEx
};
const char* tagKindName(TagKind k);

struct Tag {
    TagKind kind = TagKind::None;
    std::wstring name;
};

// The file being loaded by the D3DX call running on this thread (d3dx_hooks.cpp): the resources the
// device creates meanwhile are tagged with it. Only inside the call: the "weak" context that stayed
// after a mesh load until the next D3DX call (for a Clone) tagged no resource BVE draws, and could put
// a stale file name on an unrelated one.
void setLoadContext(TagKind kind, const std::wstring& name);
void endLoadContext();
const Tag* loadContext();  // null outside a D3DX call
// A tag lives in the resource's entry in the mirror registry (recorder.h, MirrorRes::tag; mirror.cpp):
// set when the device creates the resource, gone with it, never carried over to a later resource at the
// same address (review 2026-12-04, F5 / P3). Only resources created through DeviceProxy are tagged.
void tagExplicit(void* resource, TagKind kind, const std::wstring& name);
const Tag* tagOf(void* resource);         // null when untagged; valid until the resource is destroyed
bool findTag(void* resource, Tag* out);   // the same as a copy (out may be null)

void installD3DXHooks();

void setProcessMute(bool mute);

// ---- counters reported by the D3DX hooks ----
struct LoadCounters {
    long meshFile = 0, meshMemory = 0, meshGenerated = 0, meshFailed = 0;
    long texFile = 0, texMemory = 0, texFailed = 0;
};
LoadCounters& loadCounters();

} // namespace bl
