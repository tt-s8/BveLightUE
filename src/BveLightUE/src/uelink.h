// Live link to the Unreal Engine application (docs/U1_DESIGN.md, phase U1-2).
// BVE side: starts the application, sends it meshes / textures / materials once and the
// placement of every object each frame, and receives finished images through shared textures.
#pragma once
#include "blformat.h"
#include "lampcorpus.h"
#include "recorder.h"
#include "scenario.h"

#include <d3d12.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <atomic>
#include <vector>

namespace bl {

// The heading window has nothing to ask any more ([Sun] AskHeading turned off): uelink_sun.cpp
void withdrawHeadingAsk();

class UeLink {
public:
    UeLink() = default;
    ~UeLink();
    UeLink(const UeLink&) = delete;
    UeLink& operator=(const UeLink&) = delete;

    // Creates the shared objects and starts the application. false = the link is not available.
    bool start(ID3D12Device* device, IDirect3DDevice9* d3d9, UINT width, UINT height);
    void resize(UINT width, UINT height);
    // The application process is alive.
    bool running();
    // Once a frame (BVE's thread): confines the application to a few cores while BVE's frames are long
    // ([UE] Cores, docs/OPEN_ISSUES.md "速度"). frameMs = BVE's frame; paceMisses = the renderer's running
    // count of repeated + left-out pictures of the application.
    void paceCores(double frameMs, uint32_t paceMisses);

    // Sends what is new and the frame. The 3D scene is cmds [begin, end); perspective draws
    // before `begin` are the sky.
    void submit(const FrameRecord& rec, const std::vector<VertexLayout>& layouts, size_t begin, size_t end);
    double lastFinishMs = 0;  // the second half of the last frame's preparation (finishFrame; on its own thread unless [UE] SubmitThread=0)

    // Newest finished image of the current size, or nullptr while there is none.
    ID3D12Resource* latestImage(uint32_t* index, uint32_t* frameSeq);
    ID3D12Resource* image(uint32_t i) const { return images_[i]; }
    // Frame generation ([Render] FrameGen, docs/FRAMEGEN.md) and the rain on the glass: the scene depth of image i
    // (R32_FLOAT, Unreal's reversed Z; null unless BVE started with frame generation or [Glass] GlassRain is on)
    // and the camera it was made with.
    ID3D12Resource* depthImage(uint32_t i) const { return depthImages_[i]; }
    // The object motion of image i (R16G16_FLOAT, blf::ImageCamera::motionFromSeq): null unless BVE started with
    // frame generation.
    ID3D12Resource* motionImage(uint32_t i) const { return motionImages_[i]; }
    // [Glass] GlassRain can be switched while BVE runs, and with it whether the depth is shared: true when the
    // shared textures are not what the settings ask for now. The caller then lets the graphics card finish with
    // them (Renderer::waitIdle) and calls remakeImages(), which makes them anew, with or without the depth.
    bool depthSettingChanged() const;
    void remakeImages();
    // The cab panel for the headset (VR display, docs/VR.md): panel pictures this side draws into
    // shared textures for the application. panelWanted: they were made (VR mode); the renderer then
    // draws the panel apart every frame into panelImage(index) and, once its commands are submitted,
    // signals panelFence() on its queue and announces the picture with announcePanel().
    bool panelWanted() const { return panelWanted_; }
    ID3D12Resource* panelImage(uint32_t i) const { return panelImages_[i]; }
    // The panel pictures' size and its ratio to the BVE window's (docs/VR.md, -BlVrPanelScale=):
    // the renderer draws the panel apart scaled by panelScale() into panelWidth() x panelHeight().
    uint32_t panelWidth() const { return panelWidth_; }
    uint32_t panelHeight() const { return panelHeight_; }
    float panelScale() const { return panelScale_; }
    ID3D12Fence* panelFence() const { return panelFence_; }
    // The next panel fence value (the renderer signals it after the panel's commands).
    uint64_t nextPanelFenceValue() { return ++panelFenceValue_; }
    void announcePanel(uint32_t index, uint32_t frameSeq, uint64_t fenceValue);
    // The camera of image `index` if it belongs to BVE frame `frameSeq` and its depth is there.
    bool imageCamera(uint32_t index, uint32_t frameSeq, blf::ImageCamera* out) const;
    uint32_t cameraSeq(uint32_t index) const { return ctrl_ && index < blf::kImageCount ? ctrl_->cams[index].frameSeq : 0; }  // (log)
    uint32_t generation() const { return generation_; }
    uint32_t frameSeq() const { return seq_; }
    // The scenario in use (ensureScenario) and the number of scenario loads seen so far (0: none yet).
    const ScenarioInfo& scenario() const { return scn_; }
    uint32_t scenarioSerial() const { return scnSerial_; }
    double budgetEnd_ = 0;        // new meshes and textures are prepared only until then in this frame (0 = no limit)
    // ... and none at all while the application is behind with reading what was sent (backlogged_)
    bool overBudget() const { return backlogged_ || (budgetEnd_ > 0 && nowSec() > budgetEnd_); }
    uint32_t deferredThisFrame = 0;  // draws left for a later frame because of that
    uint32_t liftedTris = 0;         // triangles moved off a face they lay on (since the start)
    uint32_t shownSeq_ = 0;  // frame of the picture latestImage() handed out last

