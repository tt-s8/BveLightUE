#pragma once
#include "common.h"
#include "recorder.h"
#include "renderer12.h"
#include "title.h"

#include <memory>
#include <unordered_map>
#include <unordered_set>

class Direct3D9Proxy;

// A picture as a 24-bit BMP file (devicetest.cpp): px holds w * h pixels 0xXXRRGGBB, the top row first
void writeBmp(const std::wstring& path, const std::vector<uint32_t>& px, UINT w, UINT h);

// Per-frame counters (Phase 0 statistics)
struct FrameCounters {
    uint32_t dip = 0, dp = 0, dpup = 0, dipup = 0;
    uint32_t drawPersp = 0, drawOrtho = 0, drawZOff = 0, drawZWriteOff = 0;
    uint32_t drawAlphaBlend = 0, drawAlphaTest = 0, drawLightingOff = 0, drawFog = 0;
    uint32_t clears = 0, clearsZ = 0, projChanges = 0, viewChanges = 0;
    uint32_t dipTaggedMesh = 0, texDraws = 0, texTagged = 0;
    uint32_t uniqueMesh = 0, uniqueVB = 0;
    uint32_t behindCamera = 0, worldIdentity = 0;
    float maxViewZ = 0.0f;
};

class DeviceProxy final : public IDirect3DDevice9 {
public:
    DeviceProxy(IDirect3DDevice9* real, Direct3D9Proxy* d3d, const D3DPRESENT_PARAMETERS* pp, DWORD flags, HWND focus);
    ~DeviceProxy();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return real_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override;

