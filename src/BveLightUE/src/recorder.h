// Data recorded from the D3D9 call stream for one frame, consumed by the D3D12 renderer.
#pragma once
#include "common.h"

#include <cstring>
#include <vector>

struct ID3D12Resource;

namespace bl {

// ---- constant buffers (layouts mirror the HLSL in shaders.h) ----
struct LightData {  // 96 bytes
    float diffuse[4];
    float specular[4];
    float ambient[4];
    float pos[3];
    float range;
    float dir[3];
    uint32_t type;  // D3DLIGHTTYPE
    float atten[3];
    float pad;
};

enum PassFlags : uint32_t {
    PF_LIGHTING = 1,
    PF_NORMALIZE = 2,
    PF_SPECULAR = 4,
    PF_FOG = 8,
    PF_COLORVERTEX = 16,
    PF_LOCALVIEWER = 32,
    PF_ALPHATEST = 64,
};

struct PassConstants {
    float view[16];
    float proj[16];
    float globalAmbient[4];
    float fogColor[4];
    float texFactor[4];
    float viewport[4];  // x, y, w, h
    float zRange[4];    // minZ, maxZ, the target's scale against the viewport (0 = 1; the panel apart), -
    float eyePos[3];
    uint32_t flags;
    float fogStart, fogEnd, fogDensity;
    uint32_t fogMode;
    uint32_t alphaFunc;
    float alphaRef;
    uint32_t lightCount;
    uint32_t colorOp;
    uint32_t colorArg1, colorArg2, alphaOp, alphaArg1;
    uint32_t alphaArg2, diffuseSrc, ambientSrc, emissiveSrc;
    LightData lights[8];
};
static_assert(sizeof(LightData) == 96, "LightData layout");
static_assert(sizeof(PassConstants) == 1056, "PassConstants layout");

struct PassState {
    PassConstants cb;
    D3DVIEWPORT9 vp;
};

enum DrawFlags : uint32_t {
    DF_HAS_NORMAL = 1,
    DF_HAS_COLOR = 2,
    DF_HAS_UV = 4,
    DF_HAS_TEX = 8,
    DF_RHW = 16,
};

struct DrawConstants {  // 256 bytes
    float world[16];
    float worldIT[16];
    float matDiffuse[4], matAmbient[4], matSpecular[4], matEmissive[4];
    float matPower;
    uint32_t flags;
    float pad[2 + 12];
};
static_assert(sizeof(DrawConstants) == 256, "DrawConstants layout");

// ---- pipeline-level state ----
struct VertexLayout {
    uint16_t stride = 0;
    int16_t posOff = -1;
    int16_t normalOff = -1;
    int16_t colorOff = -1;
    int16_t uvOff = -1;
    uint8_t posFloat4 = 0;  // XYZRHW / float4 position
    uint8_t pad = 0;
};

struct PipeKey {
    uint16_t layout;
    uint8_t topoType;  // 1 = point, 2 = line, 3 = triangle
    uint8_t blendEnable, srcBlend, dstBlend, blendOp;
    uint8_t zEnable, zWrite, zFunc;
    uint8_t cull, fill;
    uint8_t colorWrite;
    uint8_t pad[3];
    int32_t depthBias;
    float slopeBias;
};

struct SamplerKey {
    uint8_t addrU, addrV, mag, min, mip, maxAniso;
    uint8_t pad[2];
    float lodBias;
    uint32_t border;
    uint32_t maxMip;
};

// ---- commands ----
enum CmdType : uint8_t { CMD_DRAW, CMD_CLEAR };
enum GeoFlags : uint8_t {
    GF_VTX_ARENA = 1,   // vertices copied into FrameRecord::arena (UP draws)
    GF_IDX_MIRROR = 2,  // indices from the bound index buffer
    GF_IDX_ARENA = 4,   // indices copied / generated into the arena
    GF_IDX32 = 8,
};

struct Cmd {
    CmdType type;
    uint8_t topology;  // D3D_PRIMITIVE_TOPOLOGY
    uint8_t geo;       // GeoFlags
    uint8_t pad;
    uint32_t pass, pipe, sampler, drawConst;
    IDirect3DVertexBuffer9* vb;
    IDirect3DIndexBuffer9* ib;
    IDirect3DBaseTexture9* tex;
    uint32_t vbOffset, stride;
    int32_t baseVertex;
    uint32_t start;       // start index (indexed) or start vertex
    uint32_t count;       // index count (indexed) or vertex count
    uint32_t arenaVtx, arenaVtxBytes, arenaIdx, arenaIdxBytes;
    // CMD_CLEAR
    uint32_t clearFlags;
    D3DCOLOR clearColor;
    float clearZ;
    uint32_t clearStencil;
    D3DVIEWPORT9 clearVp;
};

struct FrameRecord {
    std::vector<Cmd> cmds;
    std::vector<PassState> passes;
    std::vector<DrawConstants> draws;
    std::vector<PipeKey> pipes;
    std::vector<SamplerKey> samplers;
    std::vector<uint8_t> arena;
    // When BVE began this frame: our Present of the frame before returned (nowSec). Set by the device at Present,
    // not part of what is recorded. The time the camera tracker goes by (UeLink::finishFrame).
    double tBegin = 0;

