// Direct3D 12 renderer: draws a recorded frame into its own swap chain on a child window.
#pragma once
#include "recorder.h"
#include "d3dutil.h"
#include "framegen.h"
#include "glassgpu.h"
#include "glassparts.h"
#include "glasswater.h"
#include "uelink.h"

#include <array>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_map>

namespace bl {

class Renderer {
public:
    // A renderer is made and let go only through Ptr (the constructor and the destructor are private): its deleter
    // releases it once the card is through with all that was submitted with it, else leaves it in memory on
    // purpose (Release, renderer12.cpp) - whether DeviceProxy resets it, replaces it or a failed init drops it.
    struct Release {
        void operator()(Renderer* r) const;
    };
    using Ptr = std::unique_ptr<Renderer, Release>;
    static Ptr create() { return Ptr(new Renderer); }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool init(HWND deviceWindow, UINT width, UINT height);
    void resize(UINT width, UINT height);
    void setVisible(bool visible);
    // bvelightue.ini changed while BVE runs (DeviceProxy::applySettings): [Render] MaxFps, FrameGen (when
    // Streamline was set up at the start), FrameGenFps and the rain on the glass ([Glass], while in use)
    void applySettings(const Config& before);
    void windowGone();  // the game's window is being destroyed: frame generation off, nothing more is drawn
    // The Direct3D 12 device was removed (driver reset / update, the card hung), or the card did not finish
    // within the wait's limit (waitFence). Nothing is drawn any more and the view is hidden; the owner closes the
    // renderer and shows Direct3D 9 (DeviceProxy::dropLostRenderer).
    bool deviceLost() const { return lost_; }
    uint16_t internLayout(const VertexLayout& l);
    const std::vector<VertexLayout>& layouts() const { return layouts_; }

    // Draws the frame and presents it. With `capture`, also returns the image as BGRA pixels.
    // `allowShadows` = false draws the plain Direct3D 9 look (used for comparisons).
    void render(const FrameRecord& rec, std::vector<uint32_t>* capture, bool allowShadows = true);
    // Test ([Test] FgDump = 1, docs/FRAMEGEN.md): fgKeepPrev keeps the picture before the current one;
    // with the next captured frame that has frame generation's inputs they are written to the file
    // fgDumpNext (read by src/BveLightUE/test/fg-reproject.py), which is then cleared.
    bool fgKeepPrev = false;
    std::wstring fgDumpNext;

    // ray-traced sun shadows (Phase 2)
    bool shadowsAvailable() const { return rtOk_; }
    bool shadows = false;          // wanted by the user
    float shadowStrength = 1.0f;   // 1 = shadows lose all of the sun's diffuse light
    bool shadowAuto = true;        // derive the strength from the route's light instead
    float shadowContrast = 3.5f;   // automatic: brightness of sunlit ground / shadowed ground
    float lastShadowStrength = 0;
    float shadowBias = 0.02f;      // metres

    // HDR, bloom and tone mapping (Phase 2). Needs the same hardware as the shadows.
    bool postAvailable() const { return postOk_; }
    bool post = false;             // wanted by the user
    float sunBoost = 1.75f;        // the sun's direct light is multiplied by this
    float skyBoost = 1.3f;        // brightness of the sky
    float bloomAmount = 1.0f;      // 1 = default strength
    float aoStrength = 0.8f;       // ambient occlusion: 0 = off, 1 = full
    float aoRange = 2.0f;          // metres
    bool lastHdr = false;

    // Unreal Engine as the renderer of the 3D scene (U1). The link is owned by the device proxy.
    // Available: the application's picture can be shown (needs neither ray tracing nor HDR).
    bool ueAvailable() const { return composeOk_; }
    void setUeLink(UeLink* link) { ue_ = link; }
    ID3D12Device* device() const { return dev_.Get(); }
    bool lastUe = false;          // the last frame showed the application's image
    uint32_t ueRepeats = 0, ueSkips = 0, ueShownSeq = 0;  // the same picture shown again / pictures left out (pacing)
    uint32_t lastUeLag = 0;       // BVE frames between that image and the frame it was shown in

