#include "uelink.h"
#include "uelink_internal.h"
#include "gpuadapter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <intrin.h>
#include <mutex>
#include <cstdio>
#include <cwctype>

namespace bl {

namespace {

constexpr uint64_t kResBytes = 256ull << 20;
constexpr uint32_t kFrameSlotBytes = 4u << 20;

using PFN_LoadSurfaceFromSurface = HRESULT(WINAPI*)(IDirect3DSurface9*, const PALETTEENTRY*, const RECT*, IDirect3DSurface9*,
                                                    const PALETTEENTRY*, const RECT*, DWORD, D3DCOLOR);
constexpr DWORD kD3DX_FILTER_NONE = 1;

// A hung application (latestImage, running): no newer picture for this long while BVE draws frames.
// Longer than any hitch of a few seconds (a big record taken in, a shader made, the engine's garbage
// collection); the first picture after a start is waited for as long as a new start's warm-up (kWarmSec),
// both counted from the link (UeLink::linkedAt_), not from the start.
constexpr double kHungSec = 10.0;
constexpr double kWarmSec = 30.0;

// An application that has not linked to BVE (UeLink::watchLink). The links measured took 4.9 to 27.4 s from
// the application's start (its logs of 2026-12-09/10, cold starts included). Past kLinkWarnSec nothing more is
// sent until it links (a later link still works, so this can be early); past kLinkGiveUpSec without a dialog
// of it open it is ended (ten times the slowest link measured, for a slow PC on its first start).
// kLinkProbeSec: how often its processes and dialogs are looked at meanwhile; kLinkProbeTextMs: the most one look
// may wait for the texts of its dialogs (on BVE's thread; WM_GETTEXT of a static control in a responsive process is
// answered at its next message, far within this).
constexpr double kLinkWarnSec = 60.0;
constexpr double kLinkGiveUpSec = 300.0;
constexpr double kLinkProbeSec = 5.0;
constexpr ULONGLONG kLinkProbeTextMs = 50;

std::wstring objectName(const wchar_t* suffix) {
    wchar_t b[96];
    swprintf(b, 96, L"BveLightUE.%lu.%s", GetCurrentProcessId(), suffix);
    return b;
}

uint8_t* mapBlock(const wchar_t* suffix, uint64_t bytes, HANDLE& handle) {
    handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, (DWORD)(bytes >> 32), (DWORD)bytes,
                                objectName(suffix).c_str());
    if (!handle) return nullptr;
    return (uint8_t*)MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
}

// The mip levels of a texture as it is sent: from w x h down, halved (at least 1), to 1 x 1 or to maxMips levels
// (0 = all); f(w, h) for each, the largest first. prepareTexture makes the levels by it and textureRecordBytes
// counts them by it, so that the two cannot part.
template <typename F>
void forEachMip(uint32_t w, uint32_t h, int maxMips, F&& f) {
    for (int level = 1;; ++level) {
        f(w, h);
        if ((w == 1 && h == 1) || (maxMips > 0 && level >= maxMips)) return;
        w = std::max<uint32_t>(w / 2, 1), h = std::max<uint32_t>(h / 2, 1);
    }
}

// One mip level from the one above (pw x ph -> w x h) by 2x2 averaging; colours are weighted by alpha so that
// transparent texels (whose colour is arbitrary) do not bleed into the edges of cut-outs.
void downsample(const std::vector<uint32_t>& cur, uint32_t pw, uint32_t ph, std::vector<uint32_t>& next, uint32_t w, uint32_t h) {
    next.resize((size_t)w * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t y0 = std::min(y * 2, ph - 1), y1 = std::min(y * 2 + 1, ph - 1);
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t x0 = std::min(x * 2, pw - 1), x1 = std::min(x * 2 + 1, pw - 1);
            const uint32_t q4[4] = {cur[(size_t)y0 * pw + x0], cur[(size_t)y0 * pw + x1], cur[(size_t)y1 * pw + x0], cur[(size_t)y1 * pw + x1]};
            uint32_t al = 0, amax = 0, r = 0, g = 0, bl = 0, r2 = 0, g2 = 0, b2 = 0;
            for (uint32_t q : q4) {
                const uint32_t qa = q >> 24;
                al += qa;
                amax = std::max(amax, qa);
                r += ((q >> 16) & 255) * qa, g += ((q >> 8) & 255) * qa, bl += (q & 255) * qa;
                r2 += (q >> 16) & 255, g2 += (q >> 8) & 255, b2 += q & 255;
            }
            if (al) r = (r + al / 2) / al, g = (g + al / 2) / al, bl = (bl + al / 2) / al;
            else r = r2 / 4, g = g2 / 4, bl = b2 / 4;
            // Thin opaque things (wires, truss members, fences) would fade away with a plain
            // average: BVE itself draws without mip maps, where they stay solid. Half way
            // between the average and the strongest texel keeps them visible in the distance.
            const uint32_t aOut = ((al + 2) / 4 + amax + 1) / 2;
            next[(size_t)y * w + x] = (aOut << 24) | (r << 16) | (g << 8) | bl;
        }
    }
}

// The size of a texture's record as prepareTexture makes it - its blf::Texture, then the 32-bit texels of every
// level of forEachMip - with the header queueRecord puts in front and its rounding; counted while a worker
// prepares it (TexJob::bytes, in texPreparing_).
uint64_t textureRecordBytes(uint32_t w, uint32_t h, int maxMips) {
    uint64_t bytes = sizeof(blf::RecordHeader) + sizeof(blf::Texture);
    forEachMip(w, h, maxMips, [&](uint32_t mw, uint32_t mh) { bytes += (uint64_t)mw * mh * sizeof(uint32_t); });
    return (bytes + 7) & ~uint64_t(7);
}

// The graphics adapter (its LUID, blformat.h's one number; 0: none) the application could not run on, for the rest
// of this BVE process (UeLink::wrongAdapter_): BVE making a new Direct3D 9 device makes a new UeLink, which must
// not start the application again on the same adapter. A real adapter's LUID is never 0.
std::atomic<uint64_t> g_wrongAdapterLuid{0};

// What of the application runs while it has not linked (UeLink::watchLink): the processes of its job (and the
// one started, should it not be in the job), by their files - relative to the folder of the started one, so
// that the launcher and the program it starts (BveLightUE\Binaries\Win64\BveLightUE.exe) are told apart - and
// the dialog windows (class #32770: message boxes and the like) these processes show, with their text. Only
// windows of these processes are looked at. The texts of a dialog's controls are asked for with a time limit:
// a process that does not answer cannot hold BVE's thread.
struct AppProbe {
    std::string processes;   // "BveLightUE.exe (pid 1234), ..."
    std::wstring dialog;     // caption and texts of the open dialogs, on one line (empty: none open)
    bool vcRuntime = false;  // one of them is the launcher's prompt for the Visual C++ runtime (asksForVcRuntime)
};

bool containsNoCase(const std::wstring& text, const wchar_t* lowNeedle) {
    std::wstring low = text;
    for (wchar_t& ch : low) ch = (wchar_t)towlower(ch);
    return low.find(lowNeedle) != std::wstring::npos;
}

// The text (not the caption) of a dialog is the prompt of Unreal's launcher (BootstrapPackagedGame, UE 5.8) for a
// missing Visual C++ runtime. Its message box says, in English only (the strings of
// Engine\Binaries\Win64\BootstrapPackagedGame-Win64-Shipping.exe): "The following component(s) are required to run
// this program:", "Microsoft Visual C++ 2015-2022 Redistributable", "Would you like to install them now?". Both
// the sentence and the component are asked for: the C runtime's own error and assert boxes are captioned
// "Microsoft Visual C++ Runtime Library" and may name Visual C++ in their text too, and the launcher's prompt for
// GameInput says "is required to run this program" without naming Visual C++ - those are a dialog, not the prompt.
bool asksForVcRuntime(const std::wstring& text) {
    return containsNoCase(text, L"required to run this program") && containsNoCase(text, L"visual c++");
}

AppProbe probeApp(HANDLE job, HANDLE process, const std::wstring& exe) {
    AppProbe r;
    std::vector<DWORD> pids;
    if (job) {
        struct {
            JOBOBJECT_BASIC_PROCESS_ID_LIST head;
            ULONG_PTR more[63];
        } list{};
        if (QueryInformationJobObject(job, JobObjectBasicProcessIdList, &list, sizeof list, nullptr) || GetLastError() == ERROR_MORE_DATA)
            for (DWORD i = 0; i < list.head.NumberOfProcessIdsInList && i < 64; ++i) pids.push_back((DWORD)list.head.ProcessIdList[i]);
    }
    const DWORD own = process ? GetProcessId(process) : 0;
    if (own && std::find(pids.begin(), pids.end(), own) == pids.end()) pids.push_back(own);
    const std::wstring dir = exe.substr(0, exe.find_last_of(L"\\/") + 1);
    for (DWORD pid : pids) {
        std::wstring name = L"(not known)";
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t path[1024];
            DWORD n = 1024;
            if (QueryFullProcessImageNameW(h, 0, path, &n)) {
                name.assign(path, n);
                if (!dir.empty() && name.size() > dir.size() && _wcsnicmp(name.c_str(), dir.c_str(), dir.size()) == 0) name.erase(0, dir.size());
            }
            CloseHandle(h);
        }
        if (!r.processes.empty()) r.processes += ", ";
        r.processes += narrow(name) + " (pid " + std::to_string(pid) + ")";
    }
    if (r.processes.empty()) r.processes = "none";
    struct Found {
        const std::vector<DWORD>* pids;
        std::vector<HWND> dialogs;
    } found{&pids, {}};
    EnumWindows(
        [](HWND w, LPARAM lp) -> BOOL {
            Found& f = *reinterpret_cast<Found*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (!IsWindowVisible(w) || std::find(f.pids->begin(), f.pids->end(), pid) == f.pids->end()) return TRUE;
            wchar_t cls[16] = L"";
            if (GetClassNameW(w, cls, 16) && wcscmp(cls, L"#32770") == 0) f.dialogs.push_back(w);
            return TRUE;
        },
        (LPARAM)&found);
    // The caption is read without asking the window (GetWindowText of another process's window); the texts of its
    // controls (a message box's text is a static control) are asked for, kLinkProbeTextMs at most for all of them
    // together: this runs on BVE's thread, and a dialog whose process is slow (not yet taken as hung) must not
    // stall BVE's frames. What is not read in that time is left out.
    const ULONGLONG textEnd = GetTickCount64() + kLinkProbeTextMs;
    for (HWND w : found.dialogs) {
        wchar_t caption[256] = L"";
        GetWindowTextW(w, caption, 256);
        std::wstring text = caption, body;  // body: the texts of its controls alone
        std::vector<HWND> statics;
        EnumChildWindows(
            w,
            [](HWND c, LPARAM lp) -> BOOL {
                wchar_t cls[16] = L"";
                if (GetClassNameW(c, cls, 16) && _wcsicmp(cls, L"Static") == 0) reinterpret_cast<std::vector<HWND>*>(lp)->push_back(c);
                return TRUE;
            },
            (LPARAM)&statics);
        for (HWND c : statics) {
            const ULONGLONG now = GetTickCount64();
            if (now >= textEnd) break;
            wchar_t t[1024] = L"";
            DWORD_PTR got = 0;
            if (SendMessageTimeoutW(c, WM_GETTEXT, 1024, (LPARAM)t, SMTO_ABORTIFHUNG | SMTO_BLOCK, (UINT)(textEnd - now), &got) && got > 0 && t[0]) {
                const std::wstring one(t, std::min<size_t>(got, 1023));
                text += (text.empty() ? L"" : L": ") + one;
                body += L" " + one;
            }
        }
        if (asksForVcRuntime(body)) r.vcRuntime = true;
        if (!r.dialog.empty()) r.dialog += L" | ";
        r.dialog += text.empty() ? L"(no text)" : text;
    }
    for (wchar_t& ch : r.dialog)
        if (ch < L' ') ch = L' ';
    if (r.dialog.size() > 600) r.dialog.resize(600);
    return r;
}

}  // namespace

// More taken out of a total than is in it: something was counted out twice, or taken out without having been
// counted in. Said once (the backlog's accounting is then wrong in the other direction: it holds back too late).
void UeLink::Counted::underflow(uint64_t total, uint64_t bytes) {
    static std::atomic<bool> told{false};
    if (told.exchange(true)) return;
    log("ue: BUG - %llu bytes were to be taken out of a total that holds %llu (textures being prepared, noteBacklog); it is set to 0",
        (unsigned long long)bytes, (unsigned long long)total);
    logFlush();
}

UeLink::~UeLink() {
    if (finishThread_.joinable()) {
        {
            std::unique_lock<std::mutex> lk(finishMx_);
            finishCv_.wait(lk, [&] { return !finishBusy_; });
            finishQuit_ = true;
        }
        finishCv_.notify_all();
        finishThread_.join();
    }
    {
        std::lock_guard<std::mutex> lk(texMx_);
        texQuit_ = true;
    }
    texCv_.notify_all();
    for (std::thread& t : texWorkers_)
        if (t.joinable()) t.join();
    texJobs_.clear();  // (their bytes go out of texPreparing_, which is gone when the members are)
    texDone_.clear();
    dump_.out.close();  // [Test] LampDump: what is left goes to the disk
    if (ctrl_) ctrl_->quit = 1;
    if (frameEvent_) SetEvent(frameEvent_);
    if (process_) {
        WaitForSingleObject(process_, 1500);  // let it leave by itself; the job object ends it otherwise
        CloseHandle(process_);
    }
    if (job_) CloseHandle(job_);
    for (auto& h : imageHandles_)
        if (h) CloseHandle(h);
    for (auto& r : images_)
        if (r) r->Release();
    for (auto& h : depthHandles_)
        if (h) CloseHandle(h);
    for (auto& r : depthImages_)
        if (r) r->Release();
    for (auto& h : motionHandles_)
        if (h) CloseHandle(h);
    for (auto& r : motionImages_)
        if (r) r->Release();
    for (auto& h : panelHandles_)
        if (h) CloseHandle(h);
    for (auto& r : panelImages_)
        if (r) r->Release();
    if (panelFenceHandle_) CloseHandle(panelFenceHandle_);
    if (panelFence_) panelFence_->Release();
    if (fenceHandle_) CloseHandle(fenceHandle_);
    if (fence_) fence_->Release();
    if (ctrl_) UnmapViewOfFile(ctrl_);
    if (res_) UnmapViewOfFile(res_);
    if (frames_) UnmapViewOfFile(frames_);
    for (HANDLE h : {ctrlMap_, resMap_, frameMap_, frameEvent_})
        if (h) CloseHandle(h);
}

// The link version this d3d9.dll speaks. BVELIGHTUE_TEST_LINKVERSION (a test aid) makes it claim another
// one, which gives a mismatching pair without building a second application.
static uint32_t ownLinkVersion() {
    static const uint32_t v = [] {
        wchar_t b[16];
        const DWORD n = GetEnvironmentVariableW(L"BVELIGHTUE_TEST_LINKVERSION", b, 16);
        const int t = (n > 0 && n < 16) ? _wtoi(b) : 0;
        return t > 0 ? (uint32_t)t : blf::kLinkVersion;
    }();
    return v;
}

bool UeLink::start(ID3D12Device* device, IDirect3DDevice9* d3d9, UINT width, UINT height) {
    dev_ = device;
    d3d9_ = d3d9;
    readSettings(true);
    resCapacity_ = kResBytes;
    frameSlotBytes_ = kFrameSlotBytes;
    ctrl_ = (blf::Control*)mapBlock(L"ctrl", blf::kControlBytes, ctrlMap_);
    res_ = mapBlock(L"res", resCapacity_, resMap_);
    frames_ = mapBlock(L"frame", (uint64_t)frameSlotBytes_ * blf::kFrameSlots, frameMap_);
    if (!ctrl_ || !res_ || !frames_) {
        log("ue: shared memory could not be created (%lu)", GetLastError());
        return false;
    }
    // Set after every frame is published (and on quit): the application sleeps on it instead of
    // spinning on frameSeq (2026-12-01 speed pass: the spin took a whole core, and with it BVE's share
    // of the shared L3 cache). An application without it falls back to polling.
    if (!frameEvent_) frameEvent_ = CreateEventW(nullptr, FALSE, FALSE, objectName(L"frameEvent").c_str());
    memset(ctrl_, 0, blf::kControlBytes);
    ctrl_->magic = blf::kMagic;
    ctrl_->version = ownLinkVersion();
    ctrl_->resCapacity = resCapacity_;
    ctrl_->frameSlotBytes = frameSlotBytes_;
    // the adapter the shared objects are made on (the renderer's device, [Render] Adapter): the application is
    // started on it and checks that it is (blformat.h, "The graphics adapter")
    {
        const LUID luid = dev_->GetAdapterLuid();
        ctrl_->adapterLuid = luidValue(luid);
        adapterIndex_ = engineAdapterIndex(luid);
        adapterAnswerTried_ = false;
        wrongAdapter_ = ctrl_->adapterLuid == g_wrongAdapterLuid.load();
        // [Test] UeAdapterIndex = N: the application's first start on that number instead, to try the check and its
        // answer on a PC with one graphics card (1 is then usually the software adapter). Read when BVE starts.
        const int forced = iniInt(L"Test", L"UeAdapterIndex", -1);
        if (forced >= 0) {
            log("ue: [Test] UeAdapterIndex = %d - the application's first start is on that adapter instead of %d", forced, adapterIndex_);
            adapterIndex_ = forced;
        }
        if (adapterIndex_ < 0)
            log("ue: the adapter of the shared pictures (LUID %08lX:%08lX) is not in DXGI's list - the application is started without -graphicsadapter and checks its adapter itself",
                (unsigned long)luid.HighPart, luid.LowPart);
    }
    // frame generation takes the depth and the object motion of every picture; it cannot be started later than
    // BVE (Renderer::applySettings), so this stands (createImages adds what the rain on the glass asks for)
    motionWanted_ = config().frameGen != 0;

    if (FAILED(dev_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))) ||
        FAILED(dev_->CreateSharedHandle(fence_, nullptr, GENERIC_ALL, objectName(L"fence").c_str(), &fenceHandle_))) {
        log("ue: shared fence could not be created");
        return false;
    }
    // the panel pictures' fence (docs/VR.md): signalled by this side, waited for by the application;
    // made always, so switching VR on while BVE runs needs no new fence
    if (FAILED(dev_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&panelFence_))) ||
        FAILED(dev_->CreateSharedHandle(panelFence_, nullptr, GENERIC_ALL, objectName(L"panelfence").c_str(), &panelFenceHandle_))) {
        log("ue: shared panel fence could not be created - no cab panel in the headset");
        if (panelFence_) panelFence_->Release(), panelFence_ = nullptr;
    }
    if (!createImages(width, height)) return false;
    if (wrongAdapter_)
        log("ue: the application is not started - earlier in this BVE process it could not run on the graphics adapter of BveLightUE's shared pictures "
            "(LUID %08lX:%08lX), which is the same now; BveLightUE draws the scene itself until BVE is started again",
            (unsigned long)(ctrl_->adapterLuid >> 32), (unsigned long)(ctrl_->adapterLuid & 0xFFFFFFFFu));
    started_ = !wrongAdapter_ && launch();
    if (!started_) {
        // the link itself works; only the application could not be started (no or wrong [UE] Path, or
        // the other side is of another release). Kept as "given up" so that a change of the settings
        // (e.g. a new [UE] Path) tries again (running(), App::Gone) without restarting BVE.
        started_ = true;
        enterGone();
        settingsVersion_ = gaveUpAt_;
    }
    return started_;
}