    // IDirect3DDevice9 (vtable order)
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return real_->TestCooperativeLevel(); }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override { return real_->GetAvailableTextureMem(); }
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return real_->EvictManagedResources(); }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** out) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* c) override { return real_->GetDeviceCaps(c); }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT sc, D3DDISPLAYMODE* m) override { return real_->GetDisplayMode(sc, m); }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* p) override { return real_->GetCreationParameters(p); }
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT x, UINT y, IDirect3DSurface9* s) override { return real_->SetCursorProperties(x, y, s); }
    void STDMETHODCALLTYPE SetCursorPosition(int x, int y, DWORD f) override { real_->SetCursorPosition(x, y, f); }
    BOOL STDMETHODCALLTYPE ShowCursor(BOOL b) override;
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pp, IDirect3DSwapChain9** sc) override { return real_->CreateAdditionalSwapChain(pp, sc); }
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT i, IDirect3DSwapChain9** sc) override { return real_->GetSwapChain(i, sc); }
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return real_->GetNumberOfSwapChains(); }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pp) override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT sc, UINT bb, D3DBACKBUFFER_TYPE t, IDirect3DSurface9** s) override { return real_->GetBackBuffer(sc, bb, t, s); }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT sc, D3DRASTER_STATUS* rs) override { return real_->GetRasterStatus(sc, rs); }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL b) override { return real_->SetDialogBoxMode(b); }
    void STDMETHODCALLTYPE SetGammaRamp(UINT sc, DWORD f, const D3DGAMMARAMP* r) override { real_->SetGammaRamp(sc, f, r); }
    void STDMETHODCALLTYPE GetGammaRamp(UINT sc, D3DGAMMARAMP* r) override { real_->GetGammaRamp(sc, r); }
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                            IDirect3DTexture9** tex, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT w, UINT h, UINT d, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                                  IDirect3DVolumeTexture9** tex, HANDLE* shared) override { return real_->CreateVolumeTexture(w, h, d, levels, usage, fmt, pool, tex, shared); }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                                IDirect3DCubeTexture9** tex, HANDLE* shared) override { return real_->CreateCubeTexture(edge, levels, usage, fmt, pool, tex, shared); }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
                                                 IDirect3DVertexBuffer9** vb, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                                IDirect3DIndexBuffer9** ib, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lockable,
                                                 IDirect3DSurface9** s, HANDLE* shared) override { return real_->CreateRenderTarget(w, h, fmt, ms, q, lockable, s, shared); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL discard,
                                                        IDirect3DSurface9** s, HANDLE* shared) override { return real_->CreateDepthStencilSurface(w, h, fmt, ms, q, discard, s, shared); }
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* src, const RECT* r, IDirect3DSurface9* dst, const POINT* p) override { bl::mirror::markSurfaceDirty(dst); return real_->UpdateSurface(src, r, dst, p); }
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* src, IDirect3DBaseTexture9* dst) override { bl::mirror::markDirty(dst); return real_->UpdateTexture(src, dst); }
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* rt, IDirect3DSurface9* dst) override { bl::mirror::markSurfaceDirty(dst); return real_->GetRenderTargetData(rt, dst); }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT sc, IDirect3DSurface9* dst) override { return real_->GetFrontBufferData(sc, dst); }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f) override { bl::mirror::markSurfaceDirty(dst); return real_->StretchRect(src, sr, dst, dr, f); }
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) override { bl::mirror::markSurfaceDirty(s); return real_->ColorFill(s, r, c); }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9** s, HANDLE* shared) override { return real_->CreateOffscreenPlainSurface(w, h, fmt, pool, s, shared); }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD i, IDirect3DSurface9* s) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD i, IDirect3DSurface9** s) override { return real_->GetRenderTarget(i, s); }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* s) override { return real_->SetDepthStencilSurface(s); }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** s) override { return real_->GetDepthStencilSurface(s); }
    HRESULT STDMETHODCALLTYPE BeginScene() override;
    HRESULT STDMETHODCALLTYPE EndScene() override;
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) override { return real_->GetTransform(s, m); }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) override;
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* vp) override;
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* vp) override { return real_->GetViewport(vp); }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* m) override;
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* m) override { return real_->GetMaterial(m); }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD i, const D3DLIGHT9* l) override;
    HRESULT STDMETHODCALLTYPE GetLight(DWORD i, D3DLIGHT9* l) override { return real_->GetLight(i, l); }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD i, BOOL b) override;
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD i, BOOL* b) override { return real_->GetLightEnable(i, b); }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD i, const float* p) override { return real_->SetClipPlane(i, p); }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD i, float* p) override { return real_->GetClipPlane(i, p); }
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD* v) override { return real_->GetRenderState(s, v); }
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** sb) override;
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** sb) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* cs) override { return real_->SetClipStatus(cs); }
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* cs) override { return real_->GetClipStatus(cs); }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD st, IDirect3DBaseTexture9** t) override { return real_->GetTexture(st, t); }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD st, IDirect3DBaseTexture9* t) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD* v) override { return real_->GetTextureStageState(st, t, v); }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD v) override;
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD* v) override { return real_->GetSamplerState(s, t, v); }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* passes) override { return real_->ValidateDevice(passes); }
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT p, const PALETTEENTRY* e) override { return real_->SetPaletteEntries(p, e); }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT p, PALETTEENTRY* e) override { return real_->GetPaletteEntries(p, e); }
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT p) override { return real_->SetCurrentTexturePalette(p); }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* p) override { return real_->GetCurrentTexturePalette(p); }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* r) override { return real_->SetScissorRect(r); }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* r) override { return real_->GetScissorRect(r); }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL b) override { return real_->SetSoftwareVertexProcessing(b); }
    BOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return real_->GetSoftwareVertexProcessing(); }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float n) override { return real_->SetNPatchMode(n); }
    float STDMETHODCALLTYPE GetNPatchMode() override { return real_->GetNPatchMode(); }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE pt, UINT startVertex, UINT primCount) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE pt, INT baseVertex, UINT minIndex, UINT numVertices,
                                                   UINT startIndex, UINT primCount) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE pt, UINT primCount, const void* data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE pt, UINT minIndex, UINT numVertices, UINT primCount,
                                                     const void* indexData, D3DFORMAT indexFmt, const void* vertexData,
                                                     UINT stride) override;
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT src, UINT dst, UINT count, IDirect3DVertexBuffer9* vb,
                                              IDirect3DVertexDeclaration9* decl, DWORD flags) override { return real_->ProcessVertices(src, dst, count, vb, decl, flags); }
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** d) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* d) override;
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** d) override { return real_->GetVertexDeclaration(d); }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* fvf) override { return real_->GetFVF(fvf); }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* fn, IDirect3DVertexShader9** s) override { return real_->CreateVertexShader(fn, s); }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* s) override;
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** s) override { return real_->GetVertexShader(s); }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT r, const float* d, UINT n) override { return real_->SetVertexShaderConstantF(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT r, float* d, UINT n) override { return real_->GetVertexShaderConstantF(r, d, n); }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT r, const int* d, UINT n) override { return real_->SetVertexShaderConstantI(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT r, int* d, UINT n) override { return real_->GetVertexShaderConstantI(r, d, n); }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT r, const BOOL* d, UINT n) override { return real_->SetVertexShaderConstantB(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT r, BOOL* d, UINT n) override { return real_->GetVertexShaderConstantB(r, d, n); }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT s, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT s, IDirect3DVertexBuffer9** vb, UINT* offset, UINT* stride) override { return real_->GetStreamSource(s, vb, offset, stride); }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT s, UINT d) override { return real_->SetStreamSourceFreq(s, d); }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT s, UINT* d) override { return real_->GetStreamSourceFreq(s, d); }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* ib) override;
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ib) override { return real_->GetIndices(ib); }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* fn, IDirect3DPixelShader9** s) override { return real_->CreatePixelShader(fn, s); }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* s) override;
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** s) override { return real_->GetPixelShader(s); }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT r, const float* d, UINT n) override { return real_->SetPixelShaderConstantF(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT r, float* d, UINT n) override { return real_->GetPixelShaderConstantF(r, d, n); }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT r, const int* d, UINT n) override { return real_->SetPixelShaderConstantI(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT r, int* d, UINT n) override { return real_->GetPixelShaderConstantI(r, d, n); }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT r, const BOOL* d, UINT n) override { return real_->SetPixelShaderConstantB(r, d, n); }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT r, BOOL* d, UINT n) override { return real_->GetPixelShaderConstantB(r, d, n); }
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT h, const float* segs, const D3DRECTPATCH_INFO* info) override { return real_->DrawRectPatch(h, segs, info); }
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT h, const float* segs, const D3DTRIPATCH_INFO* info) override { return real_->DrawTriPatch(h, segs, info); }
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT h) override { return real_->DeletePatch(h); }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE t, IDirect3DQuery9** q) override { return real_->CreateQuery(t, q); }