    // Rain on the cab's front glass and windscreen wipers (weather rain / heavyrain, [Glass] in
    // bvelightue.ini; docs/GLASS_RAIN_DESIGN.md): drawn over the application's picture, under BVE's cab panel.
    // The device tells the glass's time - the scenario's clock, or the wall clock where the scenario has none
    // (GlassBlade, glasswater.h) -, the speed, and how open the sky is.
    double glassTime = 0;
    GlassClock glassClock = GlassClock::Wall;
    uint32_t glassResets = 0;  // how often the vehicle was set anew so far (GlassBladeIn::resets)
    float glassSpeedKmh = 0;
    float glassSkyOpen = 1;  // 0 in a tunnel .. 1 in the open: no rain on the glass where none falls
    // The vehicle's drawn wiper (only in Wiper = auto; device.cpp, setUpVehicleWiper): the image files of the
    // vehicle's wiper needles (normalizePath: full, lower case) with a name for the log, and which two of them
    // are the day and the night image of one needle (one part when drawn at the same pose). Each frame BVE's
    // draws after the 3D scene with a texture loaded from one of these files are the wiper's parts
    // (glassparts.h); empty: none - nothing wipes. Every part is followed anew.
    struct GlassWiperImage {
        std::wstring path;
        std::string name;
    };
    void setGlassWiperImages(std::vector<GlassWiperImage> images, std::vector<std::pair<uint32_t, uint32_t>> dayNight);
    // The panel's place for the rain on the glass, once per load (glassparts.h; docs/GLASS_RAIN_DESIGN.md 2.2):
    // [This]'s numbers with its range (placed: Resolution and Center read; else the screen is taken as the panel - the
    // default view is the identity but for the draw's half pixel - and there are no images: the panel's pixels are
    // not known), and the images whose draws tell where the panel lies on the screen (panelImagePath's form), each at
    // its Location (panel pixels), with a label for the log.
    struct GlassRefImage {
        std::wstring path;
        std::string label;
        double x = 0, y = 0;
    };
    struct GlassPanelSetup {
        bool placed = false;
        GlassPanelPlace place;
        std::vector<GlassRefImage> images;
    };
    void setGlassPanel(GlassPanelSetup setup);
    bool glassMade() const { return glassGpu_.passMade(); }  // the glass's pipeline exists (it may sleep)
    // [Glass] Wiper: auto = the vehicle's wiper wipes where BVE draws it (setGlassWiperImages), nothing without
    // one; off = none. On = our own clock-driven wiper with its blades drawn, a test tool ([Test] OwnWiper = 1)
    using WiperMode = GlassWiperMode;
    WiperMode glassWiperMode() const { return glassMode_; }
    const char* glassWiperModeName() const;
    // Our blade and the vehicle's drawn wiper parts are followed anew (another wiper setting, a scenario
    // loaded): nothing is wiped across the jump. The water stays.
    void resetGlassBlade();
    // All water off the glass (another scenario, [Glass] GlassRain switched off); `why` goes to the log.
    void clearGlassWater(const char* why);
    bool glassAwake() const { return glassAwake_; }  // the water is updated and drawn
    float glassBladeP() const { return glassBlade_.position(); }  // the blade position used in the last frame (< 0: none)
    // What happened to the water since the last call (the [glass] log line): the map's updates and of them
    // those that stamped new still drops; the running drops started, ended by their life, gone over the glass's
    // edge, pushed by the wiper and of those the ones that found no place; the most at once. And parts of
    // lastGlassCpuMs, summed (ms): the panel's place and the blades (updateGlass), the update's CPU half
    // (GlassRain::tick); the rest is the passes' set-up. The vehicle's drawn wiper (glassparts.h): its parts and
    // the draws of wiper images in the last frame the glass was drawn in, the part paths followed (a part that
    // went a stamp step from its last stamped pose) and the wipe stamps made since the last call. The panel's
    // place: frames the glass was drawn in, and of them those with a reference draw; the reference draws of the
    // last such frame; the frames self-checked, the pair of reference draws with the least room left under its bound
    // (or the furthest past it): its disagreement and that bound (screen pixels; glassparts.h), and the pairs not
    // compared (another pass). Frames the glass was drawn in with wiper parts drawn but no reference (no poses: a gap).
    // The wipe stamps the map took that wiped nothing: their part image could not be put on the card (GlassGpu::wipesDropped).
    // Frames whose glass pass drew the water and read the map off its shares 0..1 at one of its outermost reads (the
    // screen's corner pixels, a quarter pixel in from the corners: PSGlass) - the pass draws no water there. Causes:
    // the view went past the range and its margins on either side (GlassRainParams::rangeMarginPx: the cab's sway, a
    // zoom out), the map is capped (mapTexelsMost: the range and its margins not covered to their ends;
    // glassparts.h, glassMapOnPanel), or the screen reaches past the panel plane's horizon.
    struct GlassStats {
        uint32_t updates = 0, stamps = 0, spawned = 0, expired = 0, leftArea = 0, pushed = 0, pushedOff = 0, maxDrops = 0;
        uint32_t parts = 0, partDraws = 0, paths = 0, wipeStamps = 0;
        uint32_t partSteps = 0;  // the most steps one part's path took in a frame (0: no path)
        uint32_t partsUnseen = 0, partJumps = 0, partBent = 0;  // GlassPartsFrame::unseen, jumps, bent
        uint32_t partsNoRef = 0;  // frames that drew the vehicle's wiper without a reference draw (no poses: a gap)
        uint32_t wipesUnwiped = 0;  // wipe stamps taken that wiped nothing (their image could not be made on the card)
        uint32_t mapOutside = 0;    // frames whose glass pass drew the water and read the map off its shares 0..1
        // refOtherPass: pairs of reference draws the self-check did not compare (drawn in another pass)
        uint32_t frames = 0, refFrames = 0, refDraws = 0, refChecks = 0, refOtherPass = 0;
        double refOff = 0, refBound = 0;
        bool refPair = false;  // refOff / refBound are of a pair (else none was compared)
        double bladeMs = 0, tickMs = 0;
    };
    int glassDrops() const { return rain_ ? (int)rain_->drops().size() : 0; }  // the running drops now
    GlassStats takeGlassStats();
    float glassIntensity() const { return glassIntensity_; }  // the rain on the glass in the last frame, 0..1
    float glassSleepIn() const { return rain_ && glassAwake_ ? rain_->sleepTimer() : 0; }  // seconds without rain left until it sleeps
    float glassFovDeg() const;  // the 3D scene's vertical field of view
    // Test ([Test] GlassDump = 1): with the next captured frame the water map, the running drops and the
    // picture before and after the glass pass are written to this file (read by
    // src/BveLightUE/test/glass-dump.py), which is then cleared.
    std::wstring glassDumpNext;
    // direction changes of the blade since the last call (the [glass] log line)
    uint32_t takeGlassSweeps() { return glassBlade_.takeSweeps(); }
    // whether the glass clock has moved since the last call (the log's "moving": 0 while BVE is paused)
    bool takeGlassClockMoved();
    double lastGlassCpuMs = 0;
    // GPU time of the glass pass and the map's updates, from timestamps around them. Read when its frame
    // context comes round again, so it is the time of the frame kFrames before this one; 0 when that frame
    // had no glass pass (or the queue gives no timestamps).
    double lastGlassGpuMs = 0;

    UINT width() const { return width_; }
    UINT height() const { return height_; }

    // statistics of the last frame
    double lastCpuMs = 0;
    double lastPresentMs = 0;  // time in the swap chain's Present and the message pump
    uint32_t lastUploads = 0;
    uint64_t lastUploadBytes = 0;
    uint32_t lastSkipped = 0;
    uint32_t lastRtInstances = 0;
    uint32_t lastBlasBuilt = 0;

private:
    Renderer() = default;  // create
    ~Renderer();           // Release
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    static constexpr int kFrames = 2;
    static constexpr size_t kKeptPageBytes = 64ull << 20;    // the first upload page of a frame context, kept
    static constexpr size_t kUploadPageBytes = 32ull << 20;  // further pages: a frame that brings more than that
    static constexpr uint32_t kSrvCount = 32768;
    static constexpr uint32_t kSamplerCount = 2048;