// One clear line, and the state the title bar shows. appVersion 0 = not known (only the exit code told).
void UeLink::refuseVersion(uint32_t appVersion, bool beforeStart) {
    versionMismatch_ = true;
    char built[48];
    if (appVersion) snprintf(built, sizeof built, "link version %u", appVersion);
    else snprintf(built, sizeof built, "another link version");
    log("ue: the Unreal application was built for %s, this d3d9.dll speaks %u - they do not belong together; the scene is drawn by BveLightUE's own renderer%s. "
        "Install the application and the d3d9.dll of the same release.",
        built, ownLinkVersion(), beforeStart ? " (the application was not started)" : "");
}

namespace {

// The cab panel picture's size for a BVE window of width x height (docs/VR.md): drawn at the
// headset's resolution, not the window's, so a small window does not make the board coarse. The
// board (100 cm wide 70 cm ahead by default) spans about 71 degrees; a Quest 3S eye (1832 px
// over roughly 96 degrees, more with Link's render resolution raised) shows some 1400-2000 px of
// it, so 2560 px wide leaves margin for a larger board or a higher Link resolution. The shape
// stays the window's. -BlVrPanelScale= (Config::vrPanelScale) overrides the ratio (1 = the
// window's own size); either way the ratio is at most 4 and neither side passes 4096 px, which
// bounds the four shared textures and the panel pass's fill cost.
void panelSize(UINT width, UINT height, float* scale, uint32_t* panelW, uint32_t* panelH) {
    float s = config().vrPanelScale;
    if (s <= 0) s = std::max(1.0f, 2560.0f / (float)std::max<UINT>(width, 1));
    s = std::min(s, 4.0f);
    if (width) s = std::min(s, 4096.0f / (float)width);
    if (height) s = std::min(s, 4096.0f / (float)height);
    *scale = s;
    *panelW = (uint32_t)std::max(1.0f, std::round((float)width * s));
    *panelH = (uint32_t)std::max(1.0f, std::round((float)height * s));
}

}  // namespace

bool UeLink::createImages(UINT width, UINT height) {
    // No generation while the textures are remade: the application opens none, and one it is opening right now
    // is dropped when it sees that the number has changed after it read depthWanted / motionWanted
    // (FBveLink::OpenImages) - so the flags it takes are always those of the generation it opens. 0 before the
    // flags are written, the new number when everything of it is there.
    ctrl_->imageGeneration = 0;
    MemoryBarrier();
    for (auto& h : imageHandles_) {
        if (h) CloseHandle(h);
        h = nullptr;
    }
    for (auto& r : images_) {
        if (r) r->Release();
        r = nullptr;
    }
    // the scene's depth and the object motion from the application: given up together
    auto dropFgImages = [&] {
        for (auto* handles : {depthHandles_, motionHandles_})
            for (uint32_t i = 0; i < blf::kImageCount; ++i) {
                if (handles[i]) CloseHandle(handles[i]);
                handles[i] = nullptr;
            }
        for (auto* images : {depthImages_, motionImages_})
            for (uint32_t i = 0; i < blf::kImageCount; ++i) {
                if (images[i]) images[i]->Release();
                images[i] = nullptr;
            }
    };
    dropFgImages();
    for (auto& h : panelHandles_) {
        if (h) CloseHandle(h);
        h = nullptr;
    }
    for (auto& r : panelImages_) {
        if (r) r->Release();
        r = nullptr;
    }
    // What the application shares besides the picture, told to it before the new generation is announced: the
    // depth of every picture for frame generation and for the rain on the glass (its refraction is weaker where
    // the scene is close behind the glass, and nothing in front of the glass is drawn into it) - the weather may
    // turn to rain while BVE runs, so the glass asks for it whenever [Glass] GlassRain is on, whatever the
    // weather; the object motion for frame generation alone.
    depthWanted_ = wantsDepth();
    ctrl_->depthWanted = depthWanted_ ? 1 : 0;
    ctrl_->motionWanted = motionWanted_ ? 1 : 0;
    // the cab panel for the headset (docs/VR.md): shared while VR mode is on
    panelWanted_ = config().vrMode && panelFence_ != nullptr;
    ctrl_->panelWanted = panelWanted_ ? 1 : 0;
    ++generation_;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    // written by the application's device and read by ours at the same time
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    for (uint32_t i = 0; i < blf::kImageCount; ++i) {
        wchar_t suffix[32];
        swprintf(suffix, 32, L"img%u.%u", generation_, i);
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&images_[i]));
        if (SUCCEEDED(hr)) hr = dev_->CreateSharedHandle(images_[i], nullptr, GENERIC_ALL, objectName(suffix).c_str(), &imageHandles_[i]);
        if (FAILED(hr)) {
            log("ue: shared image %u could not be created 0x%08lX", i, hr);
            return false;
        }
    }
    if (depthWanted_) {
        // the application writes the scene depth of each picture here and, for frame generation, what moved by
        // itself in it (blf::ImageCamera::motionFromSeq). Frame generation needs both: without one, neither.
        auto make = [&](DXGI_FORMAT format, const wchar_t* name, uint32_t i, ID3D12Resource** image, HANDLE* handle) {
            d.Format = format;
            wchar_t suffix[32];
            swprintf(suffix, 32, L"%ls%u.%u", name, generation_, i);
            HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       IID_PPV_ARGS(image));
            if (SUCCEEDED(hr)) hr = dev_->CreateSharedHandle(*image, nullptr, GENERIC_ALL, objectName(suffix).c_str(), handle);
            if (FAILED(hr)) log("ue: shared %ls texture %u could not be created 0x%08lX - no scene depth for frame generation and the glass", name, i, hr);
            return SUCCEEDED(hr);
        };
        for (uint32_t i = 0; i < blf::kImageCount; ++i) {
            if (make(DXGI_FORMAT_R32_FLOAT, L"depth", i, &depthImages_[i], &depthHandles_[i]) &&
                (!motionWanted_ || make(DXGI_FORMAT_R16G16_FLOAT, L"motion", i, &motionImages_[i], &motionHandles_[i])))
                continue;
            dropFgImages();
            break;
        }
    }
    panelWidth_ = panelHeight_ = 0;
    panelScale_ = 1;
    ctrl_->panelWidth = ctrl_->panelHeight = 0;
    if (panelWanted_) {
        // drawn by this side (the renderer, over transparency), read by the application; at the
        // headset's resolution rather than the window's (panelSize above), told to the application
        // in panelWidth / panelHeight before the generation is announced
        panelSize(width, height, &panelScale_, &panelWidth_, &panelHeight_);
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.Width = panelWidth_;
        d.Height = panelHeight_;
        for (uint32_t i = 0; i < blf::kImageCount; ++i) {
            wchar_t suffix[32];
            swprintf(suffix, 32, L"panel%u.%u", generation_, i);
            HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON,
                                                       nullptr, IID_PPV_ARGS(&panelImages_[i]));
            if (SUCCEEDED(hr))
                hr = dev_->CreateSharedHandle(panelImages_[i], nullptr, GENERIC_ALL, objectName(suffix).c_str(),
                                              &panelHandles_[i]);
            if (FAILED(hr)) {
                log("ue: shared panel texture %u could not be created 0x%08lX - no cab panel in the headset", i, hr);
                panelWanted_ = false;
                ctrl_->panelWanted = 0;
                panelWidth_ = panelHeight_ = 0;
                panelScale_ = 1;
                for (auto& h : panelHandles_) {
                    if (h) CloseHandle(h);
                    h = nullptr;
                }
                for (auto& r : panelImages_) {
                    if (r) r->Release();
                    r = nullptr;
                }
                break;
            }
        }
        if (panelWanted_) {
            ctrl_->panelWidth = panelWidth_;
            ctrl_->panelHeight = panelHeight_;
            log("ue: shared panel textures %ux%u (%.2fx the %ux%u window), generation %u (VR cab panel)",
                panelWidth_, panelHeight_, panelScale_, width, height, generation_);
        }
    }
    for (auto& cam : ctrl_->cams) cam.frameSeq = 0;
    for (auto& info : ctrl_->images) info.fenceValue = UINT64_MAX;
    for (auto& info : ctrl_->panels) info.fenceValue = UINT64_MAX;
    ctrl_->width = width;
    ctrl_->height = height;
    MemoryBarrier();
    ctrl_->imageGeneration = generation_;
    // the application needs a moment to take up the new images: the time without a picture starts anew (watchHang)
    stallSec_ = 0;
    stallFrames_ = 0;
    log("ue: shared images %ux%u, generation %u", width, height, generation_);
    return true;
}

void UeLink::resize(UINT width, UINT height) {
    if (!ctrl_ || (ctrl_->width == width && ctrl_->height == height)) return;
    waitFinish();
    createImages(width, height);
}

bool UeLink::wantsDepth() const { return motionWanted_ || config().glassRain; }

bool UeLink::depthSettingChanged() const {
    // (the panel's sharing follows VR mode the same way: switching it while BVE runs remakes the
    // shared textures with or without the panel pictures; so does a -BlVrPanelScale= change)
    if (!ctrl_) return false;
    if (depthWanted_ != wantsDepth() || panelWanted_ != (config().vrMode && panelFence_ != nullptr)) return true;
    if (!panelWanted_) return false;
    float scale;
    uint32_t w, h;
    panelSize(ctrl_->width, ctrl_->height, &scale, &w, &h);
    return w != panelWidth_ || h != panelHeight_;
}

// The renderer drew panel picture `index` and signalled the panel fence behind it on its queue:
// announce it for the application (it waits for the fence value before it reads the texture).
void UeLink::announcePanel(uint32_t index, uint32_t frameSeq, uint64_t fenceValue) {
    if (!ctrl_ || index >= blf::kImageCount) return;
    volatile blf::ImageInfo& info = ctrl_->panels[index];
    info.fenceValue = UINT64_MAX;  // not valid while it is being rewritten
    MemoryBarrier();
    info.frameSeq = frameSeq;
    info.generation = generation_;
    MemoryBarrier();
    info.fenceValue = fenceValue;
    ctrl_->panelLatest = index;
}

void UeLink::remakeImages() {
    if (!ctrl_) return;
    waitFinish();
    createImages(ctrl_->width, ctrl_->height);
}

bool UeLink::launch() {
    const Config& cfg = config();
    std::wstring exe = cfg.uePath;
    // every attempt starts without the refusal of the one before: a path that does not exist (after
    // [UE] Path was changed) is "not found", not another version mismatch (review 2026-12-04)
    versionMismatch_ = false;
    if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log("ue: application not found: %s", narrow(exe).c_str());
        return false;
    }
    // linkversion.txt next to the application (written by tools/ue5/package.ps1): its link version, so
    // that a package of another release is not even started. No file (an older package): started as before.
    {
        const std::wstring vf = exe.substr(0, exe.find_last_of(L"\\/") + 1) + L"linkversion.txt";
        if (FILE* f = _wfopen(vf.c_str(), L"rb")) {
            char line[32] = "";
            const bool got = fgets(line, sizeof line, f) != nullptr;
            fclose(f);
            const long v = got ? atol(line) : 0;
            if (v > 0 && (uint32_t)v != ownLinkVersion()) {
                refuseVersion((uint32_t)v, true);
                return false;
            }
        }
    }
    ctrl_->appLinkVersion = 0;
    ctrl_->appResult = blf::APP_NONE;
    ctrl_->appAdapterLuid = 0;
    ctrl_->appAdapterIndex = -1;
    // The application writes its logs, settings and crash records into its project folder's Saved
    // (<folder of BveLightUE.exe>\BveLightUE\Saved, or two folders up from ...\Binaries\Win64\ when the
    // program itself is named). Where that cannot be written to (Program Files), UE's own switch
    // -SaveToUserDir moves Saved to %LOCALAPPDATA%\BveLightUE\Saved (FPaths::ProjectUserDir), the same
    // folder the DLL writes to in that case (main.cpp chooseWriteDir). Looked at on every start: the
    // path may have changed.
    // A layout this does not know (no such project folder): left to the application, without the switch.
    const wchar_t* saveArg = L"";
    {
        std::wstring exeDir = exe.substr(0, exe.find_last_of(L"\\/"));
        std::replace(exeDir.begin(), exeDir.end(), L'/', L'\\');
        std::wstring project;
        static const wchar_t kBin[] = L"\\Binaries\\Win64";
        const size_t tail = wcslen(kBin);
        if (exeDir.size() > tail && _wcsicmp(exeDir.c_str() + exeDir.size() - tail, kBin) == 0)
            project = exeDir.substr(0, exeDir.size() - tail) + L"\\";
        else
            project = exeDir + L"\\BveLightUE\\";
        const std::wstring saved = project + L"Saved\\";
        const bool savedThere = GetFileAttributesW(saved.c_str()) != INVALID_FILE_ATTRIBUTES;
        const bool projectThere = GetFileAttributesW(project.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (projectThere && !folderWritable(savedThere ? saved : project)) {
            saveArg = L" -SaveToUserDir";
            log("ue: the application's folder cannot be written to (%s): started with -SaveToUserDir (its Saved goes to %%LOCALAPPDATA%%\\BveLightUE\\Saved)",
                narrow(savedThere ? saved : project).c_str());
        }
    }
    // The adapter of the shared objects (gpuadapter.cpp, engineAdapterIndex: how the engine reads these two).
    // Before [UE] Args: the engine takes the first of a switch given twice, and the shared objects open on
    // no other adapter. The engine finds "graphicsadapter=" anywhere on the command line (r.GraphicsAdapter= too).
    wchar_t adapterArg[64] = L"";
    if (adapterIndex_ >= 0) {
        swprintf(adapterArg, 64, L" -gpupreference=2 -graphicsadapter=%d", adapterIndex_);
        if (!adapterArgsTold_ && (containsNoCase(cfg.ueArgs, L"-gpupreference=") || containsNoCase(cfg.ueArgs, L"graphicsadapter="))) {
            adapterArgsTold_ = true;
            log("ue: [UE] Args names a graphics adapter of its own (-gpupreference= / -graphicsadapter=) - it does not count: the application is started on the adapter of BveLightUE's shared pictures with%ls ahead of [UE] Args",
                adapterArg);
        }
    }
    // VR display (docs/VR.md): the application's own log (the vr: lines, DLSS, OpenXR) has to be
    // findable. Its default place (Saved\Logs of the project folder, or of %LOCALAPPDATA% with
    // -SaveToUserDir above) was not there on the user's PC - the folder under Program Files is not
    // written to without administrator rights, and which of the two applies depends on how BVE was
    // started. In VR mode the log is therefore named outright (-abslog) into the same folder as
    // this DLL's log, next to it. Outside VR nothing changes.
    std::wstring logArg;
    if (cfg.vrMode && !cfg.logDir.empty()) {
        CreateDirectoryW(cfg.logDir.c_str(), nullptr);
        const std::wstring ueLog = cfg.logDir + L"BveLightUE_ue_" + cfg.runTag + L".log";
        logArg = L" -abslog=\"" + ueLog + L"\"";
        log("ue: VR mode: the application's log goes to %s", narrow(ueLog).c_str());
    }
    // VR controller learn mode (docs/VR.md) saves its assignments into [UE] Args of the
    // settings file this DLL actually reads, so the application is told which file that is.
    std::wstring iniArg;
    if (cfg.vrMode && !settingsFile().empty())
        iniArg = L" -BlVrIniPath=\"" + settingsFile() + L"\"";
    std::vector<wchar_t> args(cfg.ueArgs.size() + exe.size() + logArg.size() + iniArg.size() + 320);
    swprintf(args.data(), args.size(), L"\"%s\" -BveLink=%lu -windowed -ResX=%u -ResY=%u -nosound -nosplash -unattended%s%s%s%s %s", exe.c_str(),
             GetCurrentProcessId(), ctrl_->width, ctrl_->height, saveArg, adapterArg, logArg.c_str(), iniArg.c_str(), cfg.ueArgs.c_str());
    // The job object ends the application (and the processes it starts) when BVE goes away, however
    // that happens. A new one for every start: a job that was ended (a hung application) takes no
    // new process (error 5, seen 2026-12-04), and the one before has nothing left in it by now (appGone).
    if (job_) CloseHandle(job_);
    job_ = CreateJobObjectW(nullptr, nullptr);
    if (job_) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    // The new job carries no limit of cores: the application starts on all of BVE's processors, and
    // paceCores sets the limit again when [UE] Cores or BVE's frames ask for it.
    coresConfined_ = false;
    coresFixed_ = 0;
    coresFailMask_ = 0;
    // its settings, as it is started with them (blformat.h: it compares later settings with these)
    const std::string u8 = narrow(cfg.ueArgs);
    writeArgs(u8.size() < blf::kArgsBytes ? u8 : std::string(), true);
    sentArgs_ = cfg.ueArgs;
    answeredSeq_ = ctrl_->settingsSeq;
    launchPath_ = cfg.uePath;
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::wstring dir = exe.substr(0, exe.find_last_of(L"\\/"));
    if (!CreateProcessW(nullptr, args.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, dir.c_str(), &si, &pi)) {
        log("ue: could not start the application (%lu)", GetLastError());
        return false;
    }
    // Outside the job nothing ends it with BVE, and ending it after a hang reaches only this process
    // (not the ones it started): said in the log, so a later "does not end" can be understood.
    if (job_ && !AssignProcessToJobObject(job_, pi.hProcess))
        log("ue: the application could not be put into BVE's job (error %lu) - it may outlive BVE", GetLastError());
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    launchedAt_ = nowSec();
    coresChangedAt_ = launchedAt_, coresHoldUntil_ = 0, coresWinStart_ = 0;
    // not linked yet (watchLink)
    linkedAt_ = 0;
    linkPaused_ = false;
    probeAt_ = 0;
    dialogSeenAt_ = 0;
    dialogKind_ = 0;
    dialogText_.clear();
    linkLogLeft_ = 10;
    queueDropped_ = false;
    holdTold_ = false;
    log("ue: application started (pid %lu): %s", pi.dwProcessId, narrow(args.data()).c_str());
    return true;
}

