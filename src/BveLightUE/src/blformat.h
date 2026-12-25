// Data layout shared by BveLightUE (d3d9.dll, inside BVE) and the Unreal Engine application.
// Used for the scene file (.blscene, U1-1) and for the live link through shared memory (U1-2).
// Plain C structs, little-endian, no dependencies: this header is compiled by both sides. The sizes
// and offsets both sides rely on are checked at the end of this file.
//
// Coordinates are BVE's: left-handed, x right, y up, z forward, metres. Matrices are row-major
// for row vectors (Direct3D 9 convention). Triangles are front-facing when clockwise on screen.
#pragma once
#include <cstddef>
#include <cstdint>

namespace blf {

constexpr uint32_t kMagic = 0x43534C42;  // "BLSC"
constexpr uint32_t kVersion = 6;  // of the scene file (FileHeader) only; the live link has kLinkVersion (below)
constexpr uint32_t kVersionNoIds = 5;  // the last version whose Instance records had no object numbers (read still:
                                       // the reader numbers them in the order of the file, as a writer of 6 does)

struct FileHeader {
    uint32_t magic;
    uint32_t version;
};

// A file is a FileHeader followed by records. Each record is a RecordHeader and `bytes` bytes of
// payload; `bytes` is always a multiple of 4.
enum RecordType : uint32_t {
    REC_TEXTURE = 1,
    REC_MESH = 2,
    REC_MATERIAL = 3,
    REC_FRAME = 4,
    REC_RELEASE = 5,  // live link only: Release
};

struct RecordHeader {
    uint32_t type;
    uint32_t bytes;
};

constexpr uint32_t kNone = 0xFFFFFFFFu;

// Values both sides must agree on that are no part of any layout. The falling rain the application draws for
// [UE] Weather = rain and heavyrain: drops in the volume around the camera (BveRain). The rain on the cab's
// glass on the BVE side takes their ratio as the strength of rain against heavy rain (glasswater.h).
constexpr int32_t kRainDrops = 12000;
constexpr int32_t kHeavyRainDrops = 30000;

enum AlphaClass : uint32_t { ALPHA_OPAQUE = 0, ALPHA_MASK = 1, ALPHA_BLEND = 2 };

// followed by: name (UTF-8, nameBytes rounded up to 4), then the mip levels (BGRA8, top to bottom,
// rows tightly packed; level n is max(width >> n, 1) x max(height >> n, 1))
struct Texture {
    uint32_t id;
    uint32_t width, height;
    uint32_t mips;
    uint32_t alphaClass;  // AlphaClass of the top level
    uint32_t nameBytes;
};

enum MeshFlags : uint32_t { MESH_NORMALS = 1, MESH_UVS = 2 };

// followed by: name (as above), float positions[3 * vertexCount], normals[3 * vertexCount] if
// MESH_NORMALS, uvs[2 * vertexCount] if MESH_UVS, uint32 indices[indexCount] (triangle list)
struct Mesh {
    uint32_t id;
    uint32_t vertexCount, indexCount;
    uint32_t flags;
    uint32_t nameBytes;
};

enum BlendClass : uint32_t { BLEND_OPAQUE = 0, BLEND_MASKED = 1, BLEND_TRANSLUCENT = 2, BLEND_ADDITIVE = 3 };
enum MaterialFlags : uint32_t {
    MAT_LIT = 1,        // Direct3D lighting was on
    MAT_TWO_SIDED = 2,  // no back-face culling
    MAT_ZWRITE = 4,
    MAT_NO_SHADOW = 8,  // a rule says it casts no shadow
    MAT_HOT_GLOW = 16,  // a lamp is painted into the texture: its nearly white texels shine by themselves
};

struct Material {
    uint32_t id;
    uint32_t texture;  // texture id or kNone
    uint32_t blendClass;
    uint32_t flags;
    uint32_t addrU, addrV;  // D3DTEXTUREADDRESS
    float diffuse[4];
    float emissive[3];
    float emissiveGain;  // a rule makes it glow: this much of its own colour is added as light
};

enum InstanceFlags : uint32_t {
    INST_SKY = 1,      // drawn in the sky stage: follows the camera; `world` is BVE's matrix (camera space)
    INST_DYNAMIC = 2,  // moves in the world (another train, the own train): draw with motion vectors
};

struct Instance {
    uint32_t mesh, material;
    uint32_t flags;
    // The object's number: the same from frame to frame for as long as the sender takes it for the same object
    // (standing or moving, and through the change from one to the other), never used for another one within a
    // world (Frame::world); a new world starts the numbers anew. 1 .. 0x7FFFFFFF; 0 for the sky dome only (INST_SKY),
    // which is no object of the world. (Link version 13, scene file version 6. Before that this word was padding
    // and zero, and the application told objects apart by their places rounded to the centimetre.)
    uint32_t id;
    float world[16];
};

// followed by Instance[instanceCount]
struct Frame {
    float proj[16];  // projection of the 3D scene stage
    float view[16];  // view matrix (identity in BVE: the camera is baked into the world matrices)
    float sunDir[3];  // direction the light travels
    uint32_t hasSun;
    float sunDiffuse[3];
    float pad0;
    float ambient[3];  // global ambient + the sun's ambient term
    float pad1;
    float fogColor[3];
    uint32_t fogEnabled;
    float fogStart, fogEnd;
    uint32_t width, height;  // viewport of the 3D scene stage
    float clearColor[3];
    uint32_t instanceCount;
    // Sun by the time of day (docs/SUN.md): sunDir is then the computed direction, in the world.
    uint32_t sunByTime;
    float sunElevationDeg;  // above the horizon; negative at night
    float timeOfDaySec;
    uint32_t lightCount;    // Light[lightCount] follow the instances
    // Head light of the own train (docs/LIGHTS.md), switched by the player. 0 in a scene file.
    uint32_t headlight;     // HeadlightState
    // Kind of fog: 1 exponential (density), 2 exponential squared (density), 3 linear (fogStart..fogEnd);
    // Direct3D's D3DFOGMODE. Routes use both the linear and the exponential kind.
    uint32_t fogMode;
    float fogDensity;
    // Which world the instances are placed in (it took the place of a padding word: the Frame stays a
    // multiple of 16 bytes, the instances follow it). BVE draws everything relative to the camera; the
    // sender turns that into a camera moving through a fixed world and starts a new world when the
    // scene does not go on from the last frame (a jump to a station or by distance, a view change,
    // another scenario). Coordinates of different worlds have nothing to do with each other, so the
    // application drops what it kept from the last one.
    //   low 24 bits: number of the world, from 1 (it changes with every new world)
    //   high 8 bits: number of the scenario load (it changes when BVE reads a scenario, also the same one again)
    // 0: a sender that does not tell (an old d3d9.dll, a scene file).
    uint32_t world;
};
static_assert(sizeof(Frame) == 256 &&sizeof(Frame) % 16 == 0, "Frame layout (shared with the application)");
enum HeadlightState : uint32_t { HEADLIGHT_OFF = 0, HEADLIGHT_LOW = 1, HEADLIGHT_HIGH = 2 };

// A light of the route (docs/LIGHTS.md), in world coordinates.
constexpr uint32_t kMaxLights = 512;  // per frame, at most (the sender's [UE] MaxLights may ask for fewer)
// LIGHT_RECT: a lamp with a shape (a tube, a strip, a panel) that shines to one side: `dir` is
// where it shines, `axis` its long side, `length` x `width` its size in metres.
// LIGHT_SIGNAL: the lit lamp of a railway signal (small, coloured).
// LIGHT_PAINTED: a lamp that is only painted into a wall texture (lit underground only).
enum LightFlags : uint32_t { LIGHT_SPOT = 1, LIGHT_SHADOW = 2, LIGHT_RECT = 4, LIGHT_SIGNAL = 8, LIGHT_PAINTED = 16 };
struct Light {
    float pos[3];
    float radius;
    float dir[3];
    float coneDeg;
    float color[3];
    float intensity;
    uint32_t flags;
    float width;
    uint32_t pad[2];
    float axis[3];
    float length;
};

// ---------------------------------------------------------------------------------------------
// Live link between BVE and the Unreal Engine application (U1-2). Three named shared-memory
// blocks, created by the BVE side, where <pid> is BVE's process id:
//
//   BveLightUE.<pid>.ctrl    Control
//   BveLightUE.<pid>.res     resource stream: a ring of records (the same records as in a file)
//   BveLightUE.<pid>.frame   kFrameSlots slots of Control::frameSlotBytes bytes, each a FrameSlot
//
// and, for the images coming back, shared Direct3D 12 objects created by the BVE side:
//
//   BveLightUE.<pid>.img<generation>.<n>   kImageCount textures of Control::width x height, BGRA8
//   BveLightUE.<pid>.fence                 a fence the application signals after each copy
//
// and, only while Control::depthWanted is 1 (frame generation, docs/FRAMEGEN.md, or the rain on the cab's
// glass, docs/GLASS_RAIN_DESIGN.md):
//
//   BveLightUE.<pid>.depth<generation>.<n> kImageCount textures of the same size, R32_FLOAT: the scene
//                                        depth (Unreal's reversed Z) of the picture in image n
//
// and, only while Control::motionWanted is 1 as well (frame generation alone; version 15 - up to version 14
// the depth's request made these too):
//
//   BveLightUE.<pid>.motion<generation>.<n> kImageCount textures of the same size, R16G16_FLOAT (version 14):
//                                        the object motion of the picture in image n - for every pixel,
//                                        what its motion on the screen since the application's previous
//                                        picture has beyond the camera's (0 where nothing moved by
//                                        itself); see ImageCamera::motionFromSeq
//
// and, only while Control::panelWanted is 1 (the VR fork's cab panel in the headset, docs/VR.md;
// version 17), the other way round - written by BVE, read by the application:
//
//   BveLightUE.<pid>.panel<generation>.<n> kImageCount textures of Control::panelWidth x panelHeight
//                                        (version 19; before, the images' size), BGRA8: the cab panel
//                                        and BVE's 2D overlay alone (the draws after the 3D scene),
//                                        drawn over transparency: colour premultiplied by alpha,
//                                        alpha = how much of the pixel they cover, so the window
//                                        part of the panel stays see-through
//   BveLightUE.<pid>.panelfence            a fence the BVE side signals after each panel picture;
//                                        Control::panels announces them as images[] does the pictures
//
// The panel picture's size (version 19, docs/VR.md): panelWidth / panelHeight, written by BVE as
// panelWanted is. The panel is drawn at the headset's resolution rather than the BVE window's
// (2560 px wide unless -BlVrPanelScale= says otherwise), so a small window does not make the
// board in the headset coarse; the shape is the window's, so the board's aspect is unchanged.
//
// The VR instrument HUD (version 18, docs/VR.md): Control::hud, written by the BVE side about ten
// times a second while -BveVR is in [UE] Args, read by the application for its text board. The
// speed, the position and the clock come from the ATS plugin's Elapse arguments (atshook.cpp);
// the next stop and the speed limit are worked out from the map and the station list the scenario
// loads (scenario.cpp: Station[key].Put, SpeedLimit.Begin/End). A field whose flag is not set is
// not known (no ATS plugin, no station ahead, no limit in force) and the application shows "--".
// hud.seq is odd while the block is being rewritten and even when it is whole (as settingsSeq).
// Version 20 adds the mascon notches (powerNotch / brakeNotch / reverser, HUD_HANDLES): what BVE
// tells the ATS plugin through SetPower / SetBrake / SetReverser (atshook.cpp), -1 each until
// BVE has told it (the brake starts from Initialize's argument).
//
// Resource stream: Control::resWrite / resRead count bytes since the start and only grow; a
// record starts at (position % resCapacity) and never wraps - REC_PAD fills the end of the ring.
// Every record occupies a multiple of 8 bytes there.
//
// Giving back (version 10): the BVE side sends REC_RELEASE for meshes, materials and textures no
// frame has used for a while and that lie far from the camera; the application destroys what it
// made from them (and every instance group drawn with them). When a given-back mesh or material is
// needed again, the BVE side sends its REC_MESH / REC_MATERIAL again under the same id (it keeps
// its copy); one it has also forgotten comes back under a new id. A texture keeps its id (BVE's):
// a REC_TEXTURE after its REC_RELEASE makes it anew.
//
// Settings while BVE runs (version 11): the application's settings are its arguments ([UE] keys of
// bvelightue.ini mapped to -Bl... arguments, and [UE] Args). The BVE side writes the arguments it was
// started with (launchArgs, before it starts) and, whenever a setting changes, the arguments it
// would be started with now (settingsArgs, UTF-8). settingsSeq is odd while settingsArgs is being
// rewritten and even when it is whole. The application compares settingsArgs with what is in force,
// applies what the engine can change while it runs, and answers with settingsDone = the settingsSeq
// it dealt with and settingsResult: SETTINGS_LIVE (applied) or SETTINGS_RESTART (some of it needs a
// new start: the BVE side then ends the application and starts it again with the new arguments; the
// new one is sent the whole scene again).
//
// Version check (version 12): the application writes what it was built with into the last two fields
// of Control (appLinkVersion, appResult) before it does anything else with the block, so the BVE side
// can tell "the application refused this d3d9.dll" from a crash. An application that finds the magic
// but a different kLinkVersion ends with the exit code kExitLinkVersion. The two offsets of magic and
// version have never moved, so any application can read any BVE side's version.
// A BVE side older than kAnswerSinceVersion has no such fields, and its block is smaller (4096 bytes at
// version 9): the application then writes nothing into the block and refuses by its exit code alone.
// From kAnswerSinceVersion on the two fields keep their offsets: what a later version adds to Control
// goes after them.
//
// The graphics adapter (version 16): the shared textures and the fence are on the adapter of BVE's Direct3D 12
// device, and only a device of the same adapter can open them. The BVE side writes that adapter's LUID into
// adapterLuid (before the first start) and starts the application with -gpupreference=2 -graphicsadapter= set
// for it (gpuadapter.cpp). The application compares the LUID of its own device; when they differ it writes its own
// LUID and its own -graphicsadapter= number for the wanted one, counted as under -gpupreference=2 whatever it was
// started with (BveLink.cpp EngineAdapterIndex; -1 = it does not see that adapter) and
// appResult = APP_WRONG_ADAPTER, and ends with kExitWrongAdapter. A LUID is one number here: LowPart in the
// low 32 bits, HighPart in the high ones.
constexpr uint32_t kLinkVersion = 20;
constexpr uint32_t kAnswerSinceVersion = 12;  // the first version with Control::appLinkVersion / appResult
constexpr int kExitLinkVersion = 23;  // exit code of the application: the link version is not its own
constexpr int kExitWrongAdapter = 24;  // exit code of the application: its device is on another adapter than BVE's
constexpr uint32_t kFrameSlots = 3;
constexpr uint32_t kImageCount = 4;
constexpr uint32_t kControlBytes = 8192;
constexpr uint32_t kArgsBytes = 2048;  // Control::launchArgs / settingsArgs, with the terminating 0
constexpr uint32_t REC_PAD = 100;
enum SettingsResult : uint32_t { SETTINGS_NONE = 0, SETTINGS_LIVE = 1, SETTINGS_RESTART = 2 };
// Control::appResult (APP_WRONG_ADAPTER: version 16)
enum AppResult : uint32_t { APP_NONE = 0, APP_LINKED = 1, APP_REFUSED = 2, APP_WRONG_ADAPTER = 3 };

struct ImageInfo {
    uint32_t frameSeq;    // BVE frame this image shows
    uint32_t generation;  // generation of the shared textures it was written to
    uint64_t fenceValue;  // the image is complete once the shared fence has reached this value
};

// The camera an image was made with (frame generation: motion vectors from depth and camera,
// docs/FRAMEGEN.md). Written by the application before the image of the same index is announced.
struct ImageCamera {
    uint32_t frameSeq;   // BVE frame of the image (0 while this is being rewritten)
    uint32_t hasDepth;   // 1 = the depth of that frame is in the depth texture of the same index
    // Version 14, object motion (moving objects for frame generation): the BVE frame of the application's
    // previous picture, the one the motion texture of the same index leads back to. 0 = that texture
    // holds no object motion for this picture (the first picture, or the application cut its history).
    // Per pixel the texture has, in [0,1] screen units (x right, y down), "where the pixel was in that
    // previous picture minus where it is now" WITHOUT the part the two cameras explain: the engine's
    // velocity minus the camera's reprojection of the same pixel, so scenery that stands still is exactly
    // 0. The BVE side adds it to its own camera part; when the picture it showed last is not that
    // previous one, it scales it by the ratio of the two frame distances.
    uint32_t motionFromSeq;
    uint32_t pad;
    double view[16];     // world -> view, Unreal's (row vectors, centimetres), without jitter
    double proj[16];     // view -> clip, Unreal's (reversed Z, infinite far plane), without jitter
};

enum HudFlags : uint32_t {
    HUD_SPEED = 1,       // speedKmh / locationM / timeMs are the ATS plugin's latest
    HUD_NEXT_STOP = 2,   // nextStopDistM and station[] (the next Station.Put ahead)
    HUD_STOP_TIMES = 4,  // arrSec / depSec of that stop (-1 each: not in the station list)
    HUD_LIMIT = 8,       // speedLimitKmh is in force here (SpeedLimit.Begin without its End)
    HUD_NEXT_LIMIT = 16, // nextLimitDistM / nextLimitKmh: the next SpeedLimit.Begin ahead
    HUD_AFTER = 32,      // afterStation[] / afterArrSec: the stop after the next one
    HUD_HANDLES = 64,    // powerNotch / brakeNotch / reverser are the mascon's (version 20)
};
struct HudInfo {
    uint32_t seq;           // odd while being rewritten, even when whole; 0 = never written
    uint32_t flags;         // HudFlags
    float speedKmh;
    float nextStopDistM;    // to the next stop position, metres (negative once passed, briefly)
    double locationM;       // position along the track, metres
    int32_t timeMs;         // time of day, milliseconds
    float speedLimitKmh;
    float nextLimitDistM;
    float nextLimitKmh;
    int32_t arrSec, depSec; // scheduled arrival / departure at the next stop, seconds of the day
    int32_t afterArrSec;
    int32_t powerNotch;     // version 20: the power notch (-1: not told yet)
    int32_t brakeNotch;     // the brake notch (-1: not told yet)
    int32_t reverser;       // -1 back, 0 neutral, 1 forward (-2: not told yet)
    char station[64];       // next stop's name, UTF-8
    char afterStation[64];  // the stop after it, UTF-8
};

struct Control {
    uint32_t magic, version;  // kMagic, kLinkVersion
    // ---- written by BVE
    uint32_t bveFrames;        // counts BVE's frames (a heartbeat)
    uint32_t quit;             // 1 = the application should exit
    uint32_t width, height;    // size of the images BVE wants
    uint32_t imageGeneration;  // changes whenever the shared textures are re-created; 0 while BVE makes them (none to open)
    uint32_t frameSlotBytes;
    uint64_t resCapacity;
    uint64_t resWrite;
    uint32_t frameSeq;         // newest complete frame, in slot frameSeq % kFrameSlots (0 = none yet)
    uint32_t pad0;
    // ---- written by the application
    uint64_t resRead;
    uint32_t ueState;          // 0 = starting, 1 = running
    uint32_t ueFrames;         // counts the application's frames (BVE logs it when it finds the application hung)
    float ueFrameMs;           // recent frame time of the application
    uint32_t ueFrameSeq;       // BVE frame the application has last taken in
    ImageInfo images[kImageCount];
    uint32_t imageLatest;      // index of the image written last
    float skyOpen;             // share of the sky the camera's place is open to: 0 in a tunnel .. 1 in the open (stage 3)
    // ---- frame generation (version 9)
    uint32_t depthWanted;      // written by BVE while imageGeneration is 0, before its new number: 1 = share the depth too (see above)
    uint32_t motionWanted;     // written by BVE as depthWanted is (version 15): 1 = and the object motion; never without depthWanted
    ImageCamera cams[kImageCount];  // written by the application, next to images[]
    // ---- settings while BVE runs (version 11, see above)
    uint32_t settingsSeq;      // written by BVE: odd while settingsArgs is rewritten
    uint32_t settingsDone;     // written by the application: the settingsSeq it has dealt with
    uint32_t settingsResult;   // written by the application: SettingsResult for settingsDone
    uint32_t pad3;
    char launchArgs[kArgsBytes];    // written by BVE before the application starts: its arguments (UTF-8)
    char settingsArgs[kArgsBytes];  // written by BVE: the arguments as the settings are now (UTF-8)
    // ---- version check (version 12, see above); zeroed by BVE before every start of the application
    uint32_t appLinkVersion;   // written by the application: the kLinkVersion it was built with (0 = not written)
    uint32_t appResult;        // written by the application: AppResult (APP_REFUSED = version mismatch)
    // ---- the graphics adapter (version 16, see above)
    uint64_t adapterLuid;      // written by BVE: the LUID of the adapter of the shared objects (0 = not known)
    uint64_t appAdapterLuid;   // written by the application with APP_WRONG_ADAPTER: the LUID of its device's adapter
    int32_t appAdapterIndex;   // written by the application with APP_WRONG_ADAPTER: its -graphicsadapter= for adapterLuid (counted under -gpupreference=2), -1 = none
    uint32_t pad4;
    // ---- the cab panel for the headset (version 17, see above)
    uint32_t panelWanted;      // written by BVE as depthWanted is: 1 = share the panel pictures too
    uint32_t panelLatest;      // written by BVE: index of the panel picture written last
    ImageInfo panels[kImageCount];  // written by BVE: frameSeq = the BVE frame the panel was drawn in,
                               // fenceValue on the panel fence (the picture is complete once it reaches it)
    // ---- the VR instrument HUD (version 18, see above)
    HudInfo hud;               // written by BVE while -BveVR is in [UE] Args
    // ---- the panel picture's size (version 19, see above)
    uint32_t panelWidth;       // written by BVE as panelWanted is: the panel textures' size (0 = none)
    uint32_t panelHeight;
};
static_assert(sizeof(Control) <= kControlBytes, "Control must fit its shared block");

// REC_RELEASE: followed by uint32 ids[count] of one kind
enum ReleaseKind : uint32_t { RELEASE_MESH = 1, RELEASE_MATERIAL = 2, RELEASE_TEXTURE = 3 };
struct Release {
    uint32_t kind;  // ReleaseKind
    uint32_t count;
};

// followed by a Frame and its instances
struct FrameSlot {
    uint32_t seq;    // 0 while the slot is being written
    uint32_t bytes;  // size of the Frame + instances that follow
};

// ---- layout checks (review 2026-12-04, P5) ----
// Both sides compile this header, so these hold for both. A change of any record or of Control fails
// here: raise kLinkVersion (records of the scene file: kVersion as well) and write the new numbers
// below together with the new version; the versions are part of the checks for that reason.
static_assert(kLinkVersion == 20 && kVersion == 6, "layout changed? raise the version(s) and update the sizes below");
static_assert(sizeof(FileHeader) == 8 && sizeof(RecordHeader) == 8, "file and record headers");
static_assert(sizeof(Texture) == 24 && sizeof(Mesh) == 20 && sizeof(Material) == 56, "Texture / Mesh / Material records");
static_assert(sizeof(Instance) == 80 && sizeof(Light) == 80, "Instance / Light (follow the Frame in a frame slot)");
static_assert(sizeof(Release) == 8 && sizeof(FrameSlot) == 8, "Release record / frame slot header");
static_assert(sizeof(ImageInfo) == 16 && sizeof(ImageCamera) == 272, "image announcements in Control");
static_assert(offsetof(Control, magic) == 0 && offsetof(Control, version) == 4,
              "magic and version never move: any application reads any BVE side's version there");
static_assert(offsetof(Control, images) == 80 && offsetof(Control, cams) == 160 && offsetof(Control, settingsSeq) == 1248,
              "Control: the application's fields");
static_assert(offsetof(Control, appLinkVersion) == 5360 && offsetof(Control, appResult) == 5364,
              "Control: the version answer keeps its offsets from kAnswerSinceVersion on; later fields go after it");
static_assert(offsetof(Control, adapterLuid) == 5368 && offsetof(Control, appAdapterIndex) == 5384,
              "Control: the graphics adapter (version 16)");
static_assert(offsetof(Control, panelWanted) == 5392 && offsetof(Control, panels) == 5400,
              "Control: the cab panel (version 17)");
static_assert(sizeof(HudInfo) == 192 && offsetof(Control, hud) == 5464,
              "Control: the VR instrument HUD (version 18, mascon notches version 20)");
static_assert(offsetof(Control, panelWidth) == 5656 && sizeof(Control) == 5664,
              "Control: the panel picture's size (version 19)");

}  // namespace blf