    void clear() {
        cmds.clear();
        passes.clear();
        draws.clear();
        pipes.clear();
        samplers.clear();
        arena.clear();
    }

    uint32_t arenaPush(const void* data, size_t bytes) {
        size_t off = (arena.size() + 15) & ~size_t(15);
        arena.resize(off + bytes);
        if (data) memcpy(arena.data() + off, data, bytes);
        return (uint32_t)off;
    }
};

// ---- D3D9 resources mirrored into D3D12 ----
enum class ResKind : uint8_t { VB, IB, Tex };

struct MirrorRes {
    uint64_t id = 0;
    ResKind kind = ResKind::VB;
    D3DPOOL pool = D3DPOOL_DEFAULT;
    DWORD usage = 0;
    UINT bytes = 0;                  // buffers
    D3DFORMAT format = D3DFMT_UNKNOWN;  // the creation format: index format (IB), texture format (Tex), unknown (VB)
    bool dirty = true;
    bool failed = false;
    // Buffers in the default pool cannot be read back. The application writes into "shadow"
    // instead (copied to the real buffer on Unlock), and draws take their data from it.
    std::vector<uint8_t>* shadow = nullptr;
    void* lockPtr = nullptr;
    UINT lockOff = 0, lockSize = 0;
    // D3D12 side, owned by the Renderer
    ::ID3D12Resource* res = nullptr;
    uint64_t gpuVA = 0;
    uint32_t srv = UINT32_MAX;
    uint32_t state = 0;  // current D3D12_RESOURCE_STATES
    uint32_t version = 0;   // incremented on every upload (invalidates ray-tracing geometry)
    // Renderer frame in which a draw last asked for the copy, and its size on the graphics card. While
    // the Unreal Engine application draws the scene, copies nothing has asked for in a long time are
    // given back (they are made again on demand, see Renderer::sweepMirrors).
    uint64_t lastUsedFrame = 0;
    uint64_t gpuBytes = 0;
    // Incremented whenever the application writes to it. (What goes to the Unreal Engine side is
    // keyed by this, not by `version`: an upload on our side - switching to our own renderer for a
    // frame, a comparison - is no change of contents, and re-sent everything.)
    uint32_t content = 0;
    // Textures: some texels are not fully opaque (8-bit alpha below 250, a DXT block with alpha, and always for
    // A1R5G5B5, A4R4G4B4, A8L8, A8; rowHasAlpha in renderer12.cpp). Set when level 0 is uploaded; true until then.
    bool hasAlpha = true;
    Tag tag;                // the file it came from (common.h, tagOf), from the D3DX call that created it
};

namespace mirror {
void onCreated(IDirect3DResource9* r, ResKind kind, D3DPOOL pool, DWORD usage, UINT bytes, D3DFORMAT fmt);
MirrorRes* find(void* p);
void markDirty(void* p);
void markSurfaceDirty(IDirect3DSurface9* s);
void setDestroyHandler(void (*fn)(MirrorRes&, void* ctx), void* ctx);
void forEach(void (*fn)(MirrorRes&, void* ctx), void* ctx);
uint32_t takeUnlockCount();  // number of app Unlock calls since the last call

// While alive on this thread, Lock/Unlock done by BveLightUE itself does not mark resources dirty.
struct InternalScope {
    InternalScope();
    ~InternalScope();
};
}  // namespace mirror

}  // namespace bl