// ---- cores of the application
//
// The application's CPU work on a heavy route pushes BVE's data out of the L3 cache that all cores
// share, and BVE's own work gets slower. Confined to a few cores, the application still keeps up with
// BVE while BVE's frames are long, and BVE gets faster. On a light route (short frames) the confined
// application cannot keep up (pictures are repeated or left out). So by default (Cores = auto) it is confined only while BVE's frames are long, and let go again when
// they get short or when the application falls behind.
namespace {
DWORD_PTR coresMask(int want, DWORD_PTR system) {
    int have = 0;
    for (DWORD_PTR b = system; b; b &= b - 1) ++have;
    if (want <= 0 || want >= have) return system;
    DWORD_PTR mask = 0;
    for (int bit = (int)(sizeof(DWORD_PTR) * 8) - 1, n = 0; bit >= 0 && n < want; --bit)  // the last ones: BVE starts low
        if (system & ((DWORD_PTR)1 << bit)) mask |= (DWORD_PTR)1 << bit, ++n;
    return mask;
}
}  // namespace

void UeLink::applyCores(bool confine, const char* why) {
    if (!job_) return;
    // BVE's own mask is the base: the application started with it, and what the user (or a tool)
    // has limited BVE to is not widened for the application (review 2026-12-02)
    DWORD_PTR proc = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &system) || !proc) return;
    const DWORD_PTR sys = proc;
    int count = 0;
    for (DWORD_PTR b = sys; b; b &= b - 1) ++count;
    const int fixed = config().ueCores;
    // auto on a small processor (under 8 logical processors): the application needs what there is
    if (confine && fixed <= 0 && count < 8) {
        coresChangedAt_ = nowSec();
        coresHoldUntil_ = coresChangedAt_ + 3600.0;
        return;
    }
    const DWORD_PTR mask = confine ? coresMask(fixed > 0 ? fixed : std::max(2, count / 4), sys) : sys;
    // The staged .exe is a launcher that starts the real process, and that one starts helpers. The
    // limit is set on the job, so Windows gives it to every process of the job, also to those started
    // later, and none of them can widen it. (A mask set on each process with SetProcessAffinityMask
    // did not hold: the real process could be back on all logical processors some seconds later.)
    const bool ok = setJobAffinity(mask);
    const DWORD err = ok ? 0 : GetLastError();
    coresChangedAt_ = nowSec();  // the time of the attempt: the next one is not before a second later (paceCores)
    if (!ok) {
        // coresConfined_ / coresFixed_ stay what the job really carries, so paceCores tries again and
        // launch() knows there is a limit to take off; said once for a mask (review 2026-12-04)
        if (coresFailMask_ != mask)
            log("ue: could not set the application's cores (%s; mask %llx, error %lu) - it is tried again", why,
                (unsigned long long)mask, err);
        coresFailMask_ = mask;
        return;
    }
    coresFailMask_ = 0;
    coresConfined_ = confine;
    coresFixed_ = confine ? fixed : 0;  // the [UE] Cores this was done for: another number is applied anew
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai{};
    QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &ai, sizeof ai, nullptr);
    log("ue: application %s (%s; mask %llx, %lu process(es))", confine ? "confined to fewer cores" : "on all cores again", why,
        (unsigned long long)mask, ai.ActiveProcesses);
}

// The processors the processes of the job may run on (the limit of the job: for all of them, now and
// when one is started). The job keeps ending them when BVE goes away.
bool UeLink::setJobAffinity(DWORD_PTR mask) {
    if (!job_ || !mask) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_AFFINITY;
    li.BasicLimitInformation.Affinity = mask;
    return SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li) != 0;
}

void UeLink::paceCores(double frameMs, uint32_t paceMisses) {
    if (!started_ || app_ != App::Live || !process_) return;
    const int mode = config().ueCores;
    const double now = nowSec();
    if (mode > 0) {  // always confined; again when the number was changed while running (2 -> 4), at most once a second
        if ((!coresConfined_ || coresFixed_ != mode) && now - coresChangedAt_ >= 1.0) applyCores(true, "[UE] Cores");
        return;
    }
    if (mode == 0) {
        if (coresConfined_ && now - coresChangedAt_ >= 1.0) applyCores(false, "[UE] Cores = all");
        return;
    }
    // auto: what a fixed number confined before goes first
    if (coresConfined_ && coresFixed_ > 0) {
        if (now - coresChangedAt_ >= 1.0) applyCores(false, "[UE] Cores = auto");
        return;
    }
    // over windows of 2 s
    const uint32_t misses = paceMisses >= coresLastMisses_ ? paceMisses - coresLastMisses_ : paceMisses;  // the renderer resets its count
    coresLastMisses_ = paceMisses;
    if (coresWinStart_ == 0) coresWinStart_ = now, coresWinMs_ = 0, coresWinFrames_ = 0, coresWinMisses_ = 0;
    // a loading pause is not a long frame (one long frame while the scenario loads would confine the
    // application on a light route)
    if (frameMs < 250.0) coresWinMs_ += frameMs, ++coresWinFrames_, coresWinMisses_ += misses;
    if (now - coresWinStart_ < 2.0) return;
    if (coresWinFrames_ < 20) {  // too few frames to judge (loading)
        coresWinStart_ = 0;
        return;
    }
    const double avg = coresWinMs_ / std::max(1u, coresWinFrames_);
    const double missShare = (double)coresWinMisses_ / std::max(1u, coresWinFrames_);
    coresWinStart_ = 0;
    if (now - launchedAt_ < 20.0 || now - coresChangedAt_ < 5.0) return;  // loading, or just changed
    if (!coresConfined_) {
        // long frames (under about 70 fps): the application has time to spare on fewer cores
        if (avg > 14.0 && now >= coresHoldUntil_) applyCores(true, "BVE's frames are long");
    } else if (missShare > 0.05) {
        applyCores(false, "the application fell behind");
        coresHoldUntil_ = now + 30.0;
    } else if (avg < 10.0) {
        applyCores(false, "BVE's frames are short");
    }
}

// Writes the arguments for the application (blformat.h, "Settings while BVE runs"): settingsSeq is odd
// while settingsArgs is rewritten. launch: also as the arguments it starts with (before it starts).
void UeLink::writeArgs(const std::string& args, bool launch) {
    volatile uint32_t& seq = ctrl_->settingsSeq;
    const uint32_t odd = (seq + 1) | 1;
    seq = odd;
    MemoryBarrier();
    const size_t n = std::min<size_t>(args.size(), blf::kArgsBytes - 1);
    memset(ctrl_->settingsArgs, 0, blf::kArgsBytes);
    memcpy(ctrl_->settingsArgs, args.data(), n);
    if (launch) {
        memset(ctrl_->launchArgs, 0, blf::kArgsBytes);
        memcpy(ctrl_->launchArgs, args.data(), n);
    }
    MemoryBarrier();
    seq = odd + 1;
}

void UeLink::closeProcess() {
    if (process_) CloseHandle(process_);
    process_ = nullptr;
}

// The application and everything it started have ended (the staged .exe is a launcher that starts
// the real process and waits for it; a crash may leave the engine's crash reporter behind).
bool UeLink::appGone() {
    if (process_ && WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) return false;
    if (job_) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai{};
        if (QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &ai, sizeof ai, nullptr) && ai.ActiveProcesses > 0) return false;
    }
    return true;
}

// Asks the application to end; running() waits for it (and ends it after 3 s), then starts it again
// when `again`. BveLightUE draws the scene itself meanwhile.
void UeLink::stopApp(const char* why, bool again) {
    waitFinish();
    log("ue: the application is stopped (%s)%s", why, again ? " - it is started again with the settings of now" : "");
    logFlush();
    ctrl_->quit = 1;
    if (frameEvent_) SetEvent(frameEvent_);
    app_ = App::Stopping;
    stopAt_ = nowSec();
    restartWanted_ = again;
    terminated_ = false;
    giveUpAfterStop_ = false;  // (set by the caller after this when it gives up)
}

// The application has nothing (it has ended, or is about to be started anew). Every mesh, material and
// texture counts as given back on the other side, so that each is sent again (resendMesh, resendMaterial;
// textures are read from BVE again) as soon as a frame draws it - through the same budget as anything new.
// What waited for room in the ring and the textures being prepared are dropped, and their memory freed.
void UeLink::forgetSent() {
    waitFinish();
    {
        std::lock_guard<std::mutex> lk(texMx_);
        texJobs_.clear();
        texDone_.clear();  // (what a worker finishes later finds no TexState and is dropped)
    }
    std::deque<std::vector<uint8_t>>().swap(pending_);
    pendingBytes_ = 0;
    textures_.clear();  // (texPreparing_ keeps only a job a worker has in hand, until drainTextures drops its result)
    heldTexBytes_ = 0;
    std::fill(meshSide_.begin(), meshSide_.end(), (uint8_t)0);
    std::fill(matSide_.begin(), matSide_.end(), (uint8_t)0);
    heldMeshBytes_ = 0;
    const uint32_t now = std::max(useFrame_, 1u);
    for (auto& u : units_)
        if (!u.second.releasedAt) u.second.releasedAt = now;
    for (auto& m : matInfo_)
        if (!m.second.releasedAt) m.second.releasedAt = now;
    noteBacklog();
}

// Given up (until a setting changes) and switched off: nothing is sent to the application any more, so what
// was queued for it goes now (forgetSent) instead of staying in memory. Every way back to a start goes through
// relaunch(), whose forgetOtherSide sends the whole scene to the new application.
void UeLink::enterGone() {
    app_ = App::Gone;
    gaveUpAt_ = config().settingsVersion;
    forgetSent();
}

void UeLink::enterOff() {
    app_ = App::Off;
    forgetSent();
}

// Before a new start: the new application has nothing (forgetSent), and the shared memory starts over (the
// old application has ended: nobody reads it).
void UeLink::forgetOtherSide() {
    forgetSent();
    shownSeq_ = 0;
    ctrl_->quit = 0;
    ctrl_->resRead = 0;
    ctrl_->resWrite = 0;
    ctrl_->ueState = 0;
    ctrl_->ueFrames = 0;
    ctrl_->ueFrameMs = 0;
    ctrl_->ueFrameSeq = 0;
    for (auto& info : ctrl_->images) info.fenceValue = UINT64_MAX, info.frameSeq = 0;
    ctrl_->imageLatest = 0;
    ctrl_->skyOpen = 1.0f;
    for (auto& cam : ctrl_->cams) cam.frameSeq = 0;
    ctrl_->settingsDone = 0;
    ctrl_->settingsResult = blf::SETTINGS_NONE;
    resetHangWatch();
}

// A new start: nothing is known of its pictures yet.
void UeLink::resetHangWatch() {
    newestPicture_ = 0;
    stallSec_ = 0;
    stallCheckAt_ = 0;
    stallFrames_ = 0;
    stallUeFrames_ = ctrl_ ? ctrl_->ueFrames : 0;
    hung_ = false;
}

// latestImage, once in each frame BVE draws through the application: is it still making pictures?
// newest: frame number of the newest finished picture of the current images (0: none). True: it made
// no newer one for kHungSec of BVE's drawing - taken as hung (running() ends it and starts it again).
// Not before its picture is used at all (latestImage: started, warm), and its first picture may take as
// long as the warm-up of a new start, counted from the link (an application that linked late may still
// have its first shaders to make).
bool UeLink::watchHang(uint32_t newest) {
    const double now = nowSec();
    const double dt = stallCheckAt_ > 0 ? std::min(now - stallCheckAt_, 0.25) : 0.0;  // a pause of BVE or a loading screen does not count
    stallCheckAt_ = now;
    if (newest && (!newestPicture_ || (int32_t)(newest - newestPicture_) > 0)) {
        newestPicture_ = newest;
        stallSec_ = 0;
        stallFrames_ = 0;
        stallUeFrames_ = ctrl_->ueFrames;
        return false;
    }
    if (!newestPicture_ && (linkedAt_ == 0 || now - linkedAt_ < kWarmSec)) {  // (0: linked in this very frame, running() sees it next)
        stallUeFrames_ = ctrl_->ueFrames;
        return false;
    }
    stallSec_ += dt;
    ++stallFrames_;
    if (stallSec_ < kHungSec) return false;
    hung_ = true;
    return true;
}

// running(), while the application lives: true once it has linked to BVE, and until kLinkWarnSec after its
// start. Past that and not linked, it is sent nothing (false: submit is not called; what was made stays
// queued - nothing is dropped, so a late link needs no new start) and looked at every kLinkProbeSec: what of
// it runs, whether one of its processes shows a dialog. Past kLinkGiveUpSec - from its start, or from the
// last time a dialog of it was seen open - with no dialog open it is ended and given up; with a dialog open
// it is left alone, but what was queued for it is dropped then, and a link after that starts it again.
bool UeLink::watchLink(double now) {
    if (ctrl_->appResult == blf::APP_LINKED || ctrl_->ueState != 0) {
        if (queueDropped_) {
            // what was made for it was dropped while its dialog stayed open (below): it would miss part of the scene
            stopApp("it has linked to BVE after what was made for it had been dropped - started again so that it gets the whole scene", true);
            return false;
        }
        if (linkedAt_ == 0) {
            linkedAt_ = now;
            if (!linkPaused_) {
                log("ue: the application has linked to BVE (seen %.1f s after its start)", now - launchedAt_);
            } else {
                // What was made before is all still queued, in order, and goes first; then what is drawn from
                // now on. Its picture is used once it has caught up, as after a new start (warm_).
                linkPaused_ = false;
                dialogKind_ = 0;
                warm_ = false;
                warmFrames_ = 0;
                log("ue: the application has linked to BVE %.0f s after its start - the scene goes to it again (%.0f MB waited for it); its picture is used once it has caught up",
                    now - launchedAt_, (pendingBytes_ + ringBytes()) / 1048576.0);
                logFlush();
            }
        }
        return true;
    }
    if (now - launchedAt_ < kLinkWarnSec) return true;
    if (linkPaused_ && now < probeAt_) return false;
    probeAt_ = now + kLinkProbeSec;
    const AppProbe p = probeApp(job_, process_, launchPath_);
    const int kind = p.dialog.empty() ? 0 : p.vcRuntime ? 2 : 1;
    if (kind) dialogSeenAt_ = now;
    auto dialogSays = [&]() -> std::string {
        if (kind == 2)
            return "a dialog of it is open: \"" + narrow(p.dialog) +
                   "\" - the Microsoft Visual C++ Redistributable (x64) is missing on this PC: install it from Microsoft (or through the dialog), then the application can start";
        if (kind == 1) return "a dialog of it is open: \"" + narrow(p.dialog) + "\" - it waits for an answer there";
        return "no dialog of it is open";
    };
    if (!linkPaused_) {
        linkPaused_ = true;
        log("ue: the application has not linked to BVE %.0f s after its start - nothing more is sent to it until it links (what was made stays queued for it; BveLightUE draws the scene itself). "
            "Its processes: %s; %s. Without a dialog open it is ended once %.0f s have passed since its start (or since its dialog was closed).",
            now - launchedAt_, p.processes.c_str(), dialogSays().c_str(), kLinkGiveUpSec);
        logFlush();
    } else if (p.dialog != dialogText_ && linkLogLeft_ > 0) {
        --linkLogLeft_;
        log("ue: still not linked %.0f s after its start; %s (its processes: %s)", now - launchedAt_, kind ? dialogSays().c_str() : "its dialog was closed", p.processes.c_str());
    }
    dialogKind_ = kind;
    dialogText_ = p.dialog;
    if (!kind && now - std::max(launchedAt_, dialogSeenAt_) >= kLinkGiveUpSec) {
        char since[64] = "", why[320];
        if (dialogSeenAt_ > 0) snprintf(since, sizeof since, " (%.0f s after its dialog was closed)", now - dialogSeenAt_);
        snprintf(why, sizeof why, "it has not linked to BVE %.0f s after its start%s and shows no dialog - not started again until a setting changes (another start would wait the same way)",
                 now - launchedAt_, since);
        stopApp(why, false);
        giveUpAfterStop_ = true;
        return false;
    }
    if (kind && now - launchedAt_ >= kLinkGiveUpSec && !holdTold_) {
        // The dialog may stay open for good: what was made for the application is not kept any longer. It is not
        // ended (that would close the dialog); should it link after all, it is started again (above), which sends
        // it the whole scene.
        holdTold_ = true;
        const double mb = (pendingBytes_ + texPreparing_) / 1048576.0;
        forgetSent();
        queueDropped_ = true;
        log("ue: the application has not linked %.0f s after its start, but a dialog of it is open - it is not ended while the dialog is open; "
            "what was made for it is dropped (%.0f MB), and it is started again should it link later",
            now - launchedAt_, mb);
        logFlush();
    }
    return false;
}