    using Upload = UploadSpan;
    struct FrameCtx {
        ComPtr<ID3D12CommandAllocator> alloc;
        uint64_t fenceValue = 0;
        // The Unreal pictures its commands may read (the link's, any of them: they are bound by descriptor), held until
        // its fence is waited for - the link lets go of them without waiting for our queue (a remake comes after a
        // waitIdle; but the link closed before a hung card's renderer is let go, or the renderer then left in memory)
        ComPtr<ID3D12Resource> ueHeld[blf::kImageCount * 4];  // picture, depth, motion, panel (docs/VR.md)
        // Upload memory (allocUpload) is filled page after page. The first page is made once and kept
        // (with the application drawing, a frame needs a few MB); the further ones, and buffers of their
        // own for single uploads bigger than a page, are temps, released when this context is reused.
        ComPtr<ID3D12Resource> keptPage;
        uint8_t* keptPtr = nullptr;
        std::vector<ComPtr<ID3D12Resource>> temps;
        ID3D12Resource* page = nullptr;  // the page being filled
        uint8_t* pagePtr = nullptr;
        size_t pageUsed = 0, pageBytes = 0;
        uint8_t timed = 0;  // the timestamp pairs its last frame recorded (bit per part: gpuTimeBegin / gpuTimeEnd)
        // a new frame on this context (its fence was waited for): back to the start of the kept page
        void resetUploads() {
            temps.clear();
            page = keptPtr ? keptPage.Get() : nullptr;  // (not mapped: every upload goes to a page of temps)
            pagePtr = keptPtr;
            pageUsed = 0;
            pageBytes = page ? kKeptPageBytes : 0;
        }
    };
    struct Dead {
        ID3D12Resource* res;
        uint32_t srv;
        uint64_t frame;
    };
    struct Resolved {
        D3D12_VERTEX_BUFFER_VIEW vbv;
        D3D12_INDEX_BUFFER_VIEW ibv;
        uint32_t srv;
        bool ok;
        MirrorRes* vbM;
        MirrorRes* ibM;
        MirrorRes* texM;
    };
    struct BlasKey {
        uint64_t vbId, ibId;
        uint32_t vbVer, ibVer, vbStart, stride, idxStart, idxCount;
        bool operator==(const BlasKey& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    struct BlasKeyHash {
        size_t operator()(const BlasKey& k) const {
            uint64_t h = 1469598103934665603ull;
            const uint64_t* p = reinterpret_cast<const uint64_t*>(&k);
            for (size_t i = 0; i < sizeof(BlasKey) / 8; ++i) h = (h ^ p[i]) * 1099511628211ull;
            return (size_t)h;
        }
    };
    struct Blas {
        ID3D12Resource* res = nullptr;
        uint64_t va = 0;
        uint64_t lastUsed = 0;
    };

    bool createDevice();
    bool createSwapChain();
    bool createTargets();
    bool createPipelineBasics();
    bool initRt();
    bool buildRt(FrameCtx& f, const FrameRecord& rec, size_t begin, size_t end);
    Blas* blasFor(const Cmd& c, const Resolved& r, const VertexLayout& l);
    // Waits for the card (at most kGpuWaitMs): true once it is through with the work up to the value / with all
    // submitted (waitIdle) - what that work used may then be reset, released or (fenceReached) read. False: it did
    // not finish in time and is treated as hung (renderer12.cpp).
    // `what` names what was waited for, in the log line when it ran out ("a frame", ...).
    [[nodiscard]] bool waitFence(uint64_t value, const char* what);
    [[nodiscard]] bool waitIdle(const char* what);
    bool fenceWaitFor(uint64_t value, DWORD ms);  // waitFence's wait: true once reached within ms
    // waitIdle, then frame generation suspended; false when either did not finish in time (renderer12.cpp)
    [[nodiscard]] bool waitIdleFrameGenOff(const char* what);
    bool endFrameGen(const char* what);  // frame generation shut down for good; false: not through in time
    bool finishGpu();            // Release's last wait
    void abandon();    // Release: the renderer is left in memory
    // GPU time of stretches of one frame's commands (the glass: part 0 the glass pass, part 1 its motion
    // vectors under frame generation): a begin/end pair of D3D12 timestamps per part and frame context,
    // resolved into tsRb_ and read when that context comes round again (its fence was waited for;
    // gpuTimeRead). tsMsPerTick_ = 0: the queue gives no timestamps and nothing is timed.
    static constexpr int kTimedParts = 2;
    bool initTimestamps();
    void gpuTimeBegin(FrameCtx& f, int part);
    void gpuTimeEnd(FrameCtx& f, int part);
    double gpuTimeRead(FrameCtx& f);  // ms of the parts timed in this context's last frame together, 0 if none
    ComPtr<ID3D12QueryHeap> tsHeap_;
    ComPtr<ID3D12Resource> tsRb_;
    double tsMsPerTick_ = 0;
    void syncChildWindow();
    void reapDead(bool all);
    void drainMessages();
    bool fenceReached(uint64_t value) const;
    Upload allocUpload(FrameCtx& f, size_t bytes, size_t align);
    void transition(ID3D12Resource* res, uint32_t& state, D3D12_RESOURCE_STATES to);
    bool ensureBuffer(FrameCtx& f, MirrorRes& m, IDirect3DResource9* r, bool index);
    bool ensureTexture(FrameCtx& f, MirrorRes& m, IDirect3DTexture9* t);
    void resolveDraws(FrameCtx& f, const FrameRecord& rec, size_t ownBegin, const Upload& arena);  // render's resource step
    void sweepMirrors(bool ueNow);
    ID3D12PipelineState* pso(const PipeKey& key, int variant);  // 0 plain, 1 shadows, 2 shadows + HDR target,
                                                                 // 3 the panel apart (docs/VR.md): alpha accumulates
                                                                 // as coverage, colour premultiplied

    // Set-up shared by the full-screen passes (copy of the application's picture, post-processing,
    // ambient occlusion, rain on the glass, frame generation's inputs, the frame-rate label).
    // (d3dutil.h, with this renderer's device and command list.) linearClamp: the static sampler s0 (linear,
    // clamped) for the pixel shader.
    bool createRootSig(const D3D12_ROOT_SIGNATURE_DESC& desc, const char* what, ComPtr<ID3D12RootSignature>& out) {
        return bl::createRootSig(dev_.Get(), desc, what, out);
    }
    bool fullscreenRootSig(std::initializer_list<FsParam> params, bool linearClamp, const char* what, ComPtr<ID3D12RootSignature>& out) {
        if (linearClamp) return bl::fullscreenRootSig(dev_.Get(), params, {fsSamplerClamp(0)}, what, out);
        return bl::fullscreenRootSig(dev_.Get(), params, {}, what, out);
    }
    bool fullscreenPso(ID3D12RootSignature* rs, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps, UINT rtCount,
                       const DXGI_FORMAT* formats, const D3D12_RENDER_TARGET_BLEND_DESC* blend, ComPtr<ID3D12PipelineState>& out) {
        return bl::fullscreenPso(dev_.Get(), rs, vs, ps, rtCount, formats, blend, out);
    }
    void beginFullscreen(ID3D12RootSignature* rs, ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT rtCount,
                         UINT w, UINT h, D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        bl::beginFullscreen(cl_.Get(), rs, pso, rtv, rtCount, w, h, topology);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu(UINT slot) const { return {rtvBase_.ptr + (SIZE_T)slot * rtvSize_}; }
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu(uint32_t i) const { return {srvCpuBase_.ptr + (SIZE_T)i * srvSize_}; }
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu(uint32_t i) const { return {srvGpuBase_.ptr + (UINT64)i * srvSize_}; }

    bool initCompose();
    bool postPipeline(const char* entry, DXGI_FORMAT fmt, bool additive, ComPtr<ID3D12PipelineState>& out);
    bool initPost();
    bool createHdrTargets();
    struct AoParams {
        float invView[16];
        float projInfo[4];
    };
    void runPost(FrameCtx& f, D3D12_CPU_DESCRIPTOR_HANDLE target, const AoParams* ao);
    // render's steps over the 3D scene's commands [rtBegin, rtEnd): the shadow strength, the occlusion pass's camera
    float shadowStrengthNow(const FrameRecord& rec, size_t rtBegin, size_t rtEnd, bool shadowsNow, bool hdr) const;
    static bool aoCamera(const FrameRecord& rec, size_t rtBegin, size_t rtEnd, AoParams& aoParams);
    uint32_t sampler(const SamplerKey& key);
    uint32_t allocSrv();
    static void onMirrorDestroyed(MirrorRes& m, void* ctx);

    HWND parent_ = nullptr, child_ = nullptr;
    bool gone_ = false;
    bool lost_ = false;  // device removed (checkLost) or the card hung (waitFence): enterLost
    // the card did not finish in time (waitFence): it may still use what was submitted, nothing of it is reset or
    // released before Release's last check (the Unreal pictures the unfinished frames read: FrameCtx::ueHeld)
    bool hung_ = false;
    bool checkLost(HRESULT hr, const char* where);
    void enterLost();
    UINT width_ = 0, height_ = 0;
    bool tearing_ = false, visible_ = false;
    RECT childRect_{};

    ComPtr<IDXGIFactory4> factory_;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12InfoQueue> infoQueue_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12DescriptorHeap> rtvHeap_, dsvHeap_, srvHeap_, sampHeap_;
    ComPtr<ID3D12Resource> backbuf_[2], depth_, readback_;
    UINT rtvSize_ = 0, srvSize_ = 0, sampSize_ = 0;
    // starts of rtvHeap_ and srvHeap_ (the heaps are made once, in createDevice): rtvCpu / srvCpu / srvGpu
    D3D12_CPU_DESCRIPTOR_HANDLE rtvBase_{}, srvCpuBase_{};
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpuBase_{};
    FrameCtx frames_[kFrames];
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceCounter_ = 0;
    // What of the last frame the backend's next Present waits for without a limit (FrameGen::presentWaitsFor, asked
    // after the last Present): that frame's own fence value (Work), one signalled after its Present (Present), 0 else
    uint64_t presentWaitValue_ = 0;
    ComPtr<ID3D12Fence> testStall_;  // [Test] StallGpuAtFrame: a fence the queue waits for and nobody signals (render)
    uint64_t frameNo_ = 0;

    ComPtr<ID3D12RootSignature> rootSig_;
    ComPtr<ID3DBlob> vs_, ps_;
    ComPtr<ID3D12Resource> whiteTex_, dummyVB_;
    D3D12_VERTEX_BUFFER_VIEW dummyVbv_{};

    std::vector<VertexLayout> layouts_;
    std::unordered_map<std::string, ComPtr<ID3D12PipelineState>> psos_;
    std::unordered_map<std::string, uint32_t> samplers_;
    std::vector<uint32_t> freeSrv_;
    uint32_t srvNext_ = 1;  // slot 0 = white texture
    std::vector<Dead> dead_;
    // Giving back copies nothing draws from while the application draws the scene (sweepMirrors).
    // Uploads are counted over a window of frames for the log.
    static constexpr uint64_t kSweepEvery = 120;     // frames between two sweeps
    static constexpr uint64_t kUnusedFrames = 600;   // a copy not asked for in this many frames goes
    static constexpr double kUeSteadySec = 5.0;      // ... once the application has drawn this long without a break
    double ueSteadySince_ = 0;                       // 0 = the last frame did not show the application's picture
    uint32_t sweepCount_ = 0;
    uint64_t winFrames_ = 0, winUploads_ = 0, winUploadBytes_ = 0;
    std::vector<Resolved> resolved_;
    std::vector<uint64_t> passVA_;
    int warnBudget_ = 40;
    // the debug layer's messages logged so far, by their id: each kind at most kSameDebugMessages times (one
    // that comes every frame would use up the budget before anything else is seen)
    static constexpr int kSameDebugMessages = 3;
    std::unordered_map<int, int> debugSeen_;

    // ray tracing
    static constexpr uint64_t kBlasScratchBytes = 32ull << 20;
    static constexpr uint32_t kBlasPerFrame = 128;
    bool rtOk_ = false;
    ComPtr<ID3D12Device5> dev5_;
    ComPtr<ID3D12GraphicsCommandList4> cl4_;
    ComPtr<ID3D12RootSignature> rootSigRt_;
    ComPtr<ID3D12Resource> tlas_, tlasScratch_, blasScratch_;
    uint64_t tlasBytes_ = 0, tlasScratchBytes_ = 0, blasScratchUsed_ = 0;
    uint64_t instVA_ = 0;
    std::unordered_map<BlasKey, Blas, BlasKeyHash> blas_;

    // the full-screen root signature (initCompose), shared by the copy of the application's picture
    // and the post-processing passes, and the vertex shader of the full-screen passes (VSFull with uv:
    // copy, post-processing, glass)
    ComPtr<ID3D12RootSignature> rootSigPost_;
    ComPtr<ID3DBlob> fullVs_;

    // HDR scene image and bloom chain
    static constexpr int kBloomLevels = 5;
    // the slots of rtvHeap_
    enum : UINT {
        kRtvBackBuffer = 0,                        // two: the swap chain's buffers
        kRtvHdr = kRtvBackBuffer + 2,              // the HDR scene image
        kRtvBloom = kRtvHdr + 1,                   // kBloomLevels: the bloom chain, largest first
        kRtvAo = kRtvBloom + kBloomLevels,         // two: ambient occlusion (traced, blurred along x)
        kRtvCount = kRtvAo + 2
    };
    bool postOk_ = false;
    ComPtr<ID3D12Resource> hdr_, bloomTex_[kBloomLevels];
    uint32_t hdrState_ = 0, bloomState_[kBloomLevels] = {};
    uint32_t hdrSrv_ = UINT32_MAX, bloomSrv_[kBloomLevels] = {};
    UINT bloomW_[kBloomLevels] = {}, bloomH_[kBloomLevels] = {};
    ComPtr<ID3D12PipelineState> psoBright_, psoDown_, psoUp_, psoComposite_, psoAo_, psoAoBlur_;
    // ambient occlusion (RTV heap: after the bloom levels)
    ComPtr<ID3D12Resource> aoTex_[2];
    uint32_t aoState_[2] = {};
    uint32_t aoSrv_[2] = {UINT32_MAX, UINT32_MAX}, depthSrv_ = UINT32_MAX;
    uint32_t depthState_ = 0;
    bool debugAo_ = false;  // [Post] DebugAo=1: show the occlusion alone

    // Unreal Engine images
    UeLink* ue_ = nullptr;
    bool composeOk_ = false;  // initCompose: the picture can be shown
    ComPtr<ID3D12PipelineState> psoCopy_;
    uint32_t ueSrv_[blf::kImageCount] = {};
    uint32_t ueSrvGeneration_ = 0;
    void blitUe(FrameCtx& f, D3D12_CPU_DESCRIPTOR_HANDLE target, uint32_t index, uint32_t seq, UINT bb, uint32_t& bbState, bool glassDump);

    // The cab panel for the headset (VR display, docs/VR.md): while the application shares panel
    // pictures (UeLink::panelWanted), the draws after the 3D scene (the panel and BVE's 2D) are
    // drawn a second time into the next shared panel texture, over transparency, in the same
    // command list as the frame. panelPending* is what render() signals and announces after the
    // commands are submitted (index UINT32_MAX: none this frame).
    void drawPanelApart(FrameCtx& f, const FrameRecord& rec, size_t begin, uint32_t firstDraw, uint64_t drawCbVa);
    ComPtr<ID3D12DescriptorHeap> panelRtvHeap_, panelDsvHeap_;
    ComPtr<ID3D12Resource> panelDepth_;
    uint32_t panelRtvGeneration_ = 0;
    uint32_t panelNext_ = 0;
    uint32_t panelPendingIndex_ = UINT32_MAX;
    uint32_t panelPendingSeq_ = 0;

    // rain on the glass and wipers
    bool initGlass();
    bool makeGlassPipeline();
    void readGlassSettings();
    void updateGlass();
    // The half on the card (glassgpu.h): the glass pass's pipelines and, once it has rained, the water's. It
    // borrows this renderer's shader-resource heap and the frame's upload memory.
    GlassGpu glassGpu_;
    struct GlassHost final : GlassGpuHost {
        Renderer& r;
        FrameCtx* frame = nullptr;  // the frame being recorded (uploads): set only while blitUe records the glass, else none - no upload outside it
        explicit GlassHost(Renderer& r_) : r(r_) {}
        uint32_t allocSrv() override { return r.allocSrv(); }
        D3D12_CPU_DESCRIPTOR_HANDLE srvCpu(uint32_t slot) const override { return r.srvCpu(slot); }
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu(uint32_t slot) const override { return r.srvGpu(slot); }
        UploadSpan upload(size_t bytes, size_t align) override { return frame ? r.allocUpload(*frame, bytes, align) : UploadSpan{}; }
        ID3DBlob* fullscreenVs() const override { return r.fullVs_.Get(); }
    } glassHost_{*this};
    // What this frame's glass pass drew, for its motion vectors (drawGlassMotion, after kFgShader's PSMotion)
    struct GlassMotion {
        uint64_t frame = UINT64_MAX;            // the frame it is of
        D3D12_GPU_VIRTUAL_ADDRESS cb = 0;       // its GlassCB
        bool water = false;
        int blades = 0;                         // our blades drawn (0: none)
        uint32_t pictureSrv = 0, depthSrv = 0;
        D3D12_RECT bladeBox{};                  // the pixels our blades can cover this frame (their motion pass)
    } glassMv_;
    void drawGlassMotion(FrameCtx& f, D3D12_CPU_DESCRIPTOR_HANDLE mvTarget);
    // our blades as drawn in the frame before (their motion: they turn, and the frame's view moves the panel they
    // are fixed to): the pivots, the length, the angle
    GlassShown glassShown_{};
    // on: the glass pass is drawn (the water awake, or our own blades); weather: the rain of [UE] Weather with
    // [Glass] GlassRain on (0: none); intensity: the rain on the glass this frame (the weather's, as far as
    // the sky is open); awake: the water is updated and drawn - while it rains and, after the rain, until the
    // sleep timer has run down
    bool glassOn_ = false, glassRainKey_ = true, glassAwake_ = false;
    float glassWeather_ = 0, glassIntensity_ = 0;
    void setGlassAwake(bool awake, const char* why);
    WiperMode glassMode_ = WiperMode::Auto;
    GlassWiperSetup glassSetup_;                // our own wiper's blades, [Test] OwnWiper* (readGlassSettings)
    float glassStroke_ = 0, glassPause_ = 0;    // our own wiper: seconds per stroke (one way), rest between wipes (readGlassSettings)
    std::wstring glassWiperUnknown_;            // a [Glass] Wiper value that is not one, once logged (readGlassSettings)
    std::wstring glassWiperImagesKey_;          // [Glass] WiperImages as last read (readGlassSettings)
    void applyGlassWiperImagesKey();
    // [Test] GlassDump is on: the water's random numbers start from kGlassTestSeed (the same rain in every run)
    bool glassTestRain_ = false;
    uint64_t glassSeed() const;
    // The glass clock and the blade's position (glasswater.h). glassGap_: the picture was hidden since the last
    // frame the glass was drawn in (render() does not run while it is, so the frame numbers stay consecutive
    // across it); glassContinuous_: this frame follows a frame that drew the glass, with nothing between
    // (updateGlass) - only then is "the frame before" what was shown before. glassClockLogged_: the glass clock
    // at the last takeGlassClockMoved().
    GlassBlade glassBlade_{glassRainParams()};
    bool glassGap_ = true, glassContinuous_ = false;
    double glassClockLogged_ = 0;
    float glassAngle_ = 0, glassMoved_ = 0;
    // the scenario the glass is of (UeLink::scenarioSerial): another one starts it anew (newScenarioGlass)
    uint32_t glassScnSerial_ = 0;
    void newScenarioGlass();

    // Our own blades from their window (kGlassOwnWiperWindow) and the [Test] keys, in the default view's pixels
    // (the glass pixels: fixed to the panel as the water map is).
    struct GlassGeo {
        float vl, vt, vr, vb;                    // the window, glass pixels
        GlassWiperGeo wiper;                     // the blades (glasswater.h)
    };
    GlassGeo glassGeometry() const;
    // The vehicle's drawn wiper (setGlassWiperImages, glassparts.h). glassTexImage_: the wiper image of each
    // texture loaded from a file that was looked at (by its mirror's id, taken out when the texture goes; -1:
    // none), so a texture's file is compared once. glassPartDraws_: this frame's draws of wiper parts, posed in the
    // panel by the frame's reference (collectGlassDraws, before the glass pass; empty without a reference).
    std::vector<GlassWiperImage> glassWiperImages_;
    std::unordered_map<uint64_t, int32_t> glassTexImage_;
    GlassParts glassParts_{glassRainParams()};
    std::vector<GlassPartDraw> glassPartDraws_;
    // The part textures (glassPartTexture): one per texture object of a wiper image since the set-up, numbered in
    // the order first seen - the number is the parts' identity and the stamps' texture. Per part texture its alpha
    // as read when ensureTexture copied it to the card (a block-compressed one decoded as the card does,
    // glassBlockAlpha; empty: not read yet), the key of those bytes (GlassWipeTexture::key; 0: none), and the image
    // pooled for the push - one source for the map's update and the push. The textures copied before the images
    // were known are copied once more (setGlassWiperImages). glassPartTexOf_: a mirror's id to its number.
    std::vector<GlassPartAlpha> glassPartAlpha_;
    std::vector<uint64_t> glassPartKey_;
    std::vector<GlassPartImage> glassPartImages_;
    std::unordered_map<uint64_t, uint32_t> glassPartTexOf_;
    uint64_t glassPartKeys_ = 0;  // the last key given (keys are never given twice in a run)
    uint32_t glassPartTexture(const MirrorRes& m);
    void readGlassPartAlpha(const MirrorRes& m, D3DFORMAT format, UINT width, UINT height, const uint8_t* bits, INT pitch);
    // draws of wiper images that are not a part: told once per wiper image and set-up (BVE draws the same panel
    // every frame, so a second line of one image would repeat the first)
    std::vector<bool> glassPartWarned_;
    int32_t glassImageOf(const MirrorRes& m);
    // This frame's reference draws (the cab panel's draws, after the 3D scene from `from` on), and its wiper parts
    // when the glass is drawn in it (drawn: glassOn_).
    void collectGlassDraws(const FrameRecord& rec, size_t from, bool drawn);
    // A draw of a wiper image as a quad: its four corners around it (local, as drawn) and their texture coordinates.
    bool glassPartOf(const FrameRecord& rec, size_t i, float corner[4][3], float u[4], float v[4], const char*& why);
    // A draw's vertices (readDrawVertices): the vertex numbers in the order drawn, and the bytes of the vertices
    // base .. (vb; own: a copy read from a managed buffer). at: the k-th vertex drawn (nullptr: outside).
    struct DrawVertices {
        std::vector<uint32_t> order;
        std::vector<uint8_t> own;
        const uint8_t* vb = nullptr;
        size_t bytes = 0;
        uint32_t base = 0;
        const uint8_t* at(size_t k, uint32_t stride) const {
            const size_t o = (size_t)(order[k] - base) * stride;
            return order[k] >= base && o + stride <= bytes ? vb + o : nullptr;
        }
    };
    bool readDrawVertices(const FrameRecord& rec, size_t i, DrawVertices& dv, const char*& why);
    // A draw's transform as glassparts.h takes it (its world matrix, its pass's view x projection and viewport).
    GlassDrawTransform glassDrawTransform(const FrameRecord& rec, size_t i) const;
    // The panel's place (glassparts.h; setGlassPanel). glassPanel_: what the device found in the panel file;
    // glassRefOf_: the reference image of each texture loaded from a file that was looked at (by its mirror's id,
    // taken out when the texture goes; -1: none).
    GlassPanelSetup glassPanel_;
    std::unordered_map<uint64_t, int32_t> glassRefOf_;
    int32_t glassRefImageOf(const MirrorRes& m);
    // This frame's reference draws (collectGlassDraws): per reference image drawn exactly once in the frame its
    // command; the frame's reference (glassRefNow_: there is one), its command and image, and the view it gives.
    struct GlassRefDraw {
        int32_t image;
        size_t cmd;
    };
    std::vector<GlassRefDraw> glassRefDraws_;
    bool glassRefNow_ = false;
    GlassReference glassRef_;
    int32_t glassRefImage_ = -1;  // its image (glassPanel_.images)
    // The self-check (glassparts.h: glassReferencesDisagree): at the first frame of a load that has two reference
    // draws or more, then once per [glass] line (config().statsIntervalSec), so that each line carries a check of its
    // own. Since the last [glass] line: the frames checked, the pair nearest to (or furthest past) its bound and that
    // bound (screen pixels), the pairs not compared (drawn in another pass); one past its bound is told once a load.
    int glassRefChecks_ = 0;
    double glassRefCheckAt_ = 0;
    bool glassRefWarned_ = false;
    void checkGlassReferences(const FrameRecord& rec);
    // Where the panel lies on the screen (glassparts.h: GlassPanelTrack), fed with every frame whose panel draws are
    // looked at; glassHDrawn_: the H the last frame that drew the glass used (its toPrevious); glassSpaceNew_: this
    // frame made the map's place anew (updateGlassSpace).
    GlassPanelTrack glassTrack_;
    GlassMat3 glassHDrawn_;
    bool glassSpaceNew_ = false;
    bool glassRefSeen_ = false;  // a frame of this load had a reference (the log's words for frames without one)
    // Changes of the panel's place logged this load: a limit of ours - a lamp that blinks as the only reference
    // changes it every blink; three changes there and back show the pattern, [glass] ref= counts the frames after.
    int glassRefStateLines_ = 0;
    static constexpr int kGlassRefStateLines = 6;
    // frames with the vehicle's wiper drawn but no reference, told once a load each: before any reference (nothing
    // is wiped) and after one (gaps)
    bool glassNoRefWarned_[2] = {};
    bool glassBentWarned_ = false;  // a bent path told this load (GlassPartsFrame::bent)
    // the map's count of stamps that wiped nothing as last read (GlassGpu::wipesDropped: since the object was made),
    // such stamps told this load, and a pass without water because the map's place was of another width told
    // (glassPassFits; once for as long as it lasts)
    uint64_t glassWipesDroppedSeen_ = 0;
    bool glassUnwipedWarned_ = false, glassUnfitWarned_ = false;
    // the map's place on the panel (glassparts.h: glassMapPlace - the glass pixels of our blades and the update and
    // pass constants read it, and its texels are the water textures' size: makeRain) and the fixed panel -> map
    // transform it gives (glassPanelToMap) of this load and screen, for the parts (double, with the map's texels) and
    // for the GPU half (float: the pass constants and the dump), made for a screen glassSpaceW_ x glassSpaceH_ and the
    // panel set up as glassPanelSerial_ counts (glassSpacePanel_); another is a gap for the parts and the view
    // (updateGlassSpace: true when it was made anew)
    GlassMapPlace glassMapPlace_;
    GlassMapSpace glassSpace_;
    float glassPanelToMap_[2][3] = {};
    UINT glassSpaceW_ = 0, glassSpaceH_ = 0;
    uint32_t glassSpacePanel_ = 0, glassPanelSerial_ = 0;
    bool updateGlassSpace();
    // the map's place is made for this screen and this load's panel (else the next updateGlassSpace makes it)
    bool glassSpaceCurrent() const { return glassSpaceW_ == width_ && glassSpaceH_ == height_ && glassSpacePanel_ == glassPanelSerial_; }
    GlassPanelPlace glassPanelPlace() const;  // the panel's (placed), else the screen's: Resolution = width, Center = its middle
    // this frame's view (glassview.h), set by updateGlass before the glass pass reads it
    GlassView glassView_{};
    // An update's textures and stamps: the part textures the stamps name, in a list of their own, the stamps
    // renumbered into it. images: the part texture of each texture of the list.
    void glassWipeList(const std::vector<GlassWipeStamp>& stamps, std::vector<GlassWipeStamp>& wipes, std::vector<GlassWipeTexture>& textures,
                       std::vector<uint32_t>& images);
    std::vector<GlassWipeStamp> glassWipes_;
    std::vector<GlassWipeTexture> glassWipeTex_;
    std::vector<uint32_t> glassWipeTexImage_;
    // The water on the glass (docs/GLASS_RAIN_DESIGN.md): the CPU half (rain_); the half on the card is
    // glassGpu_'s.
    void makeRain();  // (also brings the textures to a new place's size: updateGlassSpace calls it)
    void updateRain(const GlassGeo& g);
    void restartRain();
    void rainFailed(const char* what);
    bool rainFailLogged_ = false;
    void copyGlassDump(UINT bb, uint32_t& bbState, ID3D12Resource* picture, uint32_t& pictureState, ID3D12Resource* depth, uint32_t& depthState);
    void dumpGlass(const uint8_t* data, int planes);
    std::unique_ptr<GlassRain> rain_;
    uint64_t rainUpdates_ = 0;                   // updates since the water was cleared
    // for the test dump: totals since the water was cleared (stamps, drops started, ended, over the edge,
    // pushed, pushed without a place), and the constants of the last glass pass (GlassCB) and of the last
    // update (RainCB) as the shaders were given them
    uint64_t rainTotals_[6] = {};
    GlassCB glassCbLast_{};
    RainCB rainCbLast_{};
    // the application's depth, where it is shared (UeLink: GlassRain or frame generation): the slots of the views of its
    // textures (UINT32_MAX: not got yet - initGlass, glassDepthSlots) and whether the views are made, for which
    // generation of the textures
    uint32_t glassDepthSrv_[blf::kImageCount];
    bool glassDepthSlots();
    bool glassDepthViews_ = false, glassDepthLogged_ = false;
    uint32_t glassDepthGeneration_ = 0;
    // the vertical field of view of BVE's 3D scene (rad), last seen: read by the [glass] line (fov=) and the test
    // dump (glass-dump.py prints it) - what the panel's zoom follows, for whoever reads the log
    float glassFovY_ = 0;
    GlassStats glassStats_;
    // test dump only (glassDumpNext): what is read back with the frame - the map, the application's picture, the
    // target after the glass pass (before our blades), the application's depth as the pass read it - where each
    // lies in the buffer, and which of them this frame copied (kDumpMap: the map; kDumpPictures: the two
    // pictures; kDumpDepth: the depth; kDumpKeep: the last update's wipe mask). The wiping as it stood when copied:
    // the last update's stamps, the parts shown (their texture renumbered into the dump's list), and that list's
    // textures, copied after the planes (width 0: not there - released since)
    static constexpr int kGlassDumpPlanes = 5;
    enum : int { kDumpMap = 1, kDumpPictures = 2, kDumpDepth = 4, kDumpKeep = 8 };
    ComPtr<ID3D12Resource> glassDumpRb_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT glassDumpFp_[kGlassDumpPlanes]{};
    int glassDumpPlanes_ = 0;
    std::vector<GlassWipeStamp> glassDumpWipes_, glassDumpPending_;  // the last update's stamps, those made since
    std::vector<GlassWipePartShown> glassDumpParts_;
    std::vector<GlassPartAlpha> glassDumpAlpha_;  // the images the dump's stamps and parts index: the alpha the wiping reads

    // Frame generation ([Render] FrameGen / FrameGenType, docs/FRAMEGEN.md): NVIDIA DLSS (Streamline) or
    // AMD FSR. Null while it is off: then neither backend's DLLs are loaded and none of the members
    // below is used.
    std::unique_ptr<FrameGen> fg_;
    bool fgReady_ = false;             // pipelines and textures made: inputs can be given
    bool fgActive() const { return fgReady_ && fg_ && fg_->enabled(); }  // ... and not switched off since
    bool initFrameGen();
    bool createFgTargets();
    void fgCaptureHudless(UINT bb, uint32_t& bbState);
    bool fgInputs(FrameCtx& f, UINT bb, uint32_t& bbState, uint32_t ueIndex, uint32_t ueSeq, FrameGen::Inputs& in);
    ComPtr<ID3D12RootSignature> rootSigFg_;
    ComPtr<ID3D12PipelineState> psoFgMotion_, psoFgUi_;
    ComPtr<ID3D12DescriptorHeap> fgRtvHeap_;   // slots: kFgRtv...
    enum : UINT { kFgRtvMotion = 0, kFgRtvDepth = 1 /* written together with the motion vectors */, kFgRtvUi = 2, kFgRtvCount };
    D3D12_CPU_DESCRIPTOR_HANDLE fgRtvCpu(UINT slot) const { return {fgRtvHeap_->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)slot * rtvSize_}; }
    ComPtr<ID3D12Resource> fgMvec_, fgDepth_, fgHudless_, fgUi_, fgFinal_;
    uint32_t fgMvecState_ = 0, fgDepthState_ = 0, fgHudlessState_ = 0, fgUiState_ = 0, fgFinalState_ = 0;
    uint32_t fgSrvDepth_[blf::kImageCount] = {}, fgSrvMotion_[blf::kImageCount] = {}, fgSrvHudless_ = 0, fgSrvFinal_ = 0, fgSrvGeneration_ = 0;
    bool fgHudlessDone_ = false;       // this frame's picture before the cab panel is copied
    bool fgPrevValid_ = false;         // the camera of the picture shown last
    double fgPrevVP_[16] = {}, fgPrevCamPos_[3] = {};
    double fgPrevView_[16] = {}, fgPrevProj_[16] = {};
    uint32_t fgPrevTrackResets_ = 0;
    uint32_t fgPrevSeq_ = 0;           // its BVE frame (the object motion is scaled by frame distances)
    ComPtr<ID3D12Resource> fgHudlessPrev_, fgDumpRb_;  // test dump only (fgKeepPrev)
    uint32_t fgHudlessPrevState_ = 0;
    // Test dump only: the motion vectors as kFgShader's PSMotion left them, before the glass's passes wrote into
    // them (copyMvecBefore). Made on the first frame that dumps, so never without [Test] FgDump.
    ComPtr<ID3D12Resource> fgMvecBefore_;
    uint32_t fgMvecBeforeState_ = 0;
    bool fgDumpMv_ = false;           // this frame dumps: fgInputs keeps the vectors before the glass's passes
    bool fgMvecBeforeMade_ = false;   // ... and did
    void copyMvecBefore();
    struct FgDumpInfo { float objectTimes; uint32_t reset, seq, prevSeq, motionFromSeq; } fgDumpInfo_{};  // of the last fgInputs
    uint32_t fgObjOnce_ = 0, fgObjScaled_ = 0, fgObjNone_ = 0;  // pictures since the last "fg: object motion" log line
    double fgObjLogAt_ = 0;

    // [Render] FrameGenFps: the rate frame generation really shows ("<shown> 50 fps (DLSS 2x)" / "(FSR 2x)", the
    // first word in Japanese), drawn above BVE's own frame-rate line. Drawn after the cab panel and
    // the 2D, so frame generation sees it as part of the UI layer and lays it sharp over the generated
    // frames. The text is drawn with GDI into a small texture only when it changes.
    bool initFpsLabel();
    void drawFpsLabel(FrameCtx& f, D3D12_CPU_DESCRIPTOR_HANDLE rtv);
    bool rasterizeLabel(const std::wstring& text);
    void releaseLabelGdi();
    bool labelOk_ = false;
    bool labelTried_ = false;           // initFpsLabel was called (at the start or when switched on later)
    ComPtr<ID3D12RootSignature> rootSigLabel_;
    ComPtr<ID3D12PipelineState> psoLabel_;
    ComPtr<ID3D12Resource> labelTex_;
    uint32_t labelState_ = 0, labelSrv_ = UINT32_MAX;
    UINT labelW_ = 0, labelH_ = 0;      // the part of the texture in use (the strip)
    std::wstring labelText_;              // what labelPixels_ shows
    bool labelUpload_ = false;            // labelPixels_ not yet in the texture
    std::vector<uint32_t> labelPixels_;   // labelW_ x labelH_, premultiplied BGRA
    HDC labelDc_ = nullptr;
    HBITMAP labelBmp_ = nullptr, labelOldBmp_ = nullptr;
    HFONT labelFont_ = nullptr, labelOldFont_ = nullptr;
    uint32_t* labelBits_ = nullptr;
};

}  // namespace bl