    // statistics
    uint32_t trackInliers = 0, trackCandidates = 0, trackResets = 0;  // fixed objects the camera was taken from: at the middle value / asked
    char trackKind = '-';       // the candidate taken for the camera of the last frame (uetrack.cpp: 1 constant speed, 2 standing, 3 map, 4 last frame, = unchanged)
    uint32_t trackScore = 0, trackSample = 0;  // ... and how many of the draws asked it put onto the map
    double trackErrPos = 0, trackErrRot = 0;   // largest distance of a fixed object from where the map has it, since the last reset
    uint32_t trackMoved = 0, trackRested = 0;  // objects that began to move / came to rest, since the last reset
    uint32_t mapNew = 0;      // instances of the last frame that were not known yet (moving or newly visible)
    size_t mapSize = 0;
    uint64_t sentBytes = 0;
    uint32_t sentMeshes = 0, sentTextures = 0, sentMaterials = 0;
    uint32_t lastInstances = 0;
    uint32_t dynamicCount = 0;  // instances of the last frame sent as moving objects
    uint32_t lightCount = 0;    // lights of the route sent with the last frame
    // largest camera change between two frames since last reset ([stats] camStep=rot/pos): rotation (an element
    // of the view matrix, about radians) and how far the camera moved (metres)
    double jitterRot = 0, jitterPos = 0;
    uint32_t sheared = 0;       // instances of the last frame drawn with a deformed copy of their mesh
    uint32_t sentVariants = 0;  // deformed copies made so far
    double lastSubmitMs = 0;
    size_t pendingBytes() const { return pendingBytes_; }
    // records in the shared ring the application has not read yet
    uint64_t ringBytes() const { return ctrl_ ? ctrl_->resWrite - ctrl_->resRead : 0; }
    // What the title bar says about the application while its picture is not shown (title.cpp updateTitle).
    // Off: [UE] Enabled = 0 while BVE runs. Starting: started (or about to be started again), not showing a
    // picture yet. Unlinked*: alive but not linked to BVE for kLinkWarnSec (uelink.cpp) - with a dialog of its
    // processes open, or one asking for the Visual C++ runtime. Stopped: given up until a setting changes.
    // WrongAdapter: given up until BVE is started again - the application could not run on the graphics adapter of
    // the shared pictures ([Render] Adapter is read when BVE starts, so no setting changed meanwhile can help).
    enum class Status { Off, Starting, Unlinked, UnlinkedDialog, UnlinkedVcRuntime, Stopped, VersionMismatch, WrongAdapter };
    Status status() const;
    float ueFrameMs() const { return ctrl_ ? ctrl_->ueFrameMs : 0; }
    // how much of the sky the camera's place is open to, as the application measured it (1 while it is not running)
    float skyOpen() const { return ctrl_ && ctrl_->ueState ? ctrl_->skyOpen : 1.0f; }
    // head light of the own train (blf::HeadlightState), switched by the player; sent with every frame
    uint32_t headlight = blf::HEADLIGHT_LOW;

private:
    struct MeshKey {
        uint64_t vbId, ibId;
        uint32_t vbVer, ibVer, vbOffset, stride, start, count;
        int32_t baseVertex;
        uint16_t layout;
        uint8_t topology, geo;
        bool operator==(const MeshKey& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    struct MatKey {
        uint64_t texId;
        float diffuse[4];
        float emissive[3];
        uint8_t lighting, blend, zwrite, cull, addrU, addrV, dstBlend, alphaTest;
        uint8_t glow;  // 1: the texture is a lamp's face, 2: a lamp is painted into it (found later than the first draw)
        // What a material rule of the scenario makes of it (scenario.h, MaterialRule) is part of what the material
        // is: another scenario's rule for the same texture gives another material, not the one made before.
        uint8_t ruled;         // a rule applies
        int8_t ruleShadow;     // its `shadow`
        uint8_t pad2;
        float ruleBrightness;  // its `brightness` (0 without a rule)
        float ruleEmissive;    // its `emissive`
        bool operator==(const MatKey& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    template <typename K>
    struct BytesHash {
        size_t operator()(const K& k) const {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
            uint64_t h = 1469598103934665603ull;
            for (size_t i = 0; i < sizeof(K); ++i) h = (h ^ p[i]) * 1099511628211ull;
            return (size_t)h;
        }
    };
    // The detection of lamps by their looks is lamps.h / lamps.cpp (plain functions over plain data, also
    // compiled into test/lampreplay.cpp); its types under the names they had here.
    using TexCell = lamps::TexCell;
    using TexSpot = lamps::TexSpot;
    // A number of bytes counted in a total for as long as it is held: reset() takes it out again, and so does its
    // end - so a texture job that goes (done, dropped, or all of them cleared) can never leave its bytes in the
    // total. Moving it moves the bytes and does not touch the total. Only BVE's thread may set, reset or end one
    // that holds bytes (the total is not atomic): a worker only moves it from its job into its result.
    class Counted {
    public:
        Counted() = default;
        Counted(const Counted&) = delete;
        Counted& operator=(const Counted&) = delete;
        Counted(Counted&& o) noexcept : total_(o.total_), bytes_(o.bytes_) { o.total_ = nullptr, o.bytes_ = 0; }
        Counted& operator=(Counted&& o) noexcept {
            if (this != &o) {
                reset();
                total_ = o.total_, bytes_ = o.bytes_;
                o.total_ = nullptr, o.bytes_ = 0;
            }
            return *this;
        }
        ~Counted() { reset(); }
        void set(uint64_t& total, uint64_t bytes) {
            reset();
            total_ = &total, bytes_ = bytes;
            total += bytes;
        }
        void reset() {
            if (total_) {
                if (*total_ < bytes_) underflow(*total_, bytes_);  // a bug: the total is left at 0
                *total_ -= *total_ < bytes_ ? *total_ : bytes_;
            }
            total_ = nullptr, bytes_ = 0;
        }

    private:
        static void underflow(uint64_t total, uint64_t bytes);  // logged once (uelink.cpp)
        uint64_t* total_ = nullptr;
        uint64_t bytes_ = 0;
    };
    // (the texture's looks - grid, gw, gh, looksDropped, spots - are lamps::TexLooks)
    struct TexState : lamps::TexLooks {
        uint32_t version = 0;
        uint32_t alphaClass = blf::ALPHA_OPAQUE;
        bool ok = false;
        bool pending = false;   // a worker thread is preparing it
        lamps::TexPicture pic;  // [Test] LampDump: its reduced picture and file name, for the corpus (empty otherwise)
        // giving back (releaseUnused): materials on the other side that use it, the frame it was last
        // drawn in (through one of them), and the size of what was sent
        uint32_t refs = 0;
        uint32_t lastUse = 0;
        uint32_t bytes = 0;
    };
    struct TexJob {
        uint64_t id = 0;
        uint32_t version = 0, w = 0, h = 0;
        int kind = -1;          // 0: `top` holds the pixels; 21 / 22: A8R8G8B8 / X8R8G8B8 in `raw`; 1 / 3 / 5: DXT1 / 3 / 5 in `raw`
        int pitch = 0;
        std::vector<uint8_t> raw;
        std::vector<uint32_t> top;
        std::string file;       // [Test] LampDump: the texture's file (texture(), BVE's thread)
        // the size of the record it makes, counted in texPreparing_ (noteBacklog) from its start until its result
        // is taken (drainTextures) or dropped - every job, also one of a content that changed again meanwhile:
        // each holds its own copy of the texels
        Counted bytes;
    };
    struct TexDone : lamps::TexLooks {
        uint64_t id = 0;
        uint32_t version = 0, alphaClass = 0;
        bool ok = false;
        std::vector<uint8_t> rec;
        lamps::TexPicture pic;  // [Test] LampDump
        Counted bytes;          // its job's (texWorker moves it here)
    };
    std::vector<std::thread> texWorkers_;
    // The second half of submit() on a thread of its own (finishFrame). One frame at a time: submit()
    // hands it over and the next submit() - and whatever else changes what it works on - waits for it.
    struct FinishJob {
        blf::Frame fr;
        bool haveMain = false, prof = false;
        uint32_t seq = 0, headlight = 0;
        double tBegin = 0;  // FrameRecord: when BVE began the frame
    } fin_{};
    std::thread finishThread_;
    std::mutex finishMx_;
    std::condition_variable finishCv_;
    bool finishBusy_ = false, finishQuit_ = false;
    int finishMode_ = 1;     // [UE] SubmitThread (readSettings, at the start)
    double skyWaitMs_ = 0;  // this frame: waited for the sky's textures (texture(sync))
public:
    int slowLogBudget_ = 200;  // "ue slow:" lines left
private:
    void finishFrame();
    void finishWorker();
    void waitFinish();
    std::mutex texMx_;
    std::condition_variable texCv_;
    std::deque<TexJob> texJobs_;
    std::deque<TexDone> texDone_;
    bool texQuit_ = false;
    static void prepareTexture(TexJob& job, TexDone& done);
    void texWorker();
    void drainTextures();

    using MeshData = lamps::MeshData;
    struct VariantKey {
        uint32_t mesh;
        int32_t l[6];
        bool operator==(const VariantKey& o) const { return memcmp(this, &o, sizeof o) == 0; }
    };
    // The keys are hashed and compared as bytes (and copies of them erase map entries): no padding
    // may be in them. Adding a field means checking these sizes again.
    static_assert(sizeof(MeshKey) == 48, "MeshKey: no padding");
    static_assert(sizeof(MatKey) == 56, "MatKey: no padding");
    static_assert(sizeof(VariantKey) == 28, "VariantKey: no padding");
    void sendMesh(uint32_t id, const MeshData& md);
    uint32_t shearVariant(uint32_t mesh, float* w);
    std::unordered_map<uint32_t, MeshData> meshData_;  // what was sent, to make deformed copies from
    std::unordered_map<VariantKey, uint32_t, BytesHash<VariantKey>> variants_;
    // a deformed copy -> the mesh it was made from and its shear (L of shearVariant: a, b, c, d, e, f):
    // the lights belong to the original mesh and go through the same deformation
    struct VariantOf {
        uint32_t base;
        float l[6];
    };
    std::unordered_map<uint32_t, VariantOf> variantOf_;
    uint32_t variantsThisFrame_ = 0;
    uint32_t arenaMeshesThisFrame_ = 0, arenaMeshes_ = 0;

    bool createImages(UINT width, UINT height);
    bool launch();
    void queueRecord(uint32_t type, const std::vector<uint8_t>& payload);
    void flushPending();
    // ---- holding back while the application is behind with reading (back-pressure). What waits for room in
    // the ring (pending_) and the textures being prepared for it (texPreparing_) are held under a high mark:
    // above it overBudget() is true - no new mesh, texture or material is made and nothing given back is sent
    // again - until they are down to the low mark. Nothing is dropped: a draw whose parts are not made waits
    // for a later frame, as one put off by the frame's time budget does, and what is made once there is room
    // is what is drawn then. noteBacklog: after every change of the two (it logs the changes of the state).
    // The marks: well above the largest backlog of a normal linked run (139 MB for 2 s at a scenario load of a heavy
    // route, logs of 2026-12-10), so that the first picture is not held back; and at the low mark the ring
    // (kResBytes) is still full, so the application never runs dry while this side waits. [Test] UeBacklogMB
    // lowers them (readSettings).
    static constexpr uint64_t kBacklogHighBytes = 256ull << 20;
    static constexpr uint64_t kBacklogLowBytes = 128ull << 20;
    void noteBacklog();
    bool backlogged_ = false;
    uint64_t texPreparing_ = 0;  // the jobs' bytes (TexJob::bytes); ~UeLink empties texJobs_ / texDone_ while it lives
    uint64_t backlogHigh_ = kBacklogHighBytes, backlogLow_ = kBacklogLowBytes;
    double backlogSince_ = 0;
    uint32_t asSentDraws_ = 0;  // draws of this backlog that went on with an older content of their texture (materialId)
    int backlogLogLeft_ = 40;                     // log lines left for it
    const std::vector<uint8_t>* readBuffer(IDirect3DResource9* r, bool index);
    // *final: the answer is the one remembered for this key for good (not put off, not given up for this frame)
    uint32_t meshId(const FrameRecord& rec, const Cmd& c, const PipeKey& pk, const VertexLayout& layout, bool* final = nullptr);
    uint32_t materialId(const Cmd& c, const PipeKey& pk, const PassConstants& pc, const DrawConstants& dc, const SamplerKey* sk);
    TexState& texture(IDirect3DBaseTexture9* t, const MirrorRes& m, bool sync);
    bool sentTexture(const MirrorRes& m) const;

    ID3D12Device* dev_ = nullptr;
    IDirect3DDevice9* d3d9_ = nullptr;
    HANDLE ctrlMap_ = nullptr, resMap_ = nullptr, frameMap_ = nullptr;
    HANDLE frameEvent_ = nullptr;  // set when a frame is published (FBveLink::WaitForFrame sleeps on it)
    blf::Control* ctrl_ = nullptr;
    uint8_t* res_ = nullptr;
    uint8_t* frames_ = nullptr;
    uint64_t resCapacity_ = 0;
    uint32_t frameSlotBytes_ = 0;

    ID3D12Fence* fence_ = nullptr;
    HANDLE fenceHandle_ = nullptr;
    ID3D12Resource* images_[blf::kImageCount] = {};
    HANDLE imageHandles_[blf::kImageCount] = {};
    ID3D12Resource* depthImages_[blf::kImageCount] = {};
    HANDLE depthHandles_[blf::kImageCount] = {};
    ID3D12Resource* motionImages_[blf::kImageCount] = {};  // only with motionWanted_
    HANDLE motionHandles_[blf::kImageCount] = {};
    bool motionWanted_ = false;  // [Render] FrameGen was not off as BVE started
    bool depthWanted_ = false;   // what the shared textures were made with: wantsDepth() then
    bool wantsDepth() const;     // motionWanted_, or [Glass] GlassRain is on now
    // the cab panel for the headset (docs/VR.md): made with the images while VR mode is on
    ID3D12Resource* panelImages_[blf::kImageCount] = {};
    HANDLE panelHandles_[blf::kImageCount] = {};
    ID3D12Fence* panelFence_ = nullptr;
    HANDLE panelFenceHandle_ = nullptr;
    uint64_t panelFenceValue_ = 0;  // the last value signalled (the renderer's queue)
    bool panelWanted_ = false;      // what the shared textures were made with: VR mode then
    uint32_t panelWidth_ = 0, panelHeight_ = 0;  // the panel textures' size (createImages)
    float panelScale_ = 1;          // that size against the BVE window's (the renderer's scale)
    uint32_t generation_ = 0;

    HANDLE process_ = nullptr, job_ = nullptr;
    bool started_ = false;

    // ---- cores of the application (paceCores)
    void applyCores(bool confine, const char* why);
    bool setJobAffinity(DWORD_PTR mask);
    bool coresConfined_ = false;
    int coresFixed_ = 0;  // while confined: the [UE] Cores it was done for (0: auto)
    DWORD_PTR coresFailMask_ = 0;  // the mask the job did not take (0: the last attempt worked): its failure is logged once
    double coresChangedAt_ = 0, coresHoldUntil_ = 0;
    double coresWinStart_ = 0, coresWinMs_ = 0;
    uint32_t coresWinFrames_ = 0, coresWinMisses_ = 0, coresLastMisses_ = 0;

    // ---- the application's life (running): settings while BVE runs (blformat.h, "Settings while BVE
    // runs"), starting it again when it needs that for a setting or when it has ended by itself, and
    // stopping / starting it for [UE] Enabled. While it is not there, BveLightUE draws the scene itself
    // (the renderer does so whenever running() is false).
    enum class App { Live, Stopping, Waiting, Off, Gone };
    App app_ = App::Live;
    double stopAt_ = 0, relaunchAt_ = 0, launchedAt_ = 0;
    bool restartWanted_ = false;      // Stopping: start it again once it has ended
    bool terminated_ = false;         // Stopping: it did not end by itself and was ended
    // The application, or its pre-launch version file, is of another link version (Gone; cleared at the next start):
    // it is not started (again) and BveLightUE draws the scene itself; the title bar says so (status)
    bool versionMismatch_ = false;
    void refuseVersion(uint32_t appVersion, bool beforeStart);
    // The application's -graphicsadapter= (gpuadapter.h): the place of the shared objects' adapter in the
    // engine's list as this process sees it (-1: not found, the switch is left out), or - once - the number the
    // application answered with when it found itself on another adapter (blformat.h, APP_WRONG_ADAPTER).
    int adapterIndex_ = -1;
    bool adapterAnswerTried_ = false;
    // given up because the application could not run on that adapter (Gone): not started again until BVE is -
    // the adapter of the shared pictures ([Render] Adapter) is chosen when BVE starts, no setting changes it later.
    // Held for the BVE process by the adapter's LUID (uelink.cpp g_wrongAdapterLuid): a UeLink made for a new
    // Direct3D 9 device of BVE on the same adapter starts as given up.
    bool wrongAdapter_ = false;
    bool adapterArgsTold_ = false;  // that [UE] Args' own adapter switches do not count was logged (launch)
    int crashes_ = 0;                // it ended by itself, in a row (reset once it ran linked for a minute)
    uint32_t settingsVersion_ = 0;    // config().settingsVersion last looked at
    uint32_t gaveUpAt_ = 0;           // config().settingsVersion when it was given up (Gone / failed start)
    std::wstring launchPath_, sentArgs_;  // the application now running: its exe; the arguments last handed to it
    uint32_t answeredSeq_ = 0;        // Control::settingsSeq whose answer was dealt with
    // A new start after the first: its picture is used only once it has the scene again (the
    // records are taken in, nothing is put off any more), so no half-built scene is shown.
    bool warm_ = true;
    uint32_t warmFrames_ = 0;
    // Until the application links to BVE (watchLink): FBveLink::Open writes appResult = APP_LINKED, its first
    // frame ueState = 1. One whose process lives but that has not linked kLinkWarnSec after its start (its
    // launcher shows a message box - a missing runtime -, its start is held up) is sent nothing more:
    // running() is false, what was made stays queued for it and BveLightUE draws the scene itself; the log and
    // the title bar say so. Once it links, the scene goes to it again. One that has not linked kLinkGiveUpSec
    // after its start - or after a dialog of it was last seen open - and shows no dialog is ended and not
    // started again until a setting changes. While a dialog of it is open it is never ended: the user may be
    // reading or answering it - but past kLinkGiveUpSec what was queued for it is dropped (the dialog may stay
    // for good), and should it link after that, it is started again with the whole scene (queueDropped_).
    bool watchLink(double now);
    double linkedAt_ = 0;        // when the link was seen (0: not linked since the start)
    bool linkPaused_ = false;    // not linked for kLinkWarnSec: nothing is sent until it links
    double probeAt_ = 0;         // while paused: when its processes and dialogs are looked at next
    double dialogSeenAt_ = 0;    // when a dialog of its processes was last seen open (0: not since the start)
    int dialogKind_ = 0;         // as last looked at: 0 none open, 1 a dialog, 2 one asking for the Visual C++ runtime
    std::wstring dialogText_;    // ... and its text (a change is logged)
    int linkLogLeft_ = 0;        // log lines left about its dialogs for this start
    bool holdTold_ = false;      // the log has said that it is not ended while a dialog is open
    bool queueDropped_ = false;  // ... and what was queued for it was dropped then: a link now starts it again
    // A hung application (review 2026-12-04, uelink B3): its process lives, but no newer picture came for
    // kHungSec of BVE's drawing (latestImage, watchHang). Its picture is no longer used and running() ends
    // it and starts it again, as after a crash (crashes_ counts it: the fourth time in a row it is given up).
    uint32_t newestPicture_ = 0;   // frame number of the newest picture it finished (0: none since its start)
    double stallSec_ = 0;          // BVE's drawing time since then (a pause of BVE does not count)
    double stallCheckAt_ = 0;      // when latestImage last looked
    uint32_t stallFrames_ = 0;     // BVE's frames since then
    uint32_t stallUeFrames_ = 0;   // Control::ueFrames then (the log tells whether its frames went on)
    bool hung_ = false;            // found hung: running() stops it
    bool giveUpAfterStop_ = false; // Stopping: then App::Gone (hung too often in a row), not Off or Waiting
    bool watchHang(uint32_t newest);
    void resetHangWatch();
    void syncSettings();
    bool lookAfterApp();      // running() without the scenario's part: the application's life (see App)
    void followScenario();
    void stopApp(const char* why, bool again);
    bool appGone();
    void closeProcess();
    void relaunch();
    void forgetSent();
    void forgetOtherSide();
    void enterGone();         // given up until a setting changes (App::Gone)
    void enterOff();          // [UE] Enabled = 0 (App::Off)
    void writeArgs(const std::string& args, bool launch);
    // Every setting this side takes: at the start (atStart: also those that act only from a start of
    // BVE) and again after each change of the settings (running). The only place it reads them.
    void readSettings(bool atStart);
    // settings read only at the start (readSettings): they shape what is built or started
    float layerStep_ = 4e-3f;     // [UE] LayerStepTenthMm / 10000: metres a coplanar face is lifted
    static inline int maxMips_ = 0;  // [Test] UeMaxMips: at most this many mip levels sent (0 = all; static: prepareTexture is)
    bool textureThreads_ = true;  // [UE] TextureThreads: textures prepared on threads of their own
    double newPerFrameMs_ = 4;    // [UE] NewPerFrameMs: time a frame may spend on making new things
public:
    uint32_t appStarts = 0;    // starts of the application after the first one (statistics)
private:

    uint32_t seq_ = 0;
    std::deque<std::vector<uint8_t>> pending_;  // complete records (header included) waiting for room in the ring
    size_t pendingBytes_ = 0;
    std::unordered_map<MeshKey, uint32_t, BytesHash<MeshKey>> meshIds_;
    std::unordered_map<MatKey, uint32_t, BytesHash<MatKey>> matIds_;
    std::unordered_map<uint64_t, TexState> textures_;
    std::unordered_map<void*, std::vector<uint8_t>> bufCache_;  // per submit
    uint32_t nextMesh_ = 1, nextMaterial_ = 1;
    std::vector<uint8_t> frameScratch_;

    // ---- camera tracking (docs/TRACKING_REDESIGN.md; uetrack.cpp). BVE keeps the view matrix at identity
    // and moves every object instead: the matrix of object i is W_i(t) = M_i V(t) (M_i: where it stands in
    // the world, V: world -> camera; row vectors). BVE does not say which objects are fixed. The camera of a
    // frame is worked out from the map - every fixed object that is drawn says where the camera must be -
    // and nothing is added up from frame to frame, so neither place nor turn can drift.
    struct Seen {
        uint32_t mesh, material, flags;
        uint32_t tex;  // id of the texture drawn with (0: none): the lit lamp of a signal is told by it
        float w[16];
        uint32_t memo = 0;  // drawMemo_ index + 1 of the draw's remembered resolution (0: none)
    };
    enum : uint8_t { kObjFree = 0, kObjTentative, kObjFixed, kObjMoving };
    struct Obj {
        uint32_t mesh = blf::kNone, material = blf::kNone;
        uint32_t id = 0;         // serial number within the world (never reused in it)
        uint32_t usedFrame = 0;  // trackFrame_ of the draw it was matched with last (one draw an object a frame)
        uint64_t cell = 0;       // its key in grid_ (tentative and fixed ones)
        uint8_t state = kObjFree;  // tentative: entered in the last frame it was drawn in, not confirmed yet
        uint8_t off = 0;         // fixed, tentative: the draws in a row it was found beyond its width (uetrack.cpp, kOffFrames)
        float offPos = 0, offRot = 0;  // ... and the furthest it was off its place and its turn in them
        float vel[3] = {};       // moving: its velocity, metres a second (where to look for it in the next frame)
        float loose = 0;         // its own part of the width it stays fixed within (metres; uetrack.cpp, kLooseMost)
        float looseRot = 0;      // ... and of the turn it stays fixed within (uetrack.cpp, kLooseRotMost)
        float strayed = -1;      // moving, and was a fixed one: the furthest it has been from `home` (-1: not asked any more)
        double home[3] = {};     // ... where it stood
        double seenAt = 0;       // the tracker's time (seconds: when BVE began the frame, finishFrame) of the last draw matched
        double restSince = 0;    // moving: since when it has stayed where `rest` has it; fixed and off > 0: when it was first beyond its width, and `rest` is where it was then
        double M[16] = {};       // where it stands in the world (fixed: never changed)
        double rest[16] = {};
        float m[16] = {};        // ... as sent (fixed: the same bits every frame)
        float raw[16] = {};      // BVE's matrix of the last draw matched
    };
    struct Placed {
        uint32_t obj = UINT32_MAX;  // index into objs_ (UINT32_MAX: the sky - BVE's own matrix goes out)
        bool dynamic = false;
    };
    // Stages A to D: is it still the same world, which camera fits the map best, and the camera from the map.
    void trackFrame(const std::vector<Seen>& cur, double now);
    // Stage E: every draw of the frame gets its object (placed_, in the order of cur).
    void placeFrame(const std::vector<Seen>& cur, double now);
    void strayFrom(Obj& o, const double* C);
    // after a jump, a view change or another scenario (trackFrame); why: for the log. scenarioStart:
    // the world of a scenario just loaded - its heading is the scenario's, not carried over
    void startNewWorld(const char* why, bool scenarioStart = false);
    const char* forceNewWorld_ = nullptr;  // set: start a new world in the next trackFrame (the reason, for the log)
    bool forcedByScenario_ = false;        // with forceNewWorld_: a scenario was loaded (ensureScenario)
    uint32_t lastStatics_ = 0;             // fixed objects of the last frame that drew any
    double lostSince_ = -1;  // since when more than three in four of the draws have been moving objects (-1: not so); uetrack.cpp kLostSec
    bool lostTold_ = false;  // ... and the log has said so
    std::vector<Obj> objs_;
    std::vector<uint32_t> freeObjs_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> grid_;    // tentative and fixed objects by mesh and 2 m cell
    std::unordered_map<uint32_t, std::vector<uint32_t>> movers_;  // moving objects by mesh
    std::vector<uint32_t> slot_;       // by position in the draw list: index + 1 of the object drawn there last (a shortcut only)
    std::vector<uint32_t> meshCount_;  // tentative and fixed objects of each mesh ...
    std::vector<uint32_t> meshOne_;    // ... and one of them (UINT32_MAX: not known until the next sweep)
    std::vector<Placed> placed_;
    std::vector<uint32_t> unplaced_;        // placeFrame: draws that matched nothing at their place
    uint32_t nextObjId_ = 1;
    uint32_t trackFrame_ = 0;
    bool still_ = false;               // this frame's camera is the last one's, bit for bit (BVE's matrices did not change)
    bool worldFresh_ = true;           // nothing is in the map yet (the first frame of a world)
    double sweepAt_ = 0;
    double atsLastLoc_ = 0, atsStep_[2] = {0, 0};  // the train's position (safety system plugin) and its last two steps
    uint32_t atsLastCalls_ = 0;
    bool atsLastValid_ = false;
    uint32_t objAlloc(const Seen& s, const double* C, uint8_t state, double now);
    void objFree(uint32_t i);
    void gridAdd(uint32_t i);
    void gridRemove(uint32_t i);
    void moverRemove(uint32_t i);
    uint32_t findPlaced(const Seen& s, const double* C, double posWidth, double rotWidth, size_t slot, bool unusedOnly, bool fixedOnly) const;
    void toMoving(uint32_t i, const Seen& s, const double* C, double now);
    void sweepObjects(double now);
    // [Test] TrackLog = 1: once a second a line "trackdiag:" with how far the fixed objects are from where the
    // map has them, by distance (the measurement the widths of uetrack.cpp are chosen from)
    bool trackLog_ = false;
    uint32_t trackEvLeft_ = 400;       // "trackev:" lines left for this session ([Test] TrackLog)
    uint32_t trackSinceNew_ = 1000;    // frames with a camera since the last new world
    double trackStepLast_ = 0;         // how far the camera of the last frame stepped (metres; 0 after standing and in a new world)
    bool mapEmptied_ = false;          // the map held objects and holds none any more (sweepObjects): the next objects drawn start a new world
    uint32_t lastStaticsFrame_ = 0;    // trackFrame_ of the frame lastStatics_ counts
    struct TrackDiag {
        std::vector<float> err[4];  // metres, by distance from the camera: < 50 m, < 200 m, < 1000 m, beyond
        double rotMax = 0, at = 0;
        uint32_t frames = 0, stillFrames = 0, moved = 0, rested = 0, entered = 0, took = 0, loosened = 0, scoreMin = UINT32_MAX, sampleAtMin = 0;
        uint32_t kinds[5] = {};     // frames by the candidate taken: constant speed, standing, map, last frame, none
        double atsDiffMax = 0;
        // Why objects began to move in this second: by the width that was passed (place, turn, both), how many of
        // them were tentative, how many were found at another place (kMovedM), how far past the place's width
        // (up to 1.5, 2, 4 times, more), and the frames of objects that stay within kLooseMost of where they stood
        // but are not at rest. movedTold: "trackmove:" lines written in this second.
        uint32_t movedPos = 0, movedRot = 0, movedBoth = 0, movedTent = 0, movedFar = 0, movedOver[4] = {}, jitter = 0, movedTold = 0;
        uint32_t doubted = 0;       // draws of fixed objects found beyond their width and left fixed (kOffFrames)
    } diag_;
    void trackDiagLine(double now);
    std::vector<uint32_t> countPrev_, countCur_;
    std::vector<uint32_t> prevStart_, prevOrder_, occCur_;  // the last frame's draws in their order, mesh by mesh (trackFrame, B4)
    // How coarse BVE's matrices are where the train is now, measured each frame from the fixed objects (uetrack.cpp,
    // kNoiseK): how far nine in ten of them are found off their places at most (metres); the middle value of their turn.
    double noisePos_ = 0, noiseRot_ = 0;
    std::vector<float> noiseSeen_, noiseSeenRot_;
    double noiseScale() const;          // what the part of a width that does not depend on the distance is multiplied by (1 or more)
    double fixPos(double d) const;      // a fixed object stays fixed within this of its place (d: metres from the camera)
    double fixRot() const;
    double matchPos(double d) const;    // a draw is the map's object within this
    uint32_t lastDrawnMaxMesh_ = 0;  // the highest mesh id of the last frame that drew any object (trackFrame)
    std::vector<Seen> prev_, cur_;
    double view_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};      // world -> camera
    double viewInv_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};   // camera -> world
    double viewPrev_[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // world -> camera of the frame before
    double camLast_[16] = {};          // camera of the last frame, for jitterRot / jitterPos
    double camPosLast_[3] = {};        // ... its position in our world (jitterPos)
    uint32_t camLastWorld_ = UINT32_MAX;  // trackResets of camLast_

    // ---- sun by the time of day (docs/SUN.md)
    void sunByTime(blf::Frame& fr);
    void ensureScenario();
    // The VR instrument HUD (docs/VR.md, blformat.h Control::hud): the speed, position and clock
    // from the ATS plugin and the next stop / speed limit from the scenario, about ten times a
    // second while -BveVR is in [UE] Args. Called from ensureScenario (every scene frame).
    void writeVrHud();
    double hudNextAt_ = 0;   // nowSec() of the next HUD write
    uint32_t hudSeq_ = 0;
    // The heading window (BveLightUESettings.dll, Heading.cs): what it is to ask for after a scenario load
    // (BveLightUE_HeadingAsk), and the heading it got, taken over while BVE runs (BveLightUE_HeadingAnswer).
    void publishHeadingAsk();
    void applyHeadingAnswer();
    using MeshLight = lamps::MeshLight;
    std::unordered_map<uint32_t, std::vector<MeshLight>> meshLights_;
    // ---- which lights a mesh carries (lightsFor). Apart from making the mesh (meshId): the answer depends
    // on the scenario (its rules and signal list) and on the texture of the draw, and both change under a
    // mesh that stays - BVE may keep the buffers over a scenario load, and draws one part with several
    // textures. So every draw that is worked out asks (submit: resolve), and what was asked is kept per
    // mesh (MeshLook): the scenario load the rules were applied for, the textures looked at.
    // Who throws the answers away: ensureScenario all of them (a scenario load); forgetUnit those of a
    // mesh; lightsFor those of a texture that is gone.
    using LightInput = lamps::LightInput;  // (what the lights depend on of the mesh and its material, as plain values)
    using Box = lamps::Box;                // of a part's vertices
    using PartAudit = lamps::PartAudit;    // what lookLights found out about a part, for its "lampaudit:" lines (auditPart)
    struct MeshLook {
        LightInput in;
        uint32_t scn = 0;               // scnSerial_ the rules and the signal list were applied for (0: never)
        bool ruled = false;             // ... a rule or the signal list says what it is: not looked at for lamps
        bool general = false;           // ... a general rule names it: looked at without the condition on the height
        uint8_t ruleBits = 0;           // ... which of them (lamps::RuleBits; for the corpus, [Test] LampDump)
        std::vector<uint32_t> texDone;  // textures it was looked at with since (0: drawn without one)
    };
    std::unordered_map<uint32_t, MeshLook> meshLook_;  // by mesh id (not for deformed copies: their lights are the original's)
    static Box partBox(const MeshData& md) { return lamps::partBox(md); }
    bool lightsFor(uint32_t id, const Cmd& c, uint32_t texId);
    void ruleLights(uint32_t id, const MeshData& md, MeshLook& lk, const Cmd& c);
    void lookLights(uint32_t id, const MeshData& md, const LightInput& in, bool hint);
    void auditPart(uint32_t id, const MeshData& md, const Box& box, const LightInput& in, const PartAudit& a) const;
    // the lamps found by a part's looks go to the mesh (and their places to the structure's, vbLamps_)
    void addLamps(uint32_t id, uint64_t vb, std::vector<MeshLight>& lights, const std::vector<std::array<float, 3>>& fixtures);
    std::unordered_set<uint64_t> lampTextures_;                     // textures of the lamps found: they glow
    std::unordered_set<uint64_t> ruleRejected_;                     // vertex buffers a light rule matched by name but that are no lamps
    // Cars of the map's other trains met since the scenario was loaded (ruleLights; ScenarioInfo::trainModels):
    // their files, and how many parts (meshes) of them. Log: "train car: <file>" for the first 40 files,
    // and "train cars: N files, M parts" when the numbers have changed (submit, once a second at most).
    std::unordered_set<std::wstring> trainCarFiles_;
    uint32_t trainCarParts_ = 0, trainCarPartsLogged_ = 0;
    double trainCarsLoggedAt_ = 0;
    bool autoLamps_ = true;                                         // [UE] AutoLamps
    uint32_t maxLights_ = 384;                                      // [UE] MaxLights
    float lightRange_ = 450, lightRangeBack_ = 40;                  // [UE] LightRange (ahead of the camera), behind it: metres
    void chooseLights();
    bool lampAudit_ = false;  // BVELIGHTUE_LAMPAUDIT=1: log every part looked at for lamps (lines "lampaudit:", auditPart)
    // The log of the detection (lamps::lampGeometry, lamps::paintedLamps): its lines go to log(), and it
    // counts how many of each kind were written - once for the process, as the counters did when they
    // were statics of those functions.
    static inline lamps::Log lampLog_;
    // per structure (vertex buffer): where its real lamps are, and which of its parts carry painted ones -
    // the glow painted on the wall around a real lamp is not a second lamp
    std::unordered_map<uint64_t, std::vector<std::array<float, 3>>> vbLamps_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> vbPainted_;
    void dropPaintedNear(uint64_t vb);
    std::unordered_set<uint64_t> paintedTextures_;  // textures with a painted lamp that became a light
    // Railway signals (the models the map's signal list names): the lit lamp, per model part and
    // texture - BVE shows another model or another texture when the aspect changes.
    using FaceGroup = lamps::FaceGroup;
    std::unordered_set<uint32_t> signalMeshes_;
    std::unordered_map<uint64_t, std::vector<MeshLight>> signalLights_;  // (mesh << 32 | texture) -> lamps (may be none)
    void signalLamp(uint32_t mesh, uint32_t tex);
    void emitLight(const MeshLight& e, const float* world, bool dynamic);
    std::unordered_map<uint64_t, uint32_t> standIn_;  // vertex buffer -> mesh that carries the stand-in light of a general rule
    // ---- the lamp corpus ([Test] LampDump = <folder>; lampcorpus.h, docs/LAMP_REDESIGN.md 4.7): what the
    // detection looks at and what it decides goes to files, one folder per scenario load, for
    // test/lampreplay.cpp. Only reads what the detection reads; changes nothing of what it decides.
    static inline bool lampDumpOn_ = false;  // (static: prepareTexture is; set at the start, before any texture)
    struct LampDump {
        std::wstring root;                       // [Test] LampDump
        lamps::CorpusWriter out;
        std::unordered_set<uint32_t> meshes;     // parts written to this folder
        std::unordered_set<uint64_t> textures;   // textures written to it: (id << 32) | version
        std::vector<uint8_t> placeCount;         // by mesh id: 0 not a part of this folder, else 1 + the places written
        std::unordered_map<uint32_t, std::vector<std::array<float, 22>>> places;  // per part: the matrices written (16) with their shear (6)
        lamps::DrawFacts facts;                  // of the draw now resolved (submit)
        std::vector<uint32_t> objSeen;           // by object (index into objs_): the Obj::id whose place was dealt with
        uint32_t world = UINT32_MAX;             // ... in this world (trackResets)
        double camAt = 0;                        // the camera's place was last written then
        uint32_t looks = 0;
        bool failed = false;
    } dump_;
    void dumpOpen();   // ensureScenario: the folder of the scenario just loaded
    void dumpMesh(uint32_t id, const MeshData& md, const LightInput& in);
    void dumpLook(uint32_t id, const MeshData& md, const LightInput& in, bool textured, uint32_t texId, uint8_t cls, uint8_t ruleBits, bool hint,
                  const std::vector<std::array<float, 3>>* vbLamps, const lamps::Looked& lk);
    void dumpPlaces(double now, bool haveMain);  // finishFrame: the places of this frame's parts, the camera once a second
    // Faces laid exactly on top of each other (a wall with see-through windows on a dark window
    // face): Direct3D 9 shows the one drawn later, the other side has no such order. Per vertex
    // buffer, the triangles already sent, by plane, so that a later part can be lifted off them.
    struct LayerTri {
        float p[3][2];    // the corners, in the plane (the axis the normal points along most is dropped)
        float lo[2], hi[2];
        float d;          // where the plane is along its normal, as the author made it
        float at;         // ... and where the triangle was put
        uint64_t order;   // drawing order inside the model: index start of the part, then the triangle
        uint8_t axis;     // the dropped axis
    };
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, std::vector<LayerTri>>> layers_;
    std::unordered_set<uint64_t> deferredVbs_;   // models with a part put off this frame: their later parts wait too
    void liftCoplanar(uint64_t vbKey, uint32_t order, std::vector<float>& pos, const std::vector<float>& nrm, const std::vector<uint32_t>& idx);
    std::unordered_set<uint64_t> lightBuffers_;  // vertex buffers that already carry a light
    std::vector<blf::Light> frameLights_;
    std::unordered_set<uint64_t> lightSeen_;  // chooseLights: places already given a light this frame
    ScenarioInfo scn_;
    bool scnLoaded_ = false;
    uint32_t scnSerial_ = 0;       // counts the scenario loads seen (blf::Frame::world, high 8 bits)
    double clockStart_ = 0;        // nowSec() when the scenario started
    // The sun in our world. BVE passes its light as a constant direction relative to the camera
    // (measured 2026-11-29: bit-for-bit the same while the camera turns), so following it would
    // turn the sun - and every shadow - with each shake of the train and each look around. It is
    // taken once per world (and when the route changes it) and then stays where it is.
    double sunWorld_[3] = {0, -1, 0};
    float sunRawLast_[3] = {0, 0, 0};
    bool sunWorldValid_ = false;
    uint32_t sunResets_ = 0;       // trackResets when the sun was taken
    double worldHeading_ = 0;      // compass direction of our world's +z axis
    double atsBase_ = 0;           // first time of day BVE's clock showed in this scenario, seconds
    int sunMode_ = 0;              // [Sun] ByTime: 0 = auto (when the scenario gives a heading), 1 = on, 2 = off
    bool headingFromLight_ = false;  // the heading is still to be taken from the route's light
    bool atsBaseValid_ = false, clockFromAts_ = false;
    double iniTimeScale_ = 1, iniOffsetMin_ = 0;
    int iniMonth_ = 0, iniDay_ = 0;  // [Sun] Date: the date for the sun instead of the scenario's or today's; 0 = not given
    std::wstring iniDateText_;      // [Sun] Date as written, to log a wrong one once
    // The compass from the track: the map's curves integrated over distance (scn_.turns) and BVE's
    // position (ATS clock) give the train's turn since the start, which sets worldHeading_ when a new
    // world starts (a jump to another station) and slowly takes out the drift of the camera tracking.
    void followTrack(const AtsClock& ck);
    bool trackOn_ = true;          // [Sun] FromTrack
    bool askHeading_ = true;       // [Sun] AskHeading: the heading window asks when a scenario has no heading
    // BVE's position at the start of the scenario (the first fresh call of the ATS plugin after the load):
    // a heading given later is the train's direction there, carried to where it is now by the map's turns
    double startLoc_ = 0;
    bool startLocValid_ = false;
    uint32_t callsAtLoad_ = 0;     // AtsClock::calls at the load: later calls belong to this scenario
    double trackLag_ = 0;          // [Sun] TrackLagM: the camera turns with the track this far behind BVE's position
    double trackLogSec_ = 5;       // [Sun] TrackLogSec: how often the track's and the camera's turn are logged (0 = never)
    double trackBase_ = 0;         // compass direction (degrees) where the map's turn is 0
    bool trackBaseValid_ = false;
    bool trackFixPending_ = false; // a new world: set the heading from the track once BVE's position is fresh
    uint32_t trackResetsSeen_ = 0, trackFixCalls_ = 0;
    double trackLogAt_ = 0, trackDriftAt_ = 0;
public:
    double sunElevation = 0, sunAzimuth = 0, timeOfDay = 0;  // of the last frame (statistics)
    // The sun's colour in the frame sent last, as the water on the glass takes it (cut at 1; 0x00RRGGBB, 8 bits
    // each): with the sun by the time of day white while it is up and none at night, else the colour of the
    // route's light. Written where the frame is made, read by the renderer on BVE's thread.
    std::atomic<uint32_t> waterSun{0};
    bool sunActive = false;
    double worldHeading() const { return worldHeading_; }
private:
    // ---- where submit's time goes (log line "[submit]" every few seconds). The parts of the frame
    // are always timed (four clock reads); the parts of each draw only with [UE] SubmitProfile=1.
    struct SubmitTimes {
        double loop1 = 0, track = 0, loop2 = 0, rest = 0, total = 0;  // ms, summed over `frames`
        uint64_t ticks = 0;                                            // the same as `total`, in __rdtsc ticks
        uint64_t tex = 0, mesh = 0, mat = 0, shear = 0, place = 0, lights = 0;  // per-draw parts, ticks
        uint64_t draws = 0;
        uint32_t frames = 0;
        double since = 0;
    };
    SubmitTimes times_;
    int profileDraws_ = 0;   // [UE] SubmitProfile (readSettings, at the start)

    // ---- what a draw resolves to, remembered across frames (submit). Nearly all of the tens of thousands of draws
    // of a big station are the same from frame to frame but for the world matrix; resolving each
    // (texture state, mesh key, material key, their hash lookups) took 5 of submit's 7 ms.
    // An entry is keyed by everything the resolution reads - the buffers and texture with their
    // content counters, the draw range and layout, the material state - and is used only when the key
    // is equal bit for bit and nothing global it depended on has changed since (resolveEpoch_: the
    // glowing textures, a scenario's rules and signals). Only final answers are remembered: nothing
    // put off by the frame budget, no texture still being prepared, no geometry from user memory.
    struct DrawKey {
        uint64_t vbId, ibId, texId;  // mirror ids (0: none)
        uint32_t vbContent, ibContent, texContent;
        uint32_t vbOffset, stride, start, count;
        int32_t baseVertex;
        float diffuse[4], emissive[3];
        uint16_t layout;
        uint8_t topology, geo, sky, texPtr, lighting, alphaTest, blend, zwrite, cull, dstBlend, addrU, addrV, sampler;
        uint8_t pad[5];
    };
    struct DrawMemo {
        DrawKey key;
        uint32_t epoch = 0;  // resolveEpoch_ when it was resolved
        uint32_t tex = 0, mesh = 0, material = 0;
    };
    static uint64_t drawKeyHash(const DrawKey& k);
    uint32_t findMemo(const DrawKey& k, uint64_t h) const;  // drawMemo_ index + 1, 0: none
    void addMemo(const DrawMemo& m, uint64_t h);
    std::vector<DrawMemo> drawMemo_;     // only appended to between clears (Seen::memo points into it)
    std::vector<uint32_t> drawMemoIndex_;  // open addressing over drawMemo_: index + 1, 0 = empty
    uint32_t resolveEpoch_ = 1;  // bumped whenever a remembered resolution may have become wrong
    // Per mesh id: which of the light tables can hold something for it (meshLights_, variantOf_, signalLights_).
    // A bit is set when an entry is added and never cleared: a set bit only allows the lookup, which then finds
    // nothing - so no site that removes entries has to remember anything (mesh ids are not given out twice).
    enum : uint8_t { kLightsOwn = 1, kLightsCopy = 2, kLightsSignal = 4 };
    std::vector<uint8_t> lightFlags_;
    void markLights(uint32_t id, uint8_t f) {
        if (lightFlags_.size() <= id) lightFlags_.resize((size_t)id + 1 + id / 4, 0);
        lightFlags_[id] |= f;
    }
    uint8_t lightFlags(uint32_t id) const { return id < lightFlags_.size() ? lightFlags_[id] : 0; }
    int memoMode_ = 1;           // [UE] DrawMemo (readSettings, at the start): 0 off, 1 on (default); [UE] CacheCheck=1 also resolves every remembered draw anew and compares
    bool memoCheck_ = false;
    uint64_t memoHits_ = 0, memoMisses_ = 0;      // since the last [submit] line
    uint64_t memoDiffs_ = 0, memoChecked_ = 0;    // since the start
    // mirror::find for this submit, by pointer (direct mapped; valid only within one submit - no
    // mirrored resource is created or destroyed while submit runs)
    struct ResSlot {
        void* key = nullptr;
        uint64_t id = 0;       // 0: not a mirrored resource
        uint32_t content = 0;
        uint32_t stamp = 0;
        bool tex = false;      // kind == ResKind::Tex
    };
    std::vector<ResSlot> resCache_;
    uint32_t resStamp_ = 0;
    const ResSlot& findRes(void* p);
    uint64_t deferredSum_ = 0;  // draws put off by the frame budget, since the last [submit] line

    // ---- giving back what has not been drawn for a while (releaseUnused). Everything sent stayed on
    // both sides for good: memory grew steadily while driving, and a long route would grow without end. A mesh, material or texture no frame has
    // used for [UE] ReleaseAfterSec and that was last drawn more than [UE] ReleaseFarM from where the
    // camera is now (or in an earlier world: before a jump) is forgotten here and given back on the
    // other side - only while more than [UE] ReleaseKeepMB is held there, the oldest first. Whatever
    // BVE draws again is made and sent anew, through the same per-frame budget as anything new.
    struct MeshInfo {
        MeshKey key{};          // the meshIds_ entry that names it (a deformed copy: vkey in variants_)
        VariantKey vkey{};
        uint64_t unit = 0;      // the model it belongs to (unit_)
        uint32_t bytes = 0;     // as sent
        bool variant = false, arena = false;
    };
    // A model: the parts made from one vertex buffer (with its contents) and their deformed copies.
    // Its parts go together: liftCoplanar laid each part on the ones made before it (layers_), and a
    // part made again alone would be lifted off its own old triangles.
    struct Unit {
        std::vector<uint32_t> meshes;
        uint64_t vb = 0;        // mirror id of the vertex buffer (0: geometry from user memory)
        uint64_t bytes = 0;
        bool layers = false;    // layers_ holds this unit's key
        uint32_t releasedAt = 0;  // useFrame_ when it was given back on the other side (0: some part is there)
    };
    std::unordered_map<uint32_t, MeshInfo> meshInfo_;
    std::unordered_map<uint64_t, Unit> units_;
    std::unordered_map<uint64_t, uint32_t> vbUnits_;  // vertex buffer -> its units alive (the lamps of the buffer go with the last)
    struct MatInfo {
        MatKey key;
        uint64_t tex = 0;       // mirror id of its texture (0: none)
        blf::Material rec{};    // as sent: sent again as it is
        uint32_t releasedAt = 0;  // useFrame_ when it was given back on the other side (0: it is there)
    };
    std::unordered_map<uint32_t, MatInfo> matInfo_;
    // Two steps. The other side gives a mesh or material back (it held the large part: the built mesh,
    // its instance groups); this side keeps its copy and sends the same record under the same id when a
    // draw needs it again - nothing is worked out anew (making a large mesh again takes tens of ms,
    // most of it laying its faces). Models are forgotten here as well only while the copies
    // kept here exceed [UE] ForgetKeepMB, the longest given back first (forgetUnit; made anew, under new ids,
    // if they ever come back); materials once they were given back [UE] ForgetAfterSec ago.
    // by id: the frame (useFrame_) a draw last used it in (0: not known here, or forgotten), and whether
    // the other side has it now
    std::vector<uint32_t> meshUse_, matUse_;
    std::vector<uint8_t> meshSide_, matSide_;
    bool meshOnSide(uint32_t id) const { return id < meshSide_.size() && meshSide_[id] != 0; }
    bool matOnSide(uint32_t id) const { return id < matSide_.size() && matSide_[id] != 0; }
    void noteMesh(uint32_t id, const MeshKey* key, const VariantKey* vkey, uint64_t unit, uint64_t vb, bool arena, const MeshData& md);
    void resendMesh(uint32_t id);
    void resendMaterial(uint32_t id);
    // where the camera was and how long the train had been driven, one mark per 16 frames: the age and
    // the distance of a frame number (camMarks_[frame >> 4])
    struct CamMark {
        float pos[3];
        uint32_t world;         // trackResets then
        double t;               // drivenSec_ then
    };
    std::vector<CamMark> camMarks_;
    uint32_t useFrame_ = 0;
    double drivenSec_ = 0, lastSubmitAt_ = 0;  // time spent drawing frames (a pause of BVE does not count)
    bool unusedFor(uint32_t frame) const;  // not used since `frame` for long enough, and far away now
    int releaseMode_ = 1;                  // [UE] Release: 0 off, 1 on (default); the Release* keys may change while BVE runs (readSettings)
    double releaseAfter_ = 90, releaseFar_ = 500, releaseMs_ = 1.0, forgetAfter_ = 600;
    uint64_t releaseKeep_ = 256ull << 20, forgetKeep_ = 128ull << 20;
    bool drivenSince(uint32_t frame, double sec) const;
    void releaseUnused();
    void releaseUnit(uint64_t key, std::vector<uint32_t>& ids);  // gives a model back on the other side
    void forgetUnit(uint64_t key);                               // ... and forgets it here
    std::vector<MeshData> trashMeshes_;  // forgotten: freed on a thread of its own
    std::vector<std::unordered_map<uint64_t, std::vector<LayerTri>>> trashLayers_;
    void sendRelease(uint32_t kind, const std::vector<uint32_t>& ids);
    void logMemory(double now);
    static uint64_t meshKeyHash(const MeshKey& k) { return BytesHash<MeshKey>()(k); }
    // statistics ("[release]" line every 10 s)
    uint64_t heldMeshBytes_ = 0, heldTexBytes_ = 0, layerTris_ = 0, keptMeshBytes_ = 0;  // on the other side; kept here
    struct ReleaseCount {
        uint32_t meshes = 0, textures = 0, materials = 0, units = 0;
        uint64_t meshBytes = 0, texBytes = 0;
        uint32_t meshesAgain = 0, texturesAgain = 0, materialsAgain = 0;  // sent again after their release
        uint32_t forgotUnits = 0, forgotMaterials = 0, remade = 0;        // forgotten here too; meshes made anew after that
        double worstMs = 0;
    };
    ReleaseCount relTotal_, relWindow_;
    std::unordered_set<uint64_t> releasedMeshKeys_, releasedTex_;  // to count what comes back
    double memLogAt_ = 0;
    uint32_t lastReleaseFrame_ = 0;
    bool releaseIdle_ = false;  // the last pass found nothing it could give back: the next one comes later
};

}  // namespace bl