UeLink::Status UeLink::status() const {
    if (versionMismatch_) return Status::VersionMismatch;
    switch (app_) {
    case App::Live:
        if (!linkPaused_) return Status::Starting;
        return dialogKind_ == 2 ? Status::UnlinkedVcRuntime : dialogKind_ == 1 ? Status::UnlinkedDialog : Status::Unlinked;
    case App::Stopping:
        return giveUpAfterStop_ ? Status::Stopped : restartWanted_ ? Status::Starting : Status::Off;
    case App::Waiting:
        return Status::Starting;
    case App::Off:
        return Status::Off;
    case App::Gone:
        return wrongAdapter_ ? Status::WrongAdapter : Status::Stopped;
    }
    return Status::Starting;
}

void UeLink::relaunch() {
    forgetOtherSide();
    ++appStarts;
    warm_ = false;
    warmFrames_ = 0;
    if (launch()) {
        app_ = App::Live;
        log("ue: application started again (%u since BVE started) - its picture is used once it has the scene", appStarts);
    } else {
        // given up until the user changes a setting (App::Gone); a version mismatch was said already (refuseVersion)
        enterGone();
        if (!versionMismatch_)
            log("ue: the application could not be started again - BveLightUE draws the scene itself (a change of the settings tries again)");
    }
    logFlush();
}

// Every setting this side takes, and the only place that reads them (review 2026-12-04, uelink C6):
// from start() with atStart, and from running() after each change of the settings (settingsVersion).
// All go through iniSetting / iniInt, so BVELIGHTUE_<SECTION>_<KEY> and BVELIGHTUE_INI act on them. What
// shapes things already built or started (the keys "after restarting BVE" of main.cpp's kWatched, the
// modes of the submit thread and the draw memo, the track fix) is taken at the start only; the rest acts
// from the next frame. The lamps' keys come parsed from config() (readUeSettings).
void UeLink::readSettings(bool atStart) {
    const Config& cfg = config();
    if (atStart) {
        layerStep_ = (float)iniInt(L"UE", L"LayerStepTenthMm", 40) * 1e-4f;  // 4 mm
        maxMips_ = iniInt(L"Test", L"UeMaxMips", 0);
        trackLog_ = iniInt(L"Test", L"TrackLog", 0) != 0;
        textureThreads_ = iniInt(L"UE", L"TextureThreads", 1) != 0;
        newPerFrameMs_ = (double)iniInt(L"UE", L"NewPerFrameMs", 4);
        finishMode_ = iniInt(L"UE", L"SubmitThread", 1) != 0 ? 1 : 0;
        log("ue: the second half of a frame's preparation (camera, placement, lights, sending) runs %s", finishMode_ ? "on a thread of its own" : "on BVE's thread ([UE] SubmitThread=0)");
        profileDraws_ = iniInt(L"UE", L"SubmitProfile", 0) != 0 ? 1 : 0;
        memoMode_ = iniInt(L"UE", L"DrawMemo", 1) != 0 ? 1 : 0;
        memoCheck_ = memoMode_ > 0 && iniInt(L"UE", L"CacheCheck", 0) != 0;
        log("ue: remembered draw resolutions %s%s", memoMode_ ? "on" : "off ([UE] DrawMemo=0)", memoCheck_ ? ", every one checked ([UE] CacheCheck=1)" : "");
        trackOn_ = iniInt(L"Sun", L"FromTrack", 1) != 0;
        trackLag_ = _wtof(iniSetting(L"Sun", L"TrackLagM", L"0").c_str());
        trackLogSec_ = _wtof(iniSetting(L"Sun", L"TrackLogSec", L"5").c_str());
        // [Test] UeBacklogMB = N: the queue for the application is held under N MB (down to half of it) instead
        // of kBacklogHighBytes / kBacklogLowBytes, so that holding back (noteBacklog) is exercised on ordinary runs
        const int backlogMb = iniInt(L"Test", L"UeBacklogMB", 0);
        backlogHigh_ = backlogMb > 0 ? std::min<uint64_t>((uint64_t)backlogMb << 20, kBacklogHighBytes) : kBacklogHighBytes;
        backlogLow_ = backlogMb > 0 ? backlogHigh_ / 2 : kBacklogLowBytes;
        if (backlogMb > 0) log("ue: [Test] UeBacklogMB = %d - new things for the application wait while more than %.0f MB is queued for it, until it is down to %.0f MB", backlogMb,
                               backlogHigh_ / 1048576.0, backlogLow_ / 1048576.0);
        // a test aid, from the environment only: every part looked at for lamps is logged with what was found out about it
        wchar_t b[8];
        const DWORD n = GetEnvironmentVariableW(L"BVELIGHTUE_LAMPAUDIT", b, 8);
        lampAudit_ = n > 0 && n < 8 && b[0] == L'1';
        // the detection (lamps.cpp) writes its lines through this
        lampLog_.sink = [](void*, const char* line) { log("%s", line); };
        lampLog_.audit = lampAudit_;
        // [Test] LampDump = <folder>: the lamp corpus (lampcorpus.h). Empty: off.
        dump_.root = iniSetting(L"Test", L"LampDump", L"");
        while (!dump_.root.empty() && (dump_.root.back() == L'\\' || dump_.root.back() == L'/' || dump_.root.back() == L' ')) dump_.root.pop_back();
        lampDumpOn_ = !dump_.root.empty();
        if (lampDumpOn_) log("lamp corpus: on ([Test] LampDump = %s) - one folder per scenario load", narrow(dump_.root).c_str());
    }
    // [Sun]: the sun by the time of day
    {
        const double ts = iniTimeScale_, off = iniOffsetMin_;
        const int mode = sunMode_, mo = iniMonth_, dy = iniDay_;
        iniTimeScale_ = std::max(_wtof(iniSetting(L"Sun", L"TimeScale", L"1").c_str()), 0.0);
        iniOffsetMin_ = _wtof(iniSetting(L"Sun", L"TimeOffsetMin", L"0").c_str());
        const std::wstring m = iniSetting(L"Sun", L"ByTime", L"auto");
        sunMode_ = _wcsicmp(m.c_str(), L"on") == 0 ? 1 : _wcsicmp(m.c_str(), L"off") == 0 ? 2 : 0;
        // [Sun] Date: a date of the player's choice (2019-03-16 or 3-16); empty = the scenario's, else today's
        const std::wstring date = iniSetting(L"Sun", L"Date", L"");
        int month = 0, day = 0;
        if (!parseMonthDay(date, &month, &day)) {
            month = day = 0;
            if (date.find_first_not_of(L" \t") != std::wstring::npos && (atStart || date != iniDateText_))
                log("sun by time of day: [Sun] Date = %s is not a date (2019-03-16 or 3-16) - the scenario's date is used", narrow(date).c_str());
        }
        iniDateText_ = date;
        iniMonth_ = month, iniDay_ = day;
        // [Sun] AskHeading=0: the heading window never asks; taken out while it waits, it waits no more
        const bool ask = askHeading_;
        askHeading_ = iniInt(L"Sun", L"AskHeading", 1) != 0;
        if (!atStart && ask != askHeading_) {
            log("sun by time of day: settings now AskHeading=%d", askHeading_ ? 1 : 0);
            if (!askHeading_) withdrawHeadingAsk();
        }
        if (!atStart && (ts != iniTimeScale_ || off != iniOffsetMin_ || mode != sunMode_ || mo != iniMonth_ || dy != iniDay_))
            log("sun by time of day: settings now ByTime=%s TimeScale=%.2f TimeOffsetMin=%.1f Date=%s", sunMode_ == 1 ? "on" : sunMode_ == 2 ? "off" : "auto",
                iniTimeScale_, iniOffsetMin_, iniMonth_ ? (std::to_string(iniMonth_) + "/" + std::to_string(iniDay_)).c_str() : "(the scenario's)");
    }
    // the lamps: AutoLamps off leaves out the lamps found by their looks at once (emitLight); on looks
    // at whatever is drawn from then on (lightsFor: the remembered draws are worked out again)
    if (autoLamps_ != cfg.ueAutoLamps) ++resolveEpoch_;
    autoLamps_ = cfg.ueAutoLamps;
    maxLights_ = (uint32_t)std::clamp(cfg.ueMaxLights, 16, (int)blf::kMaxLights);
    lightRange_ = (float)std::clamp(cfg.ueLightRange, 30.0, 2000.0);
    // giving back what has not been drawn for a while (releaseUnused)
    {
        const int mode = iniInt(L"UE", L"Release", 1) != 0 ? 1 : 0;
        const double after = std::max(_wtof(iniSetting(L"UE", L"ReleaseAfterSec", L"90").c_str()), 5.0);
        const double forgetAfter = std::max(_wtof(iniSetting(L"UE", L"ForgetAfterSec", L"600").c_str()), 0.0);
        const uint64_t forgetKeep = (uint64_t)(std::max(_wtof(iniSetting(L"UE", L"ForgetKeepMB", L"128").c_str()), 0.0) * 1048576.0);
        double farM = std::max(_wtof(iniSetting(L"UE", L"ReleaseFarM", L"500").c_str()), 0.0);
        const uint64_t keep = (uint64_t)(std::max(_wtof(iniSetting(L"UE", L"ReleaseKeepMB", L"256").c_str()), 0.0) * 1048576.0);
        const double ms = std::clamp(_wtof(iniSetting(L"UE", L"ReleaseMs", L"1").c_str()), 0.1, 50.0);
        // The application keeps what went out of sight behind the camera up to its KeepBehind (250 m,
        // -BlKeepBehind=): nothing it may still show is given back. [UE] Args may change while BVE
        // runs, so this is worked out again with every change (review 2026-12-04, uelink B5).
        const size_t kb = cfg.ueArgs.find(L"-BlKeepBehind=");
        const double keepBehind = kb == std::wstring::npos ? 250.0 : _wtof(cfg.ueArgs.c_str() + kb + 14);
        if (farM < keepBehind + 100.0) farM = keepBehind + 100.0;
        const bool changed = atStart || mode != releaseMode_ || after != releaseAfter_ || forgetAfter != forgetAfter_ || forgetKeep != forgetKeep_ ||
                             farM != releaseFar_ || keep != releaseKeep_ || ms != releaseMs_;
        releaseMode_ = mode;
        releaseAfter_ = after;
        forgetAfter_ = forgetAfter;
        forgetKeep_ = forgetKeep;
        releaseFar_ = farM;
        releaseKeep_ = keep;
        releaseMs_ = ms;
        if (changed)
            log("ue: giving back unused meshes and textures %s (after %.0f s unused, %.0f m away, while more than %.0f MB is held, %.1f ms a pass; models forgotten here above %.0f MB, materials after %.0f s)",
                releaseMode_ ? "on" : "off ([UE] Release=0)", releaseAfter_, releaseFar_, releaseKeep_ / 1048576.0, releaseMs_, forgetKeep_ / 1048576.0, forgetAfter_);
    }
}

// The application's settings (config().ueArgs) as they are now go to it while it runs; its answer
// says whether it applied them or needs a new start (blformat.h, "Settings while BVE runs").
void UeLink::syncSettings() {
    const Config& cfg = config();
    if (cfg.ueArgs != sentArgs_) {
        const std::string u8 = narrow(cfg.ueArgs);
        sentArgs_ = cfg.ueArgs;
        if (u8.size() >= blf::kArgsBytes) {
            stopApp("its arguments are too long to hand over while it runs", true);
            return;
        }
        writeArgs(u8, false);
        log("ue: settings handed to the application (%u): %s", ctrl_->settingsSeq, u8.c_str());
        logFlush();
    }
    const uint32_t seq = ctrl_->settingsSeq;
    if (ctrl_->settingsDone == seq && answeredSeq_ != seq) {
        answeredSeq_ = seq;
        if (ctrl_->settingsResult == blf::SETTINGS_RESTART) {
            stopApp("it cannot change all of the new settings while it runs", true);
        } else {
            log("ue: the application applied the new settings while it runs (%u)", seq);
            logFlush();
        }
    }
}

// Called every frame that draws the scene (the renderer draws it itself while this is false). Also where the
// application's life is looked after (lookAfterApp, see App), and where the scenario is followed while the
// scene does not go to the application.
bool UeLink::running() {
    if (!started_ || !ctrl_) return false;
    const bool live = lookAfterApp();
    if (!live) followScenario();
    return live;
}

// The scenario is followed also while the scene does not go to the application (submit is not called: not
// linked yet, being started again, given up, switched off). BveLightUE's own picture takes the glass's panel
// and wiper from it (device.cpp: scenarioSerial, scenario), and a scenario loaded meanwhile would otherwise
// be seen only once the application is back.
void UeLink::followScenario() {
    waitFinish();  // (the second half of the last frame sent works on what ensureScenario changes)
    ensureScenario();
}