private:
    void initTrackedState();
    void onDraw(const char* kind, bool indexed, bool userPtr, D3DPRIMITIVETYPE pt, INT baseVertex, UINT minIndex,
                UINT numVertices, UINT startIndex, UINT primCount, UINT upStride);
    void endFrameStats(double frameMs, double workMs);
    void dump(const char* fmt, ...);
    std::string texLabel(IDirect3DBaseTexture9* t);
    std::string vbLabel(IDirect3DVertexBuffer9* vb);

    // recording for the D3D12 renderer
    void recordDraw(D3DPRIMITIVETYPE pt, UINT primCount, bool indexed, INT baseVertex, UINT start, const void* upVtx,
                    UINT upVtxCount, UINT upStride, const void* upIdx, D3DFORMAT upIdxFmt, UINT minIndex = 0,
                    UINT numVertices = 0);
    void recordClear(DWORD flags, D3DCOLOR color, float z, DWORD stencil);
    uint32_t currentPass();
    bl::VertexLayout currentLayout(UINT stride);
    void updateBackBufferSize();
    bool dropLostRenderer();  // the Direct3D 12 device was removed: back to Direct3D 9 output (true = dropped now)
    void runCompare();
    void runExport();
    bool captureD3D9(std::vector<uint32_t>& out, UINT& w, UINT& h);
    void beginNextFrame();
    void startDump();
    // bvelightue.ini changed while BVE runs (settingsReload): applies what differs from `before`
    void applySettings(const bl::Config& before);
    void pushRendererStrengths();  // config() -> the renderer's shadow / post-processing strengths
    // The vehicle's wiper for the rain on the glass ([Glass] Wiper = auto): which needles of the vehicle's panel
    // file draw it and so which image files are its parts (Renderer::setGlassWiperImages), set up after each
    // scenario load and when the settings change.
    void updateVehicleWiper(double now);
    // ... in Wiper = auto, once the vehicle's plugins are loaded: the needles, their images, the log line (serial: the load)
    void setUpVehicleWiper(uint32_t serial, bool called);
    void readVehiclePanelOnce(uint32_t serial);
    // the panel's place for the rain on the glass (Renderer::setGlassPanel), once per load (glassPanelScn_: the load
    // it was set up for)
    void setUpGlassPanel(uint32_t serial);
    uint32_t glassPanelScn_ = UINT32_MAX;