bool UeLink::lookAfterApp() {
    const Config& cfg = config();
    const double now = nowSec();
    if (cfg.settingsVersion != settingsVersion_) {
        settingsVersion_ = cfg.settingsVersion;
        waitFinish();  // (the second half of the last frame reads these)
        readSettings(false);
    }
    switch (app_) {
    case App::Live:
        if (!process_ || WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
            // The staged .exe is a launcher that starts the real process and waits for it, so this
            // means the application itself has ended. (What it may have left - a crash reporter - is
            // ended before a new start: Waiting.)
            DWORD exitCode = 0;
            if (process_) GetExitCodeProcess(process_, &exitCode);
            closeProcess();
            // The application refused this d3d9.dll (version mismatch): it said so in the shared block
            // (appResult) and by its exit code. Nothing to retry: another start would end the same way.
            if (ctrl_->appResult == blf::APP_REFUSED || exitCode == (DWORD)blf::kExitLinkVersion) {
                refuseVersion(ctrl_->appLinkVersion, false);
                enterGone();
                logFlush();
                return false;
            }
            // Its device is on another adapter than the shared objects (blformat.h, "The graphics adapter"): it
            // could open none of them. Its own number for the right adapter is tried once (Windows' graphics
            // settings for that program can give it another order than this process); otherwise another start
            // would end the same way, and no setting changed while BVE runs moves the shared objects to another
            // adapter: given up until BVE is started again (wrongAdapter_).
            if (ctrl_->appResult == blf::APP_WRONG_ADAPTER || exitCode == (DWORD)blf::kExitWrongAdapter) {
                const bool answered = ctrl_->appResult == blf::APP_WRONG_ADAPTER;
                const uint64_t want = ctrl_->adapterLuid, got = ctrl_->appAdapterLuid;
                const int answer = answered ? ctrl_->appAdapterIndex : -1;
                char passed[40] = "without -graphicsadapter";
                if (adapterIndex_ >= 0) snprintf(passed, sizeof passed, "with -graphicsadapter=%d", adapterIndex_);
                if (answered)
                    log("ue: the Unreal application ran on another graphics adapter (LUID %08lX:%08lX) than BveLightUE's shared pictures "
                        "(LUID %08lX:%08lX; started %s) - it cannot open them",
                        (unsigned long)(got >> 32), (unsigned long)(got & 0xFFFFFFFFu), (unsigned long)(want >> 32), (unsigned long)(want & 0xFFFFFFFFu), passed);
                else
                    log("ue: the Unreal application ended with exit code %d (its device on another graphics adapter than BveLightUE's shared pictures, "
                        "LUID %08lX:%08lX; started %s) but wrote nothing about it into the shared block - which adapter it was on is not known",
                        blf::kExitWrongAdapter, (unsigned long)(want >> 32), (unsigned long)(want & 0xFFFFFFFFu), passed);
                if (answer >= 0 && answer != adapterIndex_ && !adapterAnswerTried_) {
                    adapterAnswerTried_ = true;
                    adapterIndex_ = answer;
                    log("ue: it sees that adapter as number %d - started again with -gpupreference=2 -graphicsadapter=%d", answer, answer);
                    app_ = App::Waiting;
                    relaunchAt_ = now;
                } else {
                    const char* why = !answered     ? "It gave no number for the right adapter."
                                      : answer < 0 ? "The application does not see that adapter at all."
                                      : answer == adapterIndex_ ? "It was started with that adapter's number and still came up on another one (the engine takes another adapter when it cannot make a Direct3D 12 device on the one asked for)."
                                                                : "Its own number for that adapter was tried already.";
                    log("ue: not started again until BVE is started again - BveLightUE draws the scene itself. %s "
                        "Choose the graphics card in the settings window ([Render] Adapter, the advanced tab), or give BveTs.exe and BveLightUE.exe the same card in Windows' graphics settings, and start BVE again.",
                        why);
                    enterGone();
                    wrongAdapter_ = true;
                    g_wrongAdapterLuid.store(want);  // (for a new UeLink of this process: start)
                }
                logFlush();
                return false;
            }
            // never linked and gone at once: an application of an older release says nothing about its version
            const bool neverLinked = ctrl_->ueState == 0 && ctrl_->appResult != blf::APP_LINKED;
            ++crashes_;
            if (crashes_ <= 3) {
                log("ue: the application has exited - BveLightUE draws the scene itself again; it is started again in 3 s (%d of 3)", crashes_);
                app_ = App::Waiting;
                relaunchAt_ = now + 3.0;
            } else {
                log("ue: the application has exited - BveLightUE draws the scene itself again (it ended by itself %d times in a row: not started again until a setting changes)%s", crashes_,
                    neverLinked ? "; it never linked to BVE - a likely cause is an application of another release (link version) than this d3d9.dll" : "");
                enterGone();
            }
            logFlush();
            return false;
        }
        if (hung_) {
            // Its process lives but it makes no pictures (latestImage, watchHang): ended and started again
            // as after a crash, with the same limit of three in a row. One line says why.
            hung_ = false;
            ++crashes_;
            const bool again = crashes_ <= 3;
            char why[320];
            const int n = snprintf(why, sizeof why, "it is hung: no new picture for %.0f s while BVE drew %u frames, its own frame counter %s; BveLightUE draws the scene itself",
                                   stallSec_, stallFrames_, ctrl_->ueFrames != stallUeFrames_ ? "went on" : "stood still");
            if (!again && n > 0 && n < (int)sizeof why)
                snprintf(why + n, sizeof why - n, " - hung or ended by itself %d times in a row: not started again until a setting changes", crashes_);
            stopApp(why, again);
            if (!again) giveUpAfterStop_ = true;
            return false;
        }
        // a minute of running linked clears the count; running unlinked does not (one that ends again and again
        // from a dialog - its launcher's prompt answered with "no" - would otherwise be started for ever)
        if (crashes_ && linkedAt_ > 0 && now - linkedAt_ > 60.0) crashes_ = 0;
        if (!cfg.ueEnabled) {
            stopApp("[UE] Enabled = 0", false);
            return false;
        }
        if (cfg.uePath != launchPath_) {
            stopApp("[UE] Path changed", true);
            return false;
        }
        syncSettings();
        return app_ == App::Live && watchLink(now);
    case App::Stopping:
        if (!appGone()) {
            if (now - stopAt_ > 3.0 && !terminated_) {
                // the job ends everything it started; the process itself as well, in case it is not in the job
                const bool jobOk = job_ && TerminateJobObject(job_, 1);
                const DWORD jobErr = jobOk ? 0 : GetLastError();
                const bool procOk = process_ && TerminateProcess(process_, 1);
                const DWORD procErr = procOk ? 0 : GetLastError();
                if (jobOk || procOk) log("ue: the application did not end within 3 s - ended");
                else log("ue: the application did not end within 3 s and could not be ended (job: error %lu, process: error %lu)", jobErr, procErr);
                terminated_ = true;
            }
            if (now - stopAt_ > 15.0) {
                JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai{};
                const bool known = job_ && QueryInformationJobObject(job_, JobObjectBasicAccountingInformation, &ai, sizeof ai, nullptr);
                const bool own = process_ && WaitForSingleObject(process_, 0) != WAIT_OBJECT_0;
                log("ue: the application does not end - it is not started again (its process %s; processes left in the job: %s)", own ? "still runs" : "has ended",
                    known ? std::to_string(ai.ActiveProcesses).c_str() : "not known");
                closeProcess();
                enterGone();
                giveUpAfterStop_ = false;
            }
            return false;
        }
        closeProcess();
        log("ue: the application has ended (%.1f s)", now - stopAt_);
        if (giveUpAfterStop_) {
            // hung too often in a row, or never linked (Live): given up until the user changes a setting, as
            // after crashes
            giveUpAfterStop_ = false;
            enterGone();
        } else if (restartWanted_ && cfg.ueEnabled) {
            app_ = App::Waiting;
            relaunchAt_ = now;
        } else {
            enterOff();
        }
        return false;
    case App::Waiting:
        if (!cfg.ueEnabled) {
            enterOff();
        } else if (now >= relaunchAt_) {
            if (!appGone()) {  // something of the last one is left (a crash reporter): it goes first
                stopApp("something of the last one is still running", true);
                return false;
            }
            relaunch();
        }
        return false;
    case App::Off:
        // [UE] Enabled = 0 (on again: started). A failed start is App::Gone.
        if (cfg.ueEnabled) {
            app_ = App::Waiting;
            relaunchAt_ = now;
        }
        return false;
    case App::Gone:
        // given up: the user changing a setting is the one reason to try once more - except after the wrong adapter,
        // which no setting changed while BVE runs can mend
        if (wrongAdapter_ && cfg.settingsVersion != gaveUpAt_) {
            gaveUpAt_ = cfg.settingsVersion;
            log("ue: the settings changed - the application is not started again: it could not run on the graphics adapter of BveLightUE's shared pictures, which is chosen anew only when BVE starts");
        } else if (cfg.settingsVersion != gaveUpAt_ && cfg.ueEnabled) {
            log("ue: the settings changed - the application is tried again");
            crashes_ = 0;
            app_ = App::Waiting;
            relaunchAt_ = now;
        }
        return false;
    }
    return false;
}

// ---------------------------------------------------------------- resource stream

void UeLink::queueRecord(uint32_t type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> r;
    r.reserve(payload.size() + 16);
    blf::RecordHeader h{type, (uint32_t)((payload.size() + 7) & ~size_t(7))};  // records take whole 8-byte steps in the ring
    put(r, &h);
    r.insert(r.end(), payload.begin(), payload.end());
    r.resize(sizeof h + h.bytes, 0);
    pendingBytes_ += r.size();
    pending_.push_back(std::move(r));
    noteBacklog();
}

// Above the high mark: held back (overBudget) until below the low mark. Called after every change of the
// queue (queueRecord, flushPending, forgetSent) and of the textures being prepared (texture, drainTextures).
void UeLink::noteBacklog() {
    const uint64_t queued = pendingBytes_ + texPreparing_;
    if (!backlogged_ && queued > backlogHigh_) {
        backlogged_ = true;
        backlogSince_ = nowSec();
        asSentDraws_ = 0;
        if (backlogLogLeft_ > 0) {
            --backlogLogLeft_;
            log("ue: %.0f MB wait for the application (%.0f MB queued, %.0f MB of textures being prepared; the ring holds %.0f MB it has not read) - new meshes, textures and materials wait until it is down to %.0f MB%s",
                queued / 1048576.0, pendingBytes_ / 1048576.0, texPreparing_ / 1048576.0, ringBytes() / 1048576.0, backlogLow_ / 1048576.0,
                backlogLogLeft_ == 0 ? " (the last such line)" : "");
        }
    } else if (backlogged_ && queued < backlogLow_) {
        backlogged_ = false;
        if (backlogLogLeft_ > 0) {
            --backlogLogLeft_;
            log("ue: the application has read enough (%.0f MB wait) - new things are made again after %.1f s; meanwhile %u draws (counted in every frame) went on with an older "
                "content of their texture (sentTexture: they are resolved again and get the new one now)%s",
                queued / 1048576.0, nowSec() - backlogSince_, asSentDraws_, backlogLogLeft_ == 0 ? " (the last such line)" : "");
        }
    }
}

void UeLink::flushPending() {
    while (!pending_.empty()) {
        const std::vector<uint8_t>& r = pending_.front();
        uint64_t write = ctrl_->resWrite;
        const uint64_t used = write - ctrl_->resRead;
        uint64_t off = write % resCapacity_;
        uint64_t toEnd = resCapacity_ - off;
        uint64_t need = r.size() + (r.size() > toEnd ? toEnd : 0);
        if (r.size() > resCapacity_ / 2) {  // can never be sent
            static bool told = false;
            if (!told) {
                told = true;
                const blf::RecordHeader* h = (const blf::RecordHeader*)r.data();
                log("ue: a record of %.1f MB (type %u) is larger than half the ring (%.1f MB) and is not sent"
                    " - the object it describes is missing in the Unreal picture",
                    r.size() / 1048576.0, h->type, resCapacity_ / 1048576.0);
            }
            pendingBytes_ -= r.size();
            pending_.pop_front();
            continue;
        }
        if (used + need > resCapacity_) break;  // the application has not caught up yet
        if (r.size() > toEnd) {
            blf::RecordHeader padRec{blf::REC_PAD, (uint32_t)(toEnd - sizeof(blf::RecordHeader))};
            memcpy(res_ + off, &padRec, sizeof padRec);
            write += toEnd;
            off = 0;
        }
        memcpy(res_ + off, r.data(), r.size());
        ctrl_->resWrite = write + r.size();  // published last: the reader never sees a partial record
        sentBytes += r.size();
        pendingBytes_ -= r.size();
        pending_.pop_front();
    }
    noteBacklog();
}

// ---- textures: read on BVE's thread, everything else on worker threads
//
// A texture is sent (all mip levels as BGRA8) the first time it is used and whenever it has changed.
// Reading the top level is a copy. Decoding block-compressed textures, telling cut-outs from
// translucent surfaces and building the mip chain took up to 15 ms for one large texture, in the
// middle of BVE's frame; that now happens on worker threads. Draws that use a texture which is
// still being prepared wait (submit), so nothing shows up untextured.

namespace {

// DXT1 / DXT3 / DXT5 to 0xAARRGGBB
void decodeBc(const uint8_t* src, int pitch, uint32_t w, uint32_t h, int kind, std::vector<uint32_t>& out) {
    out.assign((size_t)w * h, 0);
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    const int bs = kind == 1 ? 8 : 16;
    for (uint32_t by = 0; by < bh; ++by) {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = src + (size_t)by * pitch + (size_t)bx * bs;
            uint8_t alpha[16];
            const uint8_t* cb = blk;
            if (kind == 3) {
                for (int i = 0; i < 16; ++i) alpha[i] = (uint8_t)(((blk[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                cb = blk + 8;
            } else if (kind == 5) {
                uint32_t t[8];
                t[0] = blk[0], t[1] = blk[1];
                if (t[0] > t[1]) {
                    for (uint32_t i = 2; i < 8; ++i) t[i] = ((8 - i) * t[0] + (i - 1) * t[1]) / 7;
                } else {
                    for (uint32_t i = 2; i < 6; ++i) t[i] = ((6 - i) * t[0] + (i - 1) * t[1]) / 5;
                    t[6] = 0, t[7] = 255;
                }
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i) bits |= (uint64_t)blk[2 + i] << (8 * i);
                for (int i = 0; i < 16; ++i) alpha[i] = (uint8_t)t[(bits >> (3 * i)) & 7];
                cb = blk + 8;
            }
            const uint32_t c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8);
            const uint32_t sel = cb[4] | (cb[5] << 8) | (cb[6] << 16) | ((uint32_t)cb[7] << 24);
            uint32_t col[4][3];
            auto expand = [](uint32_t c, uint32_t* o) {
                const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, bl = c & 31;
                o[0] = (r << 3) | (r >> 2), o[1] = (g << 2) | (g >> 4), o[2] = (bl << 3) | (bl >> 2);
            };
            expand(c0, col[0]);
            expand(c1, col[1]);
            const bool four = kind != 1 || c0 > c1;
            for (int k = 0; k < 3; ++k) {
                col[2][k] = four ? (2 * col[0][k] + col[1][k] + 1) / 3 : (col[0][k] + col[1][k]) / 2;
                col[3][k] = four ? (col[0][k] + 2 * col[1][k] + 1) / 3 : 0;
            }
            for (int i = 0; i < 16; ++i) {
                const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                const uint32_t q = (sel >> (2 * i)) & 3;
                const uint32_t al = kind == 1 ? ((!four && q == 3) ? 0u : 255u) : alpha[i];
                out[(size_t)y * w + x] = (al << 24) | (col[q][0] << 16) | (col[q][1] << 8) | col[q][2];
            }
        }
    }
}

}  // namespace

// Worker thread: the pixels of the top level to a texture record (alpha class, mip chain).
void UeLink::prepareTexture(TexJob& job, TexDone& done) {
    done.id = job.id;
    done.version = job.version;
    done.ok = false;
    std::vector<uint32_t> top;
    if (job.kind == 0) {
        top = std::move(job.top);
    } else if (job.kind == 21 || job.kind == 22) {
        top.resize((size_t)job.w * job.h);
        for (uint32_t y = 0; y < job.h; ++y) memcpy(&top[(size_t)y * job.w], job.raw.data() + (size_t)y * job.pitch, (size_t)job.w * 4);
        if (job.kind == 22) for (uint32_t& px : top) px |= 0xFF000000u;
    } else {
        decodeBc(job.raw.data(), job.pitch, job.w, job.h, job.kind, top);
    }
    if (top.empty()) return;
    blf::Texture h{(uint32_t)job.id, job.w, job.h, 0, blf::ALPHA_OPAQUE, 0};
    std::vector<uint8_t>& rec = done.rec;
    rec.reserve(sizeof h + top.size() * 4 * 4 / 3 + 64);
    put(rec, &h);
    // Cut-out (drawn solid with holes) or really translucent? Anti-aliased edges of thin things
    // (truss members, wires, fences) have many half-transparent texels but are cut-outs: drawn as
    // translucent surfaces they come out pale and without shadows. Translucent is kept for textures
    // without holes (glass) and for textures that are mostly soft (glows, smoke).
    uint64_t zero = 0, soft = 0, solid = 0;
    for (uint32_t px : top) {
        const uint32_t al = px >> 24;
        if (al < 16) ++zero;
        else if (al >= 240) ++solid;
        else ++soft;
    }
    // An anti-aliased edge is a seam: one or two half-transparent texels between the hole and the solid part.
    // A fade is a ramp: the alpha passes through several steps in a row (the shadow a car lays on the ground
    // beneath it: solid black in the middle, fading out over a quarter of its width). Holes and a solid middle
    // made such a fade look like a cut-out, and it was drawn as a board with a hard edge where the game shows
    // a soft shadow. A soft texel is "deep" when, across the edge (along the axis where the alpha changes
    // more), both its neighbours are soft too: part of a ramp at least three texels wide. Along the edge
    // a seam is soft for its whole length, so that axis says nothing. When 40 % or more of the soft texels
    // are deep, it is a fade (a seam of three texels - an anti-aliased edge scaled up - comes to a third).
    uint64_t deep = 0;
    if (soft > 0 && job.w >= 3 && job.h >= 3) {
        auto alphaAt = [&](uint32_t x, uint32_t y) { return (int)(top[(size_t)y * job.w + x] >> 24); };
        auto isSoft = [](int al) { return al >= 16 && al < 240; };
        for (uint32_t y = 1; y + 1 < job.h; ++y)
            for (uint32_t x = 1; x + 1 < job.w; ++x) {
                if (!isSoft(alphaAt(x, y))) continue;
                const int l = alphaAt(x - 1, y), r = alphaAt(x + 1, y), u = alphaAt(x, y - 1), d = alphaAt(x, y + 1);
                const bool acrossX = std::abs(r - l) >= std::abs(d - u);
                if (acrossX ? (isSoft(l) && isSoft(r)) : (isSoft(u) && isSoft(d))) ++deep;
            }
    }
    const bool fade = deep * 5 >= soft * 2;
    if (zero == 0 && soft == 0) h.alphaClass = blf::ALPHA_OPAQUE;
    else if (soft * 100 < top.size() * 3) h.alphaClass = blf::ALPHA_MASK;
    else if (zero * 20 >= top.size() && solid * 2 >= soft && !fade) h.alphaClass = blf::ALPHA_MASK;
    else h.alphaClass = blf::ALPHA_BLEND;
    // what it looks like, cell by cell (lamps are told by their looks, lampTexture), and the lamps painted
    // into it (paintedLamps): lamps.cpp
    lamps::textureLooks(top, job.w, job.h, done);
    if (lampDumpOn_) {
        // [Test] LampDump: the reduced picture for the corpus, here, where the texels are
        done.pic.file = std::move(job.file);
        done.pic.w = job.w, done.pic.h = job.h;
        lamps::reducePicture(top, job.w, job.h, lamps::kPictureMost, done.pic.rw, done.pic.rh, done.pic.rgba);
        done.pic.fullGw = done.gw, done.pic.fullGh = done.gh;
        done.pic.gridFull = done.grid;  // (kept only if dropLooks drops them, below)
    }
    // the mip chain (downsample): the levels of forEachMip ([Test] UeMaxMips: maxMips_, readSettings), as
    // textureRecordBytes counts them
    UINT w = 0, hh = 0;  // the level in cur (0: the top one, not put yet)
    std::vector<uint32_t> cur = std::move(top), next;
    forEachMip(job.w, job.h, maxMips_, [&](UINT nw, UINT nh) {
        if (w) {
            downsample(cur, w, hh, next, nw, nh);
            cur.swap(next);
        }
        put(rec, cur.data(), cur.size());
        ++h.mips;
        w = nw, hh = nh;
    });
    // the header went into the record before the levels (put above): write it again now that its level count and
    // alpha class are known. The application drops a texture whose header says 0 levels (ABveSceneActor::AddTexture).
    memcpy(rec.data(), &h, sizeof h);
    done.alphaClass = h.alphaClass;
    // The looks are kept only where a lamp can be found with them (lamps::dropLooks).
    lamps::dropLooks(done);
    if (lampDumpOn_ && !done.looksDropped) std::vector<TexCell>().swap(done.pic.gridFull), done.pic.fullGw = done.pic.fullGh = 0;
    done.ok = true;
}

void UeLink::texWorker() {
    for (;;) {
        TexJob job;
        {
            std::unique_lock<std::mutex> lk(texMx_);
            texCv_.wait(lk, [&] { return texQuit_ || !texJobs_.empty(); });
            if (texQuit_) return;
            job = std::move(texJobs_.front());
            texJobs_.pop_front();
        }
        TexDone done;
        prepareTexture(job, done);
        done.bytes = std::move(job.bytes);  // (a move: the total is BVE's thread's, drainTextures takes the bytes out)
        std::lock_guard<std::mutex> lk(texMx_);
        texDone_.push_back(std::move(done));
    }
}

// BVE's thread, once a frame: textures the workers have finished go out.
void UeLink::drainTextures() {
    std::deque<TexDone> done;
    {
        std::lock_guard<std::mutex> lk(texMx_);
        done.swap(texDone_);
    }
    for (TexDone& d : done) {
        d.bytes.reset();  // no longer being prepared: queued below, or dropped
        auto it = textures_.find(d.id);
        if (it == textures_.end() || it->second.version != d.version) continue;  // changed again meanwhile (or given back)
        it->second.pending = false;
        it->second.ok = d.ok;
        it->second.alphaClass = d.alphaClass;
        it->second.grid = std::move(d.grid);
        it->second.looksDropped = d.looksDropped;
        it->second.spots = std::move(d.spots);
        it->second.gw = d.gw, it->second.gh = d.gh;
        it->second.pic = std::move(d.pic);
        if (d.ok) {
            queueRecord(blf::REC_TEXTURE, d.rec);
            ++sentTextures;
            heldTexBytes_ += d.rec.size();
            heldTexBytes_ -= it->second.bytes;
            it->second.bytes = (uint32_t)d.rec.size();
            if (!releasedTex_.empty() && releasedTex_.erase(d.id)) ++relTotal_.texturesAgain, ++relWindow_.texturesAgain;
        }
    }
    noteBacklog();
}

// The application has this texture as it was last sent, and this side has not started on its newer content: a
// TexState of an older content, not being prepared, whose record went out (bytes) - and was not given back since
// (releaseUnused and forgetSent erase the TexState of what they give back).
bool UeLink::sentTexture(const MirrorRes& m) const {
    const auto ti = textures_.find(m.id);
    return ti != textures_.end() && ti->second.version != m.content + 1 && !ti->second.pending && ti->second.bytes > 0;
}

// State of a texture on the other side; starts preparing it when it is new or has changed.
// sync: finish here (the sky must not be drawn without its texture even for a frame).
UeLink::TexState& UeLink::texture(IDirect3DBaseTexture9* bt, const MirrorRes& m, bool sync) {
    TexState& st = textures_[m.id];
    st.lastUse = std::max(st.lastUse, useFrame_);
    if (st.version == m.content + 1) {
        if (!(sync && st.pending)) return st;
        // the sky needs it now: wait for the worker that has it
        const double w0 = nowSec();
        struct Add { double& to; double w0; ~Add() { to += (nowSec() - w0) * 1000.0; } } add{skyWaitMs_, w0};
        for (int i = 0; i < 2000 && textures_[m.id].pending; ++i) {
            drainTextures();
            if (textures_[m.id].pending) Sleep(1);
        }
        return textures_[m.id];
    }
    st.version = m.content + 1;
    st.ok = false;
    st.pending = false;  // (a worker's result for the content before is dropped: drainTextures; its job stays counted until then)
    if (bt->GetType() != D3DRTYPE_TEXTURE) return st;
    auto* tex = static_cast<IDirect3DTexture9*>(bt);
    D3DSURFACE_DESC d0{};
    if (FAILED(tex->GetLevelDesc(0, &d0)) || d0.Width == 0 || d0.Height == 0) return st;

    // Only the top level is read. BVE draws without mip mapping, so the smaller levels of its
    // textures are not reliable (often never filled in); they are rebuilt instead.
    TexJob job;
    job.id = m.id;
    job.version = st.version;
    job.w = d0.Width;
    job.h = d0.Height;
    job.kind = -1;
    if (lampDumpOn_) {
        Tag tag;
        if (findTag(bt, &tag) && !tag.name.empty()) job.file = narrow(tag.name);
    }
    const int fmtKind = d0.Format == D3DFMT_A8R8G8B8 ? 21 : d0.Format == D3DFMT_X8R8G8B8 ? 22 : d0.Format == D3DFMT_DXT1 ? 1 :
                        d0.Format == D3DFMT_DXT3 ? 3 : d0.Format == D3DFMT_DXT5 ? 5 : -1;
    if (fmtKind >= 0 && d0.Pool != D3DPOOL_DEFAULT) {
        // straight from the texture's memory; converted on the worker
        mirror::InternalScope internal;
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
            const bool bc = fmtKind < 20;
            const size_t rowBytes = bc ? (size_t)((d0.Width + 3) / 4) * (fmtKind == 1 ? 8 : 16) : (size_t)d0.Width * 4;
            const UINT rows = bc ? (d0.Height + 3) / 4 : d0.Height;
            if (lr.Pitch >= (INT)rowBytes) {
                job.raw.resize(rowBytes * rows);
                for (UINT y = 0; y < rows; ++y) memcpy(job.raw.data() + (size_t)y * rowBytes, (const uint8_t*)lr.pBits + (size_t)y * lr.Pitch, rowBytes);
                job.pitch = (int)rowBytes;
                job.kind = fmtKind;
            }
            tex->UnlockRect(0);
        }
    }
    if (job.kind < 0) {
        // any other format: Direct3D converts it (slower, on this thread)
        static HMODULE d3dx = LoadLibraryW(L"d3dx9_43.dll");  // already loaded by SlimDX inside BVE
        static auto loadSurf = d3dx ? (PFN_LoadSurfaceFromSurface)GetProcAddress(d3dx, "D3DXLoadSurfaceFromSurface") : nullptr;
        if (!loadSurf) return st;
        mirror::InternalScope internal;
        IDirect3DSurface9* sl = nullptr;
        IDirect3DSurface9* tl = nullptr;
        if (SUCCEEDED(tex->GetSurfaceLevel(0, &sl)) && sl) {
            if (SUCCEEDED(d3d9_->CreateOffscreenPlainSurface(d0.Width, d0.Height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &tl, nullptr)) && tl) {
                D3DLOCKED_RECT lr{};
                if (SUCCEEDED(loadSurf(tl, nullptr, nullptr, sl, nullptr, nullptr, kD3DX_FILTER_NONE, 0)) &&
                    SUCCEEDED(tl->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                    job.top.resize((size_t)d0.Width * d0.Height);
                    for (UINT y = 0; y < d0.Height; ++y)
                        memcpy(&job.top[(size_t)y * d0.Width], (const uint8_t*)lr.pBits + (size_t)y * lr.Pitch, (size_t)d0.Width * 4);
                    tl->UnlockRect();
                    job.kind = 0;
                }
                tl->Release();
            }
            sl->Release();
        }
        if (job.kind < 0) return st;
    }
    const bool async = textureThreads_;  // [UE] TextureThreads (readSettings)
    if (sync || !async) {
        TexDone done;
        prepareTexture(job, done);
        st.ok = done.ok;
        st.alphaClass = done.alphaClass;
        st.grid = std::move(done.grid);
        st.looksDropped = done.looksDropped;
        st.spots = std::move(done.spots);
        st.gw = done.gw, st.gh = done.gh;
        st.pic = std::move(done.pic);
        if (done.ok) {
            queueRecord(blf::REC_TEXTURE, done.rec);
            ++sentTextures;
            heldTexBytes_ += done.rec.size();
            heldTexBytes_ -= st.bytes;
            st.bytes = (uint32_t)done.rec.size();
            if (!releasedTex_.empty() && releasedTex_.erase(m.id)) ++relTotal_.texturesAgain, ++relWindow_.texturesAgain;
        }
        return st;
    }
    st.pending = true;
    job.bytes.set(texPreparing_, textureRecordBytes(job.w, job.h, maxMips_));  // held under the high mark with the queue (noteBacklog)
    noteBacklog();
    {
        std::lock_guard<std::mutex> lk(texMx_);
        if (texWorkers_.empty()) {
            const unsigned n = std::min(4u, std::max(2u, std::thread::hardware_concurrency() / 4));
            for (unsigned i = 0; i < n; ++i) texWorkers_.emplace_back([this] { texWorker(); });
        }
        texJobs_.push_back(std::move(job));
    }
    texCv_.notify_one();
    return st;
}

uint32_t UeLink::materialId(const Cmd& c, const PipeKey& pk, const PassConstants& pc, const DrawConstants& dc, const SamplerKey* sk) {
    MirrorRes* texM = c.tex ? mirror::find(c.tex) : nullptr;
    uint32_t alpha = blf::ALPHA_OPAQUE;
    bool hasTex = false;
    if (texM && texM->kind == ResKind::Tex) {
        // While the application is behind with reading, nothing new is sent (noteBacklog): a texture that changed
        // (the sky's is read here, the others are ready already) is taken as the application has it (sentTexture),
        // and without that the draw waits (kNone, submit) - as it does for a material not on the other side.
        const auto ti = textures_.find(texM->id);
        const bool current = ti != textures_.end() && ti->second.version == texM->content + 1;
        if (backlogged_ && !current) {
            if (!sentTexture(*texM)) return blf::kNone;
            ++asSentDraws_;
            ti->second.lastUse = std::max(ti->second.lastUse, useFrame_);
            hasTex = ti->second.ok;
            alpha = ti->second.alphaClass;
        } else {
            const TexState& ts = texture(c.tex, *texM, true);  // (ready already, except the sky's: see submit)
            hasTex = ts.ok;
            alpha = ts.alphaClass;
        }
    }
    MatKey k;
    memset(&k, 0, sizeof k);
    k.texId = hasTex ? texM->id : 0;
    memcpy(k.diffuse, dc.matDiffuse, sizeof k.diffuse);
    memcpy(k.emissive, dc.matEmissive, sizeof k.emissive);
    k.lighting = (pc.flags & PF_LIGHTING) ? 1 : 0;
    k.blend = pk.blendEnable;
    k.zwrite = pk.zWrite;
    k.cull = pk.cull;
    k.dstBlend = pk.dstBlend;
    k.alphaTest = (pc.flags & PF_ALPHATEST) ? 1 : 0;
    if (sk) {
        k.addrU = sk->addrU;
        k.addrV = sk->addrV;
    }
    if (!k.lighting) {  // unlit: the material colours play no part
        for (float& v : k.diffuse) v = 1.0f;
        memset(k.emissive, 0, sizeof k.emissive);
    }
    // Whether the texture glows is part of the key: a texture found to be a lamp after its first
    // material was made got a new, glowing one instead of keeping the dark one (review 2026-11-30).
    if (hasTex) k.glow = (uint8_t)((lampTextures_.count(texM->id) ? 1 : 0) | (paintedTextures_.count(texM->id) ? 2 : 0));
    // The scenario's rule for the texture's file, by the same token: the rules change with the scenario, the
    // texture may stay (2026-12-05; until then the rule was looked up only when the material was made, so a
    // material made under the last scenario's rules would have been used on).
    const MaterialRule* rule = nullptr;
    if (hasTex && !scn_.rules.materials.empty()) {
        Tag tag;
        if (findTag(c.tex, &tag) && !tag.name.empty()) rule = scn_.rules.materialFor(tag.name);
    }
    if (rule) {
        k.ruled = 1;
        k.ruleShadow = (int8_t)rule->shadow;
        k.ruleBrightness = rule->brightness;
        k.ruleEmissive = rule->emissive;
    }
    auto it = matIds_.find(k);
    if (it != matIds_.end()) {
        if (!matOnSide(it->second)) {
            if (backlogged_) return blf::kNone;
            resendMaterial(it->second);  // given back on the other side: the same record again
        }
        return it->second;
    }
    if (backlogged_) return blf::kNone;
    const uint32_t id = nextMaterial_++;
    matIds_[k] = id;
    {
        // for giving it back later (releaseUnused): its texture stays on the other side while it is there
        MatInfo& mi = matInfo_[id];
        mi.key = k;
        mi.tex = hasTex ? texM->id : 0;
        if (hasTex) {
            const auto ti = textures_.find(texM->id);
            if (ti != textures_.end()) ++ti->second.refs;
        }
        if (matUse_.size() <= id) matUse_.resize((size_t)id + 1 + id / 4, 0), matSide_.resize(matUse_.size(), 0);
        matUse_[id] = std::max(useFrame_, 1u);
        matSide_[id] = 1;
    }

    if (k.diffuse[3] < 0.999f) alpha = blf::ALPHA_BLEND;
    if (!k.blend && alpha == blf::ALPHA_BLEND) alpha = blf::ALPHA_MASK;
    // Neither blended nor alpha-tested: the game draws every texel, whatever the alpha channel of
    // the texture holds (textures with a left-over alpha channel would come out with holes or
    // see-through).
    if (!k.blend && !k.alphaTest) alpha = blf::ALPHA_OPAQUE;
    blf::Material h{};
    h.id = id;
    h.texture = hasTex ? (uint32_t)texM->id : blf::kNone;
    h.blendClass = (k.blend && k.dstBlend == D3DBLEND_ONE) ? blf::BLEND_ADDITIVE
                   : alpha == blf::ALPHA_MASK              ? blf::BLEND_MASKED
                   : alpha == blf::ALPHA_BLEND             ? blf::BLEND_TRANSLUCENT
                                                           : blf::BLEND_OPAQUE;
    h.flags = (k.lighting ? blf::MAT_LIT : 0) | (k.cull == D3DCULL_NONE ? blf::MAT_TWO_SIDED : 0) | (k.zwrite ? blf::MAT_ZWRITE : 0);
    h.addrU = k.addrU;
    h.addrV = k.addrV;
    memcpy(h.diffuse, k.diffuse, sizeof h.diffuse);
    memcpy(h.emissive, k.emissive, sizeof h.emissive);
    if (rule) {
        for (int a = 0; a < 3; ++a) h.diffuse[a] *= rule->brightness;
        h.emissiveGain = rule->emissive;
        if (rule->shadow == 0) h.flags |= blf::MAT_NO_SHADOW;
    }
    // the face of a lamp found by its looks shines by itself
    if (k.glow & 1) h.emissiveGain = std::max(h.emissiveGain, 2.0f);
    if (k.glow & 2) h.flags |= blf::MAT_HOT_GLOW;
    matInfo_[id].rec = h;
    std::vector<uint8_t> rec;
    put(rec, &h);
    queueRecord(blf::REC_MATERIAL, rec);
    ++sentMaterials;
    return id;
}

// ---------------------------------------------------------------- frame

// ---- remembered resolutions of draws (submit)

uint64_t UeLink::drawKeyHash(const DrawKey& k) {
    static_assert(sizeof(DrawKey) == 104 && sizeof(DrawKey) % 8 == 0, "DrawKey: no padding the compare could trip over");
    // word by word (the byte-wise FNV of the mesh and material keys was a good part of what this saves)
    // (independent multiplies, one mix at the end)
    const uint64_t* w = reinterpret_cast<const uint64_t*>(&k);
    static constexpr uint64_t kMul[13] = {0x9E3779B97F4A7C15ull, 0xBF58476D1CE4E5B9ull, 0x94D049BB133111EBull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull,
                                          0xD6E8FEB86659FD93ull, 0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull,
                                          0x1D8E4E27C47D124Full, 0xFF51AFD7ED558CCDull, 0xC4CEB9FE1A85EC53ull};
    static_assert(sizeof(DrawKey) / 8 == 13, "one multiplier per word");
    uint64_t h = 0;
    for (size_t i = 0; i < 13; ++i) h += (w[i] ^ (w[i] >> 29)) * kMul[i];
    h ^= h >> 32;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
    return h;
}

uint32_t UeLink::findMemo(const DrawKey& k, uint64_t h) const {
    if (drawMemoIndex_.empty()) return 0;
    const size_t mask = drawMemoIndex_.size() - 1;
    for (size_t at = (size_t)h & mask;; at = (at + 1) & mask) {
        const uint32_t e = drawMemoIndex_[at];
        if (!e) return 0;
        if (memcmp(&drawMemo_[e - 1].key, &k, sizeof k) == 0) return e;
    }
}

void UeLink::addMemo(const DrawMemo& m, uint64_t h) {
    drawMemo_.push_back(m);
    // A key already there (an entry of an earlier epoch) is replaced: the newest answer is the one found.
    auto place = [this](uint32_t i, uint64_t hash) {
        const size_t mask = drawMemoIndex_.size() - 1;
        size_t at = (size_t)hash & mask;
        for (; drawMemoIndex_[at]; at = (at + 1) & mask)
            if (memcmp(&drawMemo_[drawMemoIndex_[at] - 1].key, &drawMemo_[i].key, sizeof(DrawKey)) == 0) break;
        drawMemoIndex_[at] = i + 1;
    };
    if (drawMemoIndex_.size() < drawMemo_.size() * 2) {
        // grow (at most half full) and put every entry in again, oldest first
        size_t n = 1024;
        while (n < drawMemo_.size() * 4) n *= 2;
        drawMemoIndex_.assign(n, 0);
        for (size_t i = 0; i < drawMemo_.size(); ++i) place((uint32_t)i, drawKeyHash(drawMemo_[i].key));
        return;
    }
    place((uint32_t)drawMemo_.size() - 1, h);
}

const UeLink::ResSlot& UeLink::findRes(void* p) {
    if (resCache_.empty()) resCache_.resize(4096);
    ResSlot& s = resCache_[(size_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 52)];
    if (s.stamp == resStamp_ && s.key == p) return s;
    const MirrorRes* m = p ? mirror::find(p) : nullptr;
    s.key = p;
    s.id = m ? m->id : 0;
    s.content = m ? m->content : 0;
    s.tex = m && m->kind == ResKind::Tex;
    s.stamp = resStamp_;
    return s;
}

void UeLink::submit(const FrameRecord& rec, const std::vector<VertexLayout>& layouts, size_t begin, size_t end) {
    if (!ctrl_) return;
    const double t0 = nowSec();
    const uint64_t k0 = __rdtsc();
    waitFinish();  // the second half of the last frame (finishFrame, on its own thread) works on the same lists
    const double tWait = nowSec();
    const size_t meshesBefore = meshIds_.size(), texturesBefore = textures_.size();
    skyWaitMs_ = 0;
    // (the settings used here - submit thread, profile, draw memo, lamps, giving back - are read by readSettings)
    const bool prof = profileDraws_ > 0;
    ++resStamp_;  // mirror lookups of the last submit are void
    // Keys of buffers rewritten every frame pile up: start over now and then (Seen::memo of the
    // last frame is not looked at any more).
    if (drawMemo_.size() > (1u << 17)) {
        drawMemo_.clear();
        drawMemoIndex_.clear();
    }
    uint64_t kA = 0, kB = 0;
    ++ctrl_->bveFrames;
    // the first frames of a scenario load everything at once (BVE's loading screen is still up)
    const double budgetMs = newPerFrameMs_;  // [UE] NewPerFrameMs (readSettings)
    if (!warm_) {
        // a new start of the application (relaunch), or one that linked late (watchLink): its picture is
        // used once it has taken in what was sent, nothing was put off in the last frame and it draws the
        // frames of now - 30 frames in a row - or 30 s after it linked whatever it has (latestImage)
        const bool caughtUp = ctrl_->ueState != 0 && pending_.empty() && ctrl_->resRead == ctrl_->resWrite && deferredThisFrame == 0 &&
                              (int32_t)(seq_ - ctrl_->ueFrameSeq) <= 3;
        warmFrames_ = caughtUp ? warmFrames_ + 1 : 0;
        if (warmFrames_ >= 30 || (linkedAt_ > 0 && t0 - linkedAt_ > kWarmSec)) {
            warm_ = true;
            log("ue: the new application has the scene - its picture is used (%.1f s after its start, %.1f s after it linked%s; sent so far %u meshes, %u textures, %u materials)",
                t0 - launchedAt_, linkedAt_ > 0 ? t0 - linkedAt_ : 0.0, warmFrames_ >= 30 ? "" : ", waited no longer", sentMeshes, sentTextures, sentMaterials);
            logFlush();
        }
    }
    budgetEnd_ = (seq_ < 20 || budgetMs <= 0) ? 0 : t0 + budgetMs / 1000.0;
    deferredThisFrame = 0;
    deferredVbs_.clear();
    drainTextures();
    // ---- giving back what has not been drawn for a while (releaseUnused): this frame's number, and
    // where the camera was (the last frame's place: this one's is found in finishFrame)
    if (lastSubmitAt_ > 0) drivenSec_ += std::min(t0 - lastSubmitAt_, 0.25);  // a pause or a loading screen does not age anything
    lastSubmitAt_ = t0;
    ++useFrame_;
    while (camMarks_.size() <= (useFrame_ >> 4))
        camMarks_.push_back({{(float)viewInv_[12], (float)viewInv_[13], (float)viewInv_[14]}, trackResets, drivenSec_});
    const double tDrain = nowSec();

    frameScratch_.clear();
    variantsThisFrame_ = 0;
    arenaMeshesThisFrame_ = 0;
    sheared = 0;
    blf::Frame fr{};
    frameScratch_.resize(sizeof fr);
    bool haveMain = false;
    for (size_t i = 0; i < end && i < rec.cmds.size(); ++i) {
        const Cmd& c = rec.cmds[i];
        if (c.type != CMD_DRAW || c.count == 0) continue;
        const PassConstants& pc = rec.passes[c.pass].cb;
        if (pc.proj[11] == 0.0f) continue;  // not a perspective draw
        const DrawConstants& dc = rec.draws[c.drawConst];
        if (dc.flags & DF_RHW) continue;
        if (c.topology != D3DPT_TRIANGLELIST && c.topology != D3DPT_TRIANGLESTRIP) continue;
        const PipeKey& pk = rec.pipes[c.pipe];
        const bool sky = i < begin;
        if (!sky && !haveMain) {
            // camera, sun and fog of the 3D scene stage
            haveMain = true;
            ensureScenario();  // before the first structure is looked at: its rules apply to them
            memcpy(fr.proj, pc.proj, sizeof fr.proj);
            memcpy(fr.view, pc.view, sizeof fr.view);
            for (uint32_t l = 0; l < pc.lightCount; ++l) {
                if (pc.lights[l].type != D3DLIGHT_DIRECTIONAL) continue;
                fr.hasSun = 1;
                memcpy(fr.sunDir, pc.lights[l].dir, sizeof fr.sunDir);
                memcpy(fr.sunDiffuse, pc.lights[l].diffuse, sizeof fr.sunDiffuse);
                for (int k = 0; k < 3; ++k) fr.ambient[k] = pc.lights[l].ambient[k];
                break;
            }
            for (int k = 0; k < 3; ++k) fr.ambient[k] += pc.globalAmbient[k];
            memcpy(fr.fogColor, pc.fogColor, sizeof fr.fogColor);
            fr.fogEnabled = (pc.flags & PF_FOG) ? 1 : 0;
            fr.fogStart = pc.fogStart;
            fr.fogEnd = pc.fogEnd;
            fr.fogMode = pc.fogMode;
            fr.fogDensity = pc.fogDensity;
            fr.width = rec.passes[c.pass].vp.Width;
            fr.height = rec.passes[c.pass].vp.Height;
        }
        // BVE hides objects (its own train seen from the cab, trains that are not there yet) by
        // moving them 10,000 km away. They are of no use here and would ruin the scene bounds.
        if (!sky && (std::fabs(dc.world[12]) > 1e5f || std::fabs(dc.world[13]) > 1e5f || std::fabs(dc.world[14]) > 1e5f)) continue;
        // Preparing a new shape or texture takes up to a few milliseconds each; a station coming
        // into view brought dozens in one frame and BVE stood still. Past the
        // frame's budget, new things wait for the next frame (the object shows up a few frames
        // late, far away). The sky always goes through.
        // Textures are prepared on worker threads: a draw whose texture is new (or has changed) starts
        // that and waits for it, here, in a later frame.
        if (prof) kA = __rdtsc(), ++times_.draws;
        // What the draw resolves to: remembered from an earlier frame when everything it depends on
        // is the same (DrawKey, drawMemo_), otherwise worked out (resolve) and remembered when final.
        const SamplerKey* sk = c.sampler < rec.samplers.size() ? &rec.samplers[c.sampler] : nullptr;
        auto resolve = [&](uint32_t& texId, uint32_t& mesh, uint32_t& material, bool& final) -> bool {
            texId = 0;
            mesh = material = blf::kNone;
            final = false;
            if (!sky && c.tex) {
                const MirrorRes* tm = mirror::find(c.tex);
                if (tm && tm->kind == ResKind::Tex) {
                    texId = (uint32_t)tm->id;
                    auto ti = textures_.find(tm->id);
                    const bool known = ti != textures_.end() && ti->second.version == tm->content + 1;
                    if (!known && !overBudget()) texture(c.tex, *tm, false);
                    ti = textures_.find(tm->id);
                    // A texture that changed is not read again while the application is behind with reading
                    // (noteBacklog): the draw goes on with what the application has of it (sentTexture), not final.
                    const bool asSent = !known && backlogged_ && sentTexture(*tm);
                    if (!asSent && (!known ? (ti == textures_.end() || ti->second.version != tm->content + 1 || ti->second.pending) : ti->second.pending)) {
                        ++deferredThisFrame;
                        if (const MirrorRes* vm = (c.geo & GF_VTX_ARENA) ? nullptr : mirror::find(c.vb)) deferredVbs_.insert(vm->id);
                        return false;
                    }
                }
            }
            bool meshFinal = false;
            mesh = meshId(rec, c, pk, layouts[pk.layout], &meshFinal);
            if (mesh == blf::kNone) {
                final = meshFinal;  // a shape that cannot be made stays so; one put off does not
                return false;
            }
            // Its lights, by the scenario's rules and by its looks with this texture - asked here and not
            // when the mesh is made: the mesh stays while the scenario and the texture change. Before the
            // material: the texture of a lamp glows. (The sky carries no lights.)
            if (dump_.out.on()) dump_.facts = lamps::DrawFacts{1, pk.blendEnable, pk.srcBlend, pk.dstBlend, (uint8_t)((pc.flags & PF_ALPHATEST) ? 1 : 0), pk.zWrite, pk.cull};
            const bool lightsDone = sky || lightsFor(mesh, c, texId);
            if (texId && !signalMeshes_.empty() && signalMeshes_.count(mesh)) signalLamp(mesh, texId);
            material = materialId(c, pk, pc, dc, sk);
            if (material == blf::kNone) {  // put off while the application is behind with reading (materialId)
                ++deferredThisFrame;
                return false;
            }
            final = meshFinal && lightsDone;
            // the material took the texture as it is now: final only once it is prepared (the sky's
            // texture is waited for, but not for ever). A draw that went on with an older content of its texture
            // under a backlog (sentTexture) has an older version here: never final, so it is resolved again in
            // every frame and starts on the new content as soon as the backlog is over (resolve, texture()).
            if (final && c.tex) {
                const MirrorRes* tm = mirror::find(c.tex);
                if (tm && tm->kind == ResKind::Tex) {
                    const auto ti = textures_.find(tm->id);
                    final = ti != textures_.end() && ti->second.version == tm->content + 1 && !ti->second.pending;
                }
            }
            return true;
        };
        // the key: everything resolve() reads (geometry from user memory has no identity: never remembered)
        DrawKey key;
        bool keyed = memoMode_ > 0 && !(c.geo & (GF_VTX_ARENA | GF_IDX_ARENA));
        if (keyed) {
            memset(&key, 0, sizeof key);
            const ResSlot& v = findRes(c.vb);
            if (v.id) key.vbId = v.id, key.vbContent = v.content;
            else keyed = false;
            if (c.geo & GF_IDX_MIRROR) {
                const ResSlot& x = findRes(c.ib);
                if (x.id) key.ibId = x.id, key.ibContent = x.content;
                else keyed = false;
            }
            if (c.tex) {
                key.texPtr = 1;
                const ResSlot& t = findRes(c.tex);
                if (t.tex) key.texId = t.id, key.texContent = t.content;
            }
            key.vbOffset = c.vbOffset, key.stride = c.stride, key.start = c.start, key.count = c.count, key.baseVertex = c.baseVertex;
            memcpy(key.diffuse, dc.matDiffuse, sizeof key.diffuse);
            memcpy(key.emissive, dc.matEmissive, sizeof key.emissive);
            key.layout = pk.layout;
            key.topology = c.topology, key.geo = c.geo, key.sky = sky ? 1 : 0;
            key.lighting = (pc.flags & PF_LIGHTING) ? 1 : 0, key.alphaTest = (pc.flags & PF_ALPHATEST) ? 1 : 0;
            key.blend = pk.blendEnable, key.zwrite = pk.zWrite, key.cull = pk.cull, key.dstBlend = pk.dstBlend;
            if (sk) key.sampler = 1, key.addrU = sk->addrU, key.addrV = sk->addrV;
        }
        const uint64_t keyHash = keyed ? drawKeyHash(key) : 0;
        uint32_t memoAt = keyed ? findMemo(key, keyHash) : 0;
        if (memoAt && drawMemo_[memoAt - 1].epoch != resolveEpoch_) memoAt = 0;
        if (memoAt) {
            // a mesh or material given back since (releaseUnused): sent again below (resolve)
            const DrawMemo& dm = drawMemo_[memoAt - 1];
            if ((dm.mesh != blf::kNone && !meshOnSide(dm.mesh)) || (dm.material != blf::kNone && !matOnSide(dm.material))) memoAt = 0;
        }
        if (prof) kB = __rdtsc(), times_.tex += kB - kA, kA = kB;
        uint32_t texId, mesh, material;
        if (memoAt) {
            ++memoHits_;
            const DrawMemo& dm = drawMemo_[memoAt - 1];
            texId = dm.tex, mesh = dm.mesh, material = dm.material;
            if (memoCheck_) {
                // the proof: work it out anew and compare (the result worked out is the one used)
                uint32_t t2, m2, a2;
                bool f2;
                const bool on = resolve(t2, m2, a2, f2);
                ++memoChecked_;
                if (t2 != texId || m2 != mesh || a2 != material || !f2 || on != (mesh != blf::kNone)) {
                    if (memoDiffs_++ < 30)
                        log("cachecheck: draw %zu differs - remembered tex %u mesh %u material %u, worked out tex %u mesh %u material %u (final %d, drawn %d)", i, texId, mesh,
                            material, t2, m2, a2, f2 ? 1 : 0, on ? 1 : 0);
                    memoAt = 0;
                }
                texId = t2, mesh = m2, material = a2;
                if (!on) continue;
            }
            if (mesh == blf::kNone) continue;
        } else {
            if (keyed) ++memoMisses_;
            bool final = false;
            const bool on = resolve(texId, mesh, material, final);
            if (keyed && final) {
                DrawMemo dm;
                dm.key = key;
                dm.epoch = resolveEpoch_;
                dm.tex = texId, dm.mesh = mesh, dm.material = material;
                addMemo(dm, keyHash);
                memoAt = (uint32_t)drawMemo_.size();
            }
            if (!on) continue;
        }
        if (prof) kB = __rdtsc(), times_.mesh += kB - kA, kA = kB;
        Seen sn;
        sn.tex = texId;
        sn.mesh = mesh;
        sn.material = material;
        sn.flags = sky ? blf::INST_SKY : 0;
        sn.memo = memoAt;
        memcpy(sn.w, dc.world, sizeof sn.w);
        if (!sky) {
            sn.mesh = shearVariant(mesh, sn.w);
            if (sn.mesh == blf::kNone) {  // its deformed copy waits until the application has read what is queued (shearVariant)
                ++deferredThisFrame;
                continue;
            }
            if (sn.mesh != mesh) ++sheared;
        }
        // used in this frame: not to be given back (releaseUnused). A deformed copy keeps the mesh it
        // was made from as well (it is made from that mesh's data).
        if (mesh < meshUse_.size() && meshUse_[mesh]) meshUse_[mesh] = useFrame_;
        if (sn.mesh != mesh && sn.mesh < meshUse_.size() && meshUse_[sn.mesh]) meshUse_[sn.mesh] = useFrame_;
        if (material < matUse_.size() && matUse_[material]) matUse_[material] = useFrame_;
        cur_.push_back(sn);
        if (prof) times_.shear += __rdtsc() - kA;
    }
    const double t1 = nowSec();
    deferredSum_ += deferredThisFrame;
    bufCache_.clear();
    // What is left needs neither BVE's Direct3D objects nor their mirror: only the list just made
    // (cur_) and what this class keeps. It runs on a thread of its own while BVE goes on with its
    // next frame (about half of submit's time at a large station). The frame's
    // number is taken here, on BVE's thread: latestImage(), which runs right after this, counts from it.
    fin_.fr = fr;
    fin_.haveMain = haveMain;
    fin_.seq = haveMain ? (++seq_ ? seq_ : ++seq_) : 0;  // 0 means "no frame"
    fin_.headlight = headlight;
    fin_.prof = prof;
    fin_.tBegin = rec.tBegin;
    times_.loop1 += (t1 - t0) * 1000.0;
    times_.total += (t1 - t0) * 1000.0;
    times_.ticks += __rdtsc() - k0;
    lastSubmitMs = (t1 - t0) * 1000.0;
    if (lastSubmitMs > 60.0 && seq_ > 20 && slowLogBudget_ > 0) {
        --slowLogBudget_;
        log("ue slow: submit %.0f ms = wait for the last frame %.0f + finished textures %.0f + draws %.0f (new meshes %zu, new textures %zu, sky waited %.0f ms, put off %u)",
            lastSubmitMs, (tWait - t0) * 1000.0, (tDrain - tWait) * 1000.0, (t1 - tDrain) * 1000.0, meshIds_.size() - meshesBefore,
            textures_.size() - texturesBefore, skyWaitMs_, deferredThisFrame);
    }
    if (finishMode_ > 0) {
        std::lock_guard<std::mutex> lk(finishMx_);
        if (!finishThread_.joinable()) finishThread_ = std::thread([this] { finishWorker(); });
        finishBusy_ = true;
        finishCv_.notify_all();
    } else {
        finishFrame();
    }
}

void UeLink::waitFinish() {
    if (!finishThread_.joinable()) return;
    std::unique_lock<std::mutex> lk(finishMx_);
    finishCv_.wait(lk, [&] { return !finishBusy_; });
}

void UeLink::finishWorker() {
    std::unique_lock<std::mutex> lk(finishMx_);
    for (;;) {
        finishCv_.wait(lk, [&] { return finishQuit_ || finishBusy_; });
        if (!finishBusy_) return;  // asked to end, nothing left to do
        lk.unlock();
        finishFrame();
        lk.lock();
        finishBusy_ = false;
        finishCv_.notify_all();
    }
}

// The second half of submit(): from the list of what BVE drew (cur_) to the frame the application
// reads. Touches nothing of BVE's (see submit); submit() of the next frame waits for it.
void UeLink::finishFrame() {
    const double t1 = nowSec();
    const uint64_t k0 = __rdtsc();
    blf::Frame& fr = fin_.fr;
    const bool haveMain = fin_.haveMain, prof = fin_.prof;
    uint64_t kA = 0;
    uint32_t count = 0;

    // ---- camera: turn "everything moves past a fixed camera" into "a camera moves through a fixed world"
    // (uetrack.cpp, docs/TRACKING_REDESIGN.md: the camera of the frame from the map, then every draw's object)
    uint32_t placed = 0;  // objects placed in the world (not the sky)
    // The tracker's time is when BVE began the frame, not when the frame reaches this point: BVE moves what it
    // moves by the time between the starts of its frames (in whole milliseconds), and where a moving object is
    // looked for in the next frame is its speed times that time. Measured 2026-12-09 (a ride, 600 frames, the
    // camera's step of a frame divided by the frame's time, against its 11 neighbours): by this clock the two
    // agree to 2.5 % in the middle, 13 % at the 99th of a hundred; by the clock here, after submit's own work,
    // 5.6 % and 30 % - a third of a step wrong, which for a train passing at 45 frames a second is 30 cm, more
    // than lies between two parts of a kind.
    const double tTrack = fin_.tBegin;
    trackFrame(cur_, tTrack);
    const double t2 = nowSec();
    if (prof) kA = __rdtsc();
    placeFrame(cur_, tTrack);
    if (prof) times_.place += __rdtsc() - kA;
    dynamicCount = 0;
    frameLights_.clear();
    size_t index = 0;
    for (const Seen& sn : cur_) {
        const size_t i = index++;
        if (frameScratch_.size() + sizeof(blf::Instance) > frameSlotBytes_ - sizeof(blf::FrameSlot)) {  // slot full
            static bool told = false;
            if (!told) {
                told = true;
                log("ue: the frame slot (%u bytes) is full - %zu of %zu objects are not sent (the translucent ones come last)",
                    frameSlotBytes_, cur_.size() - i, cur_.size());
            }
            break;
        }
        blf::Instance in{};
        in.mesh = sn.mesh;
        in.material = sn.material;
        in.flags = sn.flags;
        const Placed& pl = placed_[i];
        const bool dynamic = pl.dynamic;
        if (prof) kA = __rdtsc();
        memcpy(in.world, pl.obj == UINT32_MAX ? sn.w : objs_[pl.obj].m, sizeof in.world);
        in.id = pl.obj == UINT32_MAX ? 0 : objs_[pl.obj].id;  // (the sky dome alone has none: placeFrame)
        if (dynamic) {
            in.flags |= blf::INST_DYNAMIC;
            ++dynamicCount;
        }
        if (!(sn.flags & blf::INST_SKY)) {
            ++placed;
            // A structure stretched at a slant is drawn as a deformed copy (shearVariant): its
            // lights are those of the original, put through the same deformation (review
            // 2026-11-30: rules, painted lamps and signal lamps went missing on such structures).
            const VariantOf* vo = nullptr;
            const std::vector<MeshLight>* mls = nullptr;
            const std::vector<MeshLight>* sls = nullptr;
            // Which tables can have something for this mesh is kept per mesh id (lightFlags_): nearly every
            // instance has no light at all and looks nothing up. (Until 2026-12-04 the lookups were cached as
            // pointers in the draw memo, valid while a counter that every change had to bump stood still.)
            {
                uint32_t lightMesh = sn.mesh;
                uint8_t lf = lightFlags(lightMesh);
                if (lf & kLightsCopy) {
                    auto v = variantOf_.find(sn.mesh);
                    if (v != variantOf_.end()) vo = &v->second, lightMesh = v->second.base, lf = lightFlags(lightMesh);
                }
                if (lf & kLightsOwn) {
                    auto ml = meshLights_.find(lightMesh);
                    if (ml != meshLights_.end()) mls = &ml->second;
                }
                if (sn.tex && (lf & kLightsSignal)) {
                    auto sl = signalLights_.find(((uint64_t)lightMesh << 32) | sn.tex);
                    if (sl != signalLights_.end()) sls = &sl->second;
                }
            }
            auto emit = [&](const MeshLight& e) {
                if (!vo) {
                    emitLight(e, in.world, dynamic);
                    return;
                }
                const float* l = vo->l;  // x' = x a + y b + z d, y' = y c + z e, z' = z f
                auto shear = [&](const float* p, float* q) { q[0] = p[0] * l[0] + p[1] * l[1] + p[2] * l[3], q[1] = p[1] * l[2] + p[2] * l[4], q[2] = p[2] * l[5]; };
                auto unit = [](float* q) {
                    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
                    if (n > 1e-9f) q[0] /= n, q[1] /= n, q[2] /= n;
                };
                MeshLight t = e;
                shear(e.at, t.at);
                shear(e.dir, t.dir), unit(t.dir);
                shear(e.axis, t.axis), unit(t.axis);
                emitLight(t, in.world, dynamic);
            };
            if (mls)
                for (const MeshLight& e : *mls) {
                    // A lamp found by its looks belongs to the texture (or to the plain white material:
                    // 0) it was found with: the same shape drawn with another texture is not that lamp
                    // (measured 2026-12-03: parts without a model file are drawn with two textures in turn).
                    if (!e.rule && e.tex != sn.tex) continue;
                    emit(e);
                }
            if (sls)
                for (const MeshLight& e : *sls) emit(e);
        }
        if (prof) times_.lights += __rdtsc() - kA;
        put(frameScratch_, &in);
        ++count;
    }
    {
        // (trackFrame tells a replaced scene by how much of a frame is where the map has it, against this)
        const uint32_t statics = placed - std::min(dynamicCount, placed);
        if (statics) lastStatics_ = statics, lastStaticsFrame_ = trackFrame_;
    }
    if (dump_.out.on()) dumpPlaces(t1, haveMain);
    const double t3 = nowSec();
    prev_.swap(cur_);
    cur_.clear();
    // (once per frame: the train cars met so far, when their number has changed - a test reads the last such line)
    if (trainCarParts_ != trainCarPartsLogged_ && nowSec() - trainCarsLoggedAt_ >= 1.0) {
        log("train cars: %zu files, %u parts (models of the map's other trains: no lamps by their looks)", trainCarFiles_.size(), trainCarParts_);
        trainCarPartsLogged_ = trainCarParts_;
        trainCarsLoggedAt_ = nowSec();
    }
    // the nearest lights of the route (the application has a fixed number of them)
    lightCount = 0;
    if (!frameLights_.empty()) {
        chooseLights();
        // When the instances have nearly filled the frame, the nearest lights that still fit go
        // (all or nothing sent none at all - review 2026-11-30).
        const size_t limit = frameSlotBytes_ - sizeof(blf::FrameSlot);
        const size_t room = frameScratch_.size() < limit ? (limit - frameScratch_.size()) / sizeof(blf::Light) : 0;
        size_t keep = frameLights_.size();
        if (keep > room) {
            const float cx = (float)viewInv_[12], cy = (float)viewInv_[13], cz = (float)viewInv_[14];
            auto d2 = [&](const blf::Light& l) { return (l.pos[0] - cx) * (l.pos[0] - cx) + (l.pos[1] - cy) * (l.pos[1] - cy) + (l.pos[2] - cz) * (l.pos[2] - cz); };
            std::partial_sort(frameLights_.begin(), frameLights_.begin() + room, frameLights_.end(), [&](const blf::Light& a, const blf::Light& b) { return d2(a) < d2(b); });
            keep = room;
            static int logged = 0;
            if (logged++ < 5) log("lights: the frame is nearly full - %zu of %zu lights sent", keep, frameLights_.size());
        }
        if (keep) {
            put(frameScratch_, frameLights_.data(), keep);
            lightCount = (uint32_t)keep;
        }
    }
    if (haveMain) {
        // the scene is in our world now: the view matrix carries the camera, the sun turns with it
        for (int k = 0; k < 16; ++k) fr.view[k] = (float)view_[k];
        // which world that is (blformat.h): the application drops what it kept from another one
        fr.world = (scnSerial_ << 24) | ((trackResets + 1) & 0xFFFFFF);
        if (fr.hasSun) {
            const bool changed = std::fabs(fr.sunDir[0] - sunRawLast_[0]) + std::fabs(fr.sunDir[1] - sunRawLast_[1]) + std::fabs(fr.sunDir[2] - sunRawLast_[2]) > 1e-4f;
            if (!sunWorldValid_ || sunResets_ != trackResets || changed) {
                const double sx = fr.sunDir[0], sy = fr.sunDir[1], sz = fr.sunDir[2];
                for (int k = 0; k < 3; ++k) sunWorld_[k] = sx * viewInv_[k] + sy * viewInv_[4 + k] + sz * viewInv_[8 + k];
                memcpy(sunRawLast_, fr.sunDir, sizeof sunRawLast_);
                sunWorldValid_ = true;
                sunResets_ = trackResets;
            }
            for (int k = 0; k < 3; ++k) fr.sunDir[k] = (float)sunWorld_[k];
        }
        sunByTime(fr);
        uint32_t sun = 0;
        if (fr.sunByTime) sun = fr.sunElevationDeg > 0 ? 0xFFFFFFu : 0u;
        else if (fr.hasSun)
            for (float c : fr.sunDiffuse) sun = (sun << 8) | (uint32_t)std::lround(255.0f * std::min(std::max(c, 0.0f), 1.0f));
        waterSun.store(sun, std::memory_order_relaxed);
    }
    if (haveMain) {
        static float lastL[6] = {-1, -1, -1, -1, -1, -1};
        const float curL[6] = {fr.sunDiffuse[0], fr.sunDiffuse[1], fr.sunDiffuse[2], fr.ambient[0], fr.ambient[1], fr.ambient[2]};
        float d = 0;
        for (int k = 0; k < 6; ++k) d += std::fabs(curL[k] - lastL[k]);
        if (d > 0.05f) {
            memcpy(lastL, curL, sizeof lastL);
            log("ue: light of the route: sun (%.2f %.2f %.2f) ambient (%.2f %.2f %.2f) hasSun=%u", curL[0], curL[1], curL[2], curL[3], curL[4], curL[5], fr.hasSun);
        }
    }
    // Giving back what has not been drawn for a while, and the log line of what is held: here, on the
    // second half's own thread, not on BVE's (a pass looks over every mesh, material and texture known;
    // submit() of the next frame waits for this anyway, and nothing of BVE's is touched).
    if (releaseMode_ > 0 && useFrame_ - lastReleaseFrame_ >= (releaseIdle_ ? 120u : 30u)) releaseUnused();
    logMemory(nowSec());
    flushPending();  // resources first: the frame may refer to them
    lastInstances = count;
    if (haveMain) {
        fr.instanceCount = count;
        fr.lightCount = lightCount;
        fr.headlight = fin_.headlight;
        memcpy(frameScratch_.data(), &fr, sizeof fr);
        const uint32_t seq = fin_.seq;  // taken by submit()
        auto* slot = (blf::FrameSlot*)(frames_ + (size_t)(seq % blf::kFrameSlots) * frameSlotBytes_);
        // Sequence lock: the reader (BveLink.cpp ReadLatestFrame) takes the copy only if seq is the same
        // before and after. The stores must reach memory in this order, so they are volatile with
        // release fences between them (a plain first store may legally be dropped by the compiler).
        volatile uint32_t& slotSeq = slot->seq;
        slotSeq = 0;
        std::atomic_thread_fence(std::memory_order_release);
        slot->bytes = (uint32_t)frameScratch_.size();
        memcpy(slot + 1, frameScratch_.data(), frameScratch_.size());
        std::atomic_thread_fence(std::memory_order_release);
        slotSeq = seq;
        std::atomic_thread_fence(std::memory_order_release);
        *(volatile uint32_t*)&ctrl_->frameSeq = seq;
        if (frameEvent_) SetEvent(frameEvent_);
    }
    const double t4 = nowSec();
    lastFinishMs = (t4 - t1) * 1000.0;
    if (lastFinishMs > 60.0 && seq_ > 20 && slowLogBudget_ > 0) {
        --slowLogBudget_;
        log("ue slow: second half %.0f ms = camera %.0f + placement and lights %.0f + rest %.0f (instances %u, new in the map %u, lights %zu)", lastFinishMs,
            (t2 - t1) * 1000.0, (t3 - t2) * 1000.0, (t4 - t3) * 1000.0, count, mapNew, frameLights_.size());
    }
    times_.ticks += __rdtsc() - k0;
    times_.track += (t2 - t1) * 1000.0, times_.loop2 += (t3 - t2) * 1000.0, times_.rest += (t4 - t3) * 1000.0;
    times_.total += lastFinishMs;
    ++times_.frames;
    if (times_.since == 0) times_.since = t4;
    if (t4 - times_.since >= 5.0 && times_.frames) {
        const double n = times_.frames;
        if (prof && times_.ticks) {
            const double msPerTick = times_.total / (double)times_.ticks;
            log("[submit] avg %.2f ms = loop1 %.2f + camera %.2f + loop2 %.2f + rest %.2f | per draw (ms/frame): key %.2f resolve %.2f shear %.2f "
                "placement %.2f lights %.2f | draws/frame %.0f, put off %.1f | remembered %.1f%% (%llu new) of %zu, checked %llu, differing %llu",
                times_.total / n, times_.loop1 / n, times_.track / n, times_.loop2 / n, times_.rest / n, times_.tex * msPerTick / n, times_.mesh * msPerTick / n,
                times_.shear * msPerTick / n, times_.place * msPerTick / n, times_.lights * msPerTick / n, times_.draws / n, deferredSum_ / n,
                memoHits_ + memoMisses_ ? 100.0 * memoHits_ / (memoHits_ + memoMisses_) : 0.0, (unsigned long long)memoMisses_, drawMemo_.size(),
                (unsigned long long)memoChecked_, (unsigned long long)memoDiffs_);
        } else {
            log("[submit] avg %.2f ms = loop1 %.2f + camera %.2f + loop2 %.2f + rest %.2f%s | draws put off %.1f/frame | remembered %.1f%% (%llu new) of %zu%s", times_.total / n, times_.loop1 / n,
                times_.track / n, times_.loop2 / n, times_.rest / n, finishMode_ > 0 ? " (only loop1 on BVE's thread)" : "", deferredSum_ / n, memoHits_ + memoMisses_ ? 100.0 * memoHits_ / (memoHits_ + memoMisses_) : 0.0,
                (unsigned long long)memoMisses_, drawMemo_.size(), memoCheck_ ? (memoDiffs_ ? " - CACHECHECK DIFFERENCES" : " - checked, no difference") : "");
            if (memoCheck_) log("cachecheck: %llu checked, %llu differing (since the start)", (unsigned long long)memoChecked_, (unsigned long long)memoDiffs_);
        }
        times_ = SubmitTimes{};
        memoHits_ = memoMisses_ = 0;
        deferredSum_ = 0;
        times_.since = t4;
    }
}

// The picture to show this frame. Not simply the newest one: the application finishes a picture
// about when BVE composes its frame, so "the newest" was sometimes one frame old and sometimes two -
// the same picture twice, then one left out, several times a second. Instead the picture made for the
// frame two before this one is shown whenever it is there, which it is as long as the application
// keeps up; that costs at most one frame of delay and makes the motion even.
ID3D12Resource* UeLink::latestImage(uint32_t* index, uint32_t* frameSeq) {
    if (!ctrl_ || !fence_ || ctrl_->ueState == 0 || !warm_ || hung_) return nullptr;
    const uint64_t done = fence_->GetCompletedValue();
    const int32_t kLag = 2;
    int same = -1, upTo = -1, after = -1;   // the one shown last / newest that is at least kLag old / oldest newer than that
    int32_t upToAge = 0, afterAge = 0;
    uint32_t seqs[blf::kImageCount] = {};
    for (uint32_t i = 0; i < blf::kImageCount; ++i) {
        // The application rewrites an entry as fenceValue = MAX, frameSeq, generation, fenceValue
        // (BveLink.cpp). Read the fence value before and after the rest: fence values only grow, so
        // equal values mean the entry was not rewritten in between.
        const volatile blf::ImageInfo& src = ctrl_->images[i];
        blf::ImageInfo info;
        info.fenceValue = src.fenceValue;
        std::atomic_thread_fence(std::memory_order_acquire);
        info.frameSeq = src.frameSeq;
        info.generation = src.generation;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (src.fenceValue != info.fenceValue) continue;
        if (info.generation != generation_ || info.fenceValue == UINT64_MAX || info.fenceValue > done) continue;
        seqs[i] = info.frameSeq;
        const int32_t age = (int32_t)(seq_ - info.frameSeq);          // frames behind the current one
        const int32_t newer = (int32_t)(info.frameSeq - shownSeq_);   // > 0: not shown yet
        if (shownSeq_ && newer == 0) same = (int)i;
        if (shownSeq_ && newer <= 0) continue;
        if (age >= kLag) { if (upTo < 0 || age < upToAge) { upTo = (int)i; upToAge = age; } }
        else if (after < 0 || age > afterAge) { after = (int)i; afterAge = age; }
    }
    {
        // still making pictures? (a hung application: BveLightUE draws the scene itself from now on)
        uint32_t newest = 0;
        for (uint32_t s : seqs)
            if (s && (!newest || (int32_t)(s - newest) > 0)) newest = s;
        if (watchHang(newest)) return nullptr;
    }
    int best = upTo >= 0 ? upTo : after >= 0 ? after : same;
    if (best < 0) {
        // nothing newer and the one shown last is gone (the application started over): take any
        for (uint32_t i = 0; i < blf::kImageCount; ++i) if (seqs[i] && (best < 0 || (int32_t)(seqs[i] - seqs[best]) > 0)) best = (int)i;
        if (best < 0) return nullptr;
    }
    shownSeq_ = seqs[best];
    if (frameSeq) *frameSeq = seqs[best];
    if (index) *index = (uint32_t)best;
    return images_[best];
}

// The application writes the camera before it announces the image and sets frameSeq last (0 while
// it rewrites it): a copy whose frame number matches before and after copying is whole.
bool UeLink::imageCamera(uint32_t index, uint32_t frameSeq, blf::ImageCamera* out) const {
    if (!ctrl_ || index >= blf::kImageCount || !depthImages_[index] || frameSeq == 0) return false;
    const volatile blf::ImageCamera& src = ctrl_->cams[index];
    if (src.frameSeq != frameSeq) return false;
    MemoryBarrier();
    memcpy(out, (const void*)&src, sizeof *out);
    MemoryBarrier();
    return src.frameSeq == frameSeq && out->frameSeq == frameSeq && out->hasDepth != 0;
}

}  // namespace bl