public:
    // Called by the state block wrapper after it changed device state behind our back.
    void onStateBlockApplied() { initTrackedState(); }

private:
    IDirect3DDevice9* real_;
    Direct3D9Proxy* d3d_;
    HWND hwnd_ = nullptr;
    bool windowed_ = true;  // false in exclusive full screen: Direct3D 9 output only (constructor, Reset)

    // tracked state (pointers are identities only; not AddRef'd)
    D3DMATRIX world_{}, view_{}, proj_{};
    DWORD rs_[256]{};
    DWORD tss_[8][33]{};
    DWORD ss_[8][14]{};
    D3DMATERIAL9 material_{};
    D3DLIGHT9 lights_[8]{};
    bool lightSet_[8]{}, lightOn_[8]{};
    D3DVIEWPORT9 viewport_{};
    IDirect3DBaseTexture9* tex_[8]{};
    IDirect3DVertexBuffer9* vb0_ = nullptr;
    UINT vbOffset_ = 0, vbStride_ = 0;
    IDirect3DIndexBuffer9* ib_ = nullptr;
    DWORD fvf_ = 0;
    IDirect3DVertexDeclaration9* decl_ = nullptr;
    bool shaderVS_ = false, shaderPS_ = false;
    bool recordingStateBlock_ = false;

    // D3D12 path
    bl::Renderer::Ptr renderer_;
    bl::FrameRecord rec_;
    std::unordered_map<void*, bl::VertexLayout> declCache_;
    bool renderOn_ = false;      // D3D12 output shown instead of D3D9 (changes only between frames)
    bool recording_ = false;     // draws of this frame are recorded
    bool forwardDraws_ = true;   // draws of this frame also go to the real D3D9 device
    bool compareFrame_ = false;  // this frame is rendered by both and compared
    bool compareRequested_ = false;
    bool passDirty_ = true;
    int compareIndex_ = 0;
    uint64_t sceneFrames_ = 0;
    bool toggleWasDown_ = false, compareWasDown_ = false;
    bool shadowOn_ = false, shadowWasDown_ = false;
    bool shotRequested_ = false;  // the picture of the next frame shown by Direct3D 12 is saved for the tests ([Test] keys)
    std::wstring shotSuffix_;  // the file name's end for the next shotRequested_ (empty: "_shadow")
    double shotLastLoc_ = -1e18;
    bool postOn_ = false, postWasDown_ = false;
    std::unique_ptr<bl::UeLink> ue_;
    bool headlightWasDown_ = false, highBeamWasDown_ = false;
    uint64_t ueShown_ = 0, ueLagSum_ = 0;
    double r12MsMax_ = 0, r12PresentMax_ = 0, ueSubmitMax_ = 0;
    uint64_t rtInstances_ = 0, rtBlasBuilt_ = 0;
    bool exportRequested_ = false, exportFrame_ = false, exportWasDown_ = false;
    int exportIndex_ = 0;
    int recWarnBudget_ = 20;
    double r12MsSum_ = 0;
    // time inside the hooks, measured on every Nth frame when [Phase0] HookProfileEvery asks for it (device.cpp, PROF)
    enum { P_ONDRAW, P_RECORD, P_DRAWFWD, P_WORLD, P_MATERIAL, P_TEXTURE, P_STREAM, P_INDICES, P_RS, P_OTHER, P_COUNT };
    bool prof_ = false;
    // The statistics of the draws (onDraw: kinds of draws, how many different meshes, tags) are for
    // the log only and cost milliseconds a frame on a route with many draws (two hash sets and two tag
    // lookups per draw): they are taken only when [Phase0] DrawStatsEvery asks for them (off by
    // default), and while a dump runs.
    bool drawStats_ = false;
    float worldForIT_[16] = {};   // the world matrix worldIT_ was made from (one object is several draws)
    float worldIT_[16] = {};
    bool worldITValid_ = false;
    // the vertex layout of the last recorded draw and what it was made from
    bool layoutKeyValid_ = false;
    DWORD layoutKeyFvf_ = 0;
    IDirect3DVertexDeclaration9* layoutKeyDecl_ = nullptr;
    UINT layoutKeyStride_ = 0;
    bl::VertexLayout layoutCur_{};
    uint16_t layoutCurId_ = 0;
    uint64_t profTicks_[P_COUNT] = {};
    uint32_t profCalls_[P_COUNT] = {};
    uint32_t profFrames_ = 0;
    uint64_t profFrameTsc_ = 0;
    double profTicksPerMs_ = 0;
    int hitchBudget_ = 400;
    double glassMsSum_ = 0;  // CPU time of the rain on the glass
    double glassGpuMsSum_ = 0;  // ... and GPU time of its pass
    // the scenario whose clock the glass runs on (UeLink::scenarioSerial) and the plugin's calls when it was loaded
    uint32_t glassAtsScn_ = UINT32_MAX, glassAtsCallsAtLoad_ = 0;
    // updateVehicleWiper: set up for this scenario (UeLink::scenarioSerial; UINT32_MAX: not yet) and wiper mode
    uint32_t wiperScn_ = UINT32_MAX;
    int wiperMode_ = -1;
    bool wiperAgain_ = false;       // the settings changed: set up anew
    bool wiperPending_ = false;     // waiting for the ATS plugin's first call after the load (its plugins are loaded then)
    double wiperSince_ = 0;
    uint32_t wiperCalls_ = 0;       // AtsClock::calls at the load
    uint32_t wiperReadScn_ = UINT32_MAX;  // the scenario the vehicle's panel file was read for (once per load)
    bl::VehiclePanel wiperVehPanel_;
    std::wstring wiperPanelSetting_;  // [Glass] WiperPanel as last read
    uint64_t r12Uploads_ = 0, r12UploadBytes_ = 0, r12Skipped_ = 0, unlocks_ = 0;

    // frame statistics
    FrameCounters cur_{};
    std::unordered_set<uint64_t> meshKeys_;
    std::unordered_set<void*> vbKeys_;
    uint64_t frameIndex_ = 0;
    uint32_t sceneCount_ = 0;
    double lastPresentEnd_ = 0.0;
    double prevFrameEnd_ = -1.0;  // where the last frame's length was measured in Present (< 0: none yet)
    double intervalStart_ = 0.0;
    TitleState title_;
    bool lightLogged_ = false;  // the first SetLight of this device is logged

    // Automated test aids ([Test] keys, beginNextFrame). Per device: a device made anew starts them
    // again (they were function-local statics once, review 2026-12-04 P8).
    struct AutoTest {
        int atSec = 0;                // [Test] AutoAtSec, read when the device is made
        int toggleFrame = 0;          // [Test] AutoToggleFrame, likewise
        std::vector<double> shotAtM;  // [Test] ShotAtM, likewise
        bool fgDump = false;          // [Test] FgDump: with each such picture, frame generation's inputs to a file
        bool glassDump = false;       // [Test] GlassDump: ... and the water on the glass
        std::vector<double> shotAtSec;  // [Test] ShotAtSec: pictures at these seconds after the scene began ...
        size_t shotSecDone = 0;         // ... of them taken
        double sceneStart = 0;        // AutoAtSec, ShotAtSec: when the scene began
        uint64_t atFrame = 0;         // AutoAtSec: the scene frame it was reached at
        int shotCount = 0;
        bool shadowDone = false, toggleDone = false, compareDone = false, exportDone = false;
    } autoTest_;

    struct Accum {
        uint64_t frames = 0, statFrames = 0;
        double statDip = 0;
        double frameMsSum = 0, frameMsMax = 0, workMsSum = 0, workMsMax = 0;
        double dip = 0, dp = 0, dpup = 0, dipup = 0, persp = 0, ortho = 0, zoff = 0;
        double clears = 0, proj = 0, view = 0, uniqueMesh = 0, uniqueVB = 0;
        double taggedMesh = 0, texDraws = 0, texTagged = 0, behind = 0, worldIdentity = 0;
        double maxViewZ = 0;
    } acc_{};

    // frame dump
    bool keyWasDown_ = false;
    FILE* dumpFile_ = nullptr;
    int dumpIndex_ = 0;
    uint32_t dumpSeq_ = 0;
};
