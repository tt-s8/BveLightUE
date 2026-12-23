// IDirect3DDevice9 wrapper: tracks state, collects statistics and frame dumps (Phase 0),
// records the frame for the D3D12 renderer and decides which of the two is shown (Phase 1).
#include "device.h"
#include "d3d9proxy.h"
#include "scenario.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <intrin.h>
#include <map>

using namespace bl;

namespace {

bool isIdentity(const D3DMATRIX& m) {
    const float* f = &m._11;
    for (int i = 0; i < 16; ++i) {
        float expect = (i % 5 == 0) ? 1.0f : 0.0f;
        if (std::fabs(f[i] - expect) > 1e-6f) return false;
    }
    return true;
}

// Orthographic projections have _34 == 0 and _44 == 1; perspective has _34 != 0, _44 == 0.
bool isOrtho(const D3DMATRIX& p) { return std::fabs(p._34) < 1e-6f && std::fabs(p._44 - 1.0f) < 1e-6f; }

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

const char* primName(D3DPRIMITIVETYPE t) {
    switch (t) {
    case D3DPT_POINTLIST: return "POINTS";
    case D3DPT_LINELIST: return "LINES";
    case D3DPT_LINESTRIP: return "LINESTRIP";
    case D3DPT_TRIANGLELIST: return "TRILIST";
    case D3DPT_TRIANGLESTRIP: return "TRISTRIP";
    case D3DPT_TRIANGLEFAN: return "TRIFAN";
    default: return "?";
    }
}

// vertices (or indices) a draw of primCount primitives reads
UINT vertexCountFor(D3DPRIMITIVETYPE pt, UINT primCount) {
    switch (pt) {
    case D3DPT_POINTLIST: return primCount;
    case D3DPT_LINELIST: return primCount * 2;
    case D3DPT_LINESTRIP: return primCount + 1;
    case D3DPT_TRIANGLELIST: return primCount * 3;
    default: return primCount + 2;  // strips and fans
    }
}

const char* rsName(D3DRENDERSTATETYPE s) {
    switch (s) {
    case D3DRS_ZENABLE: return "ZENABLE";
    case D3DRS_FILLMODE: return "FILLMODE";
    case D3DRS_SHADEMODE: return "SHADEMODE";
    case D3DRS_ZWRITEENABLE: return "ZWRITEENABLE";
    case D3DRS_ALPHATESTENABLE: return "ALPHATESTENABLE";
    case D3DRS_SRCBLEND: return "SRCBLEND";
    case D3DRS_DESTBLEND: return "DESTBLEND";
    case D3DRS_CULLMODE: return "CULLMODE";
    case D3DRS_ZFUNC: return "ZFUNC";
    case D3DRS_ALPHAREF: return "ALPHAREF";
    case D3DRS_ALPHAFUNC: return "ALPHAFUNC";
    case D3DRS_DITHERENABLE: return "DITHERENABLE";
    case D3DRS_ALPHABLENDENABLE: return "ALPHABLENDENABLE";
    case D3DRS_FOGENABLE: return "FOGENABLE";
    case D3DRS_SPECULARENABLE: return "SPECULARENABLE";
    case D3DRS_FOGCOLOR: return "FOGCOLOR";
    case D3DRS_FOGTABLEMODE: return "FOGTABLEMODE";
    case D3DRS_FOGSTART: return "FOGSTART";
    case D3DRS_FOGEND: return "FOGEND";
    case D3DRS_FOGDENSITY: return "FOGDENSITY";
    case D3DRS_RANGEFOGENABLE: return "RANGEFOGENABLE";
    case D3DRS_STENCILENABLE: return "STENCILENABLE";
    case D3DRS_TEXTUREFACTOR: return "TEXTUREFACTOR";
    case D3DRS_LIGHTING: return "LIGHTING";
    case D3DRS_AMBIENT: return "AMBIENT";
    case D3DRS_FOGVERTEXMODE: return "FOGVERTEXMODE";
    case D3DRS_COLORVERTEX: return "COLORVERTEX";
    case D3DRS_NORMALIZENORMALS: return "NORMALIZENORMALS";
    case D3DRS_DIFFUSEMATERIALSOURCE: return "DIFFUSEMATERIALSOURCE";
    case D3DRS_AMBIENTMATERIALSOURCE: return "AMBIENTMATERIALSOURCE";
    case D3DRS_EMISSIVEMATERIALSOURCE: return "EMISSIVEMATERIALSOURCE";
    case D3DRS_SCISSORTESTENABLE: return "SCISSORTESTENABLE";
    case D3DRS_MULTISAMPLEANTIALIAS: return "MULTISAMPLEANTIALIAS";
    case D3DRS_COLORWRITEENABLE: return "COLORWRITEENABLE";
    case D3DRS_BLENDOP: return "BLENDOP";
    case D3DRS_SEPARATEALPHABLENDENABLE: return "SEPARATEALPHABLENDENABLE";
    default: return nullptr;
    }
}

float asFloat(DWORD v) {
    float f;
    memcpy(&f, &v, sizeof f);
    return f;
}

void colorToFloat(D3DCOLOR c, float out[4]) {
    out[0] = ((c >> 16) & 255) / 255.0f;
    out[1] = ((c >> 8) & 255) / 255.0f;
    out[2] = (c & 255) / 255.0f;
    out[3] = ((c >> 24) & 255) / 255.0f;
}

// render states re-read from the device after state changes we cannot see
constexpr D3DRENDERSTATETYPE kTrackedRS[] = {
    D3DRS_ZENABLE, D3DRS_FILLMODE, D3DRS_SHADEMODE, D3DRS_ZWRITEENABLE, D3DRS_ALPHATESTENABLE, D3DRS_SRCBLEND,
    D3DRS_DESTBLEND, D3DRS_CULLMODE, D3DRS_ZFUNC, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ALPHABLENDENABLE,
    D3DRS_FOGENABLE, D3DRS_SPECULARENABLE, D3DRS_FOGCOLOR, D3DRS_FOGTABLEMODE, D3DRS_FOGSTART, D3DRS_FOGEND,
    D3DRS_FOGDENSITY, D3DRS_RANGEFOGENABLE, D3DRS_STENCILENABLE, D3DRS_TEXTUREFACTOR, D3DRS_LIGHTING, D3DRS_AMBIENT,
    D3DRS_FOGVERTEXMODE, D3DRS_COLORVERTEX, D3DRS_LOCALVIEWER, D3DRS_NORMALIZENORMALS, D3DRS_DIFFUSEMATERIALSOURCE,
    D3DRS_SPECULARMATERIALSOURCE, D3DRS_AMBIENTMATERIALSOURCE, D3DRS_EMISSIVEMATERIALSOURCE, D3DRS_COLORWRITEENABLE,
    D3DRS_BLENDOP, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_DEPTHBIAS, D3DRS_SCISSORTESTENABLE,
};

// render states that end up in the per-pass constant buffer
bool isPassRS(D3DRENDERSTATETYPE s) {
    switch (s) {
    case D3DRS_ALPHATESTENABLE: case D3DRS_ALPHAREF: case D3DRS_ALPHAFUNC: case D3DRS_FOGENABLE:
    case D3DRS_SPECULARENABLE: case D3DRS_FOGCOLOR: case D3DRS_FOGTABLEMODE: case D3DRS_FOGSTART:
    case D3DRS_FOGEND: case D3DRS_FOGDENSITY: case D3DRS_TEXTUREFACTOR: case D3DRS_LIGHTING: case D3DRS_AMBIENT:
    case D3DRS_FOGVERTEXMODE: case D3DRS_COLORVERTEX: case D3DRS_LOCALVIEWER: case D3DRS_NORMALIZENORMALS:
    case D3DRS_DIFFUSEMATERIALSOURCE: case D3DRS_AMBIENTMATERIALSOURCE: case D3DRS_EMISSIVEMATERIALSOURCE:
        return true;
    default:
        return false;
    }
}

constexpr D3DTEXTURESTAGESTATETYPE kTrackedTSS[] = {
    D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_COLORARG2, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
    D3DTSS_TEXCOORDINDEX, D3DTSS_TEXTURETRANSFORMFLAGS,
};

constexpr D3DSAMPLERSTATETYPE kTrackedSS[] = {
    D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_BORDERCOLOR, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER,
    D3DSAMP_MIPFILTER, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_MAXANISOTROPY,
};

// inverse transpose of the upper 3x3 (the cofactor matrix divided by the determinant)
void inverseTranspose3(const D3DMATRIX& w, float out[16]) {
    float a = w._11, b = w._12, c = w._13, d = w._21, e = w._22, f = w._23, g = w._31, h = w._32, i = w._33;
    float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    float D = -(b * i - c * h), E = a * i - c * g, F = -(a * h - b * g);
    float G = b * f - c * e, H = -(a * f - c * d), I = a * e - b * d;
    float det = a * A + b * B + c * C;
    float inv = (std::fabs(det) > 1e-20f) ? 1.0f / det : 0.0f;
    if (inv == 0.0f) {
        A = E = I = 1.0f;
        B = C = D = F = G = H = 0.0f;
        inv = 1.0f;
    }
    const float m[16] = {A * inv, B * inv, C * inv, 0, D * inv, E * inv, F * inv, 0, G * inv, H * inv, I * inv, 0, 0, 0, 0, 1};
    memcpy(out, m, sizeof m);
}

VertexLayout layoutFromFvf(DWORD fvf) {
    VertexLayout l;
    int off = 0;
    l.posOff = 0;
    switch (fvf & D3DFVF_POSITION_MASK) {
    case D3DFVF_XYZ: off = 12; break;
    case D3DFVF_XYZRHW: off = 16; l.posFloat4 = 1; break;
    case D3DFVF_XYZW: off = 16; break;
    case D3DFVF_XYZB1: off = 16; break;
    case D3DFVF_XYZB2: off = 20; break;
    case D3DFVF_XYZB3: off = 24; break;
    case D3DFVF_XYZB4: off = 28; break;
    case D3DFVF_XYZB5: off = 32; break;
    default: l.posOff = -1; break;
    }
    if (fvf & D3DFVF_NORMAL) { l.normalOff = (int16_t)off; off += 12; }
    if (fvf & D3DFVF_PSIZE) off += 4;
    if (fvf & D3DFVF_DIFFUSE) { l.colorOff = (int16_t)off; off += 4; }
    if (fvf & D3DFVF_SPECULAR) off += 4;
    if ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT) {
        // texture coordinate set 0; a 1-component set cannot be read as float2
        DWORD fmt0 = (fvf >> 16) & 3;
        if (fmt0 != D3DFVF_TEXTUREFORMAT1) l.uvOff = (int16_t)off;
    }
    return l;
}

VertexLayout layoutFromDecl(IDirect3DVertexDeclaration9* decl) {
    VertexLayout l;
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
    UINT n = 0;
    if (FAILED(decl->GetDeclaration(el, &n))) return l;
    for (UINT i = 0; i < n; ++i) {
        const D3DVERTEXELEMENT9& e = el[i];
        if (e.Stream != 0 || e.Stream == 0xFF) continue;
        if (e.Usage == D3DDECLUSAGE_POSITION && e.UsageIndex == 0 && (e.Type == D3DDECLTYPE_FLOAT3 || e.Type == D3DDECLTYPE_FLOAT4)) {
            l.posOff = (int16_t)e.Offset;
        } else if (e.Usage == D3DDECLUSAGE_POSITIONT && e.UsageIndex == 0 && e.Type == D3DDECLTYPE_FLOAT4) {
            l.posOff = (int16_t)e.Offset;
            l.posFloat4 = 1;
        } else if (e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0 && e.Type == D3DDECLTYPE_FLOAT3) {
            l.normalOff = (int16_t)e.Offset;
        } else if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex == 0 && e.Type == D3DDECLTYPE_D3DCOLOR) {
            l.colorOff = (int16_t)e.Offset;
        } else if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex == 0 &&
                   (e.Type == D3DDECLTYPE_FLOAT2 || e.Type == D3DDECLTYPE_FLOAT3 || e.Type == D3DDECLTYPE_FLOAT4)) {
            l.uvOff = (int16_t)e.Offset;
        }
    }
    return l;
}

// [Test] ShotAtM / ShotAtSec: numbers separated by commas, appended to `out` in their order (an empty item is
// left out; each item is read by _wtof)
void readTestNumbers(const wchar_t* key, std::vector<double>& out) {
    const std::wstring s = iniSetting(L"Test", key, L"");
    for (size_t at = 0; at < s.size();) {
        const size_t comma = s.find(L',', at);
        const std::wstring item = s.substr(at, comma == std::wstring::npos ? std::wstring::npos : comma - at);
        if (!item.empty()) out.push_back(_wtof(item.c_str()));
        if (comma == std::wstring::npos) break;
        at = comma + 1;
    }
}

// The start of the file names of a picture taken for the tests and of the dumps that go with it: the run's
// tag and the shot's own end (suffix: "_at<m>_<n>", "_t<s>"; empty for AutoShadowFrame / AutoAtSec: "_shadow")
std::wstring shotFileBase(const std::wstring& suffix) {
    return config().logDir + L"BveLightUE_" + config().runTag + (suffix.empty() ? std::wstring(L"_shadow") : suffix);
}

// A key held down now, asked only while the game window is in front and only for a key that is set (0: none)
bool keyHeld(bool foreground, int vk) { return foreground && vk && (GetAsyncKeyState(vk) & 0x8000) != 0; }

// The output's name in the log lines that tell which one is shown
const char* outputName(bool d3d12) { return d3d12 ? "Direct3D 12 (BveLightUE)" : "Direct3D 9 (original)"; }

// Wraps a state block so that we notice when it is applied (ID3DXSprite / ID3DXFont switch
// their whole render state this way, without calling the device's Set* methods).
class StateBlockProxy final : public IDirect3DStateBlock9 {
public:
    StateBlockProxy(IDirect3DStateBlock9* real, DeviceProxy* dev) : real_(real), dev_(dev) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DStateBlock9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return real_->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return real_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = real_->Release();
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** out) override {
        if (!out) return D3DERR_INVALIDCALL;
        dev_->AddRef();
        *out = dev_;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Capture() override { return real_->Capture(); }
    HRESULT STDMETHODCALLTYPE Apply() override {
        HRESULT hr = real_->Apply();
        dev_->onStateBlockApplied();
        return hr;
    }

private:
    IDirect3DStateBlock9* real_;
    DeviceProxy* dev_;
};

}  // namespace

DeviceProxy::DeviceProxy(IDirect3DDevice9* real, Direct3D9Proxy* d3d, const D3DPRESENT_PARAMETERS* pp, DWORD flags, HWND focus)
    : real_(real), d3d_(d3d) {
    d3d_->AddRef();
    hwnd_ = (pp && pp->hDeviceWindow) ? pp->hDeviceWindow : focus;
    windowed_ = pp ? pp->Windowed != FALSE : true;
    // D3D9 defaults, used when the device does not answer Get* queries (pure device)
    rs_[D3DRS_ZENABLE] = (pp && pp->EnableAutoDepthStencil) ? D3DZB_TRUE : D3DZB_FALSE;
    rs_[D3DRS_ZWRITEENABLE] = TRUE;
    rs_[D3DRS_CULLMODE] = D3DCULL_CCW;
    rs_[D3DRS_LIGHTING] = TRUE;
    rs_[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    rs_[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    rs_[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    rs_[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs_[D3DRS_COLORWRITEENABLE] = 0xF;
    rs_[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    rs_[D3DRS_FILLMODE] = D3DFILL_SOLID;
    D3DMATRIX id{};
    id._11 = id._22 = id._33 = id._44 = 1.0f;
    world_ = view_ = proj_ = id;
    initTrackedState();
    intervalStart_ = lastPresentEnd_ = nowSec();
    log("DeviceProxy created (pure=%d windowed=%d hwnd=%p)", (flags & D3DCREATE_PUREDEVICE) ? 1 : 0, windowed_ ? 1 : 0, (void*)hwnd_);

    if (config().rendererAvailable) {
        if (!windowed_) {
            log("r12: exclusive fullscreen is not supported yet - using Direct3D 9 output");
        } else if (flags & D3DCREATE_PUREDEVICE) {
            log("r12: pure device is not supported - using Direct3D 9 output");
        } else {
            IDirect3DSurface9* bb = nullptr;
            D3DSURFACE_DESC d{};
            if (SUCCEEDED(real_->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
                bb->GetDesc(&d);
                bb->Release();
            }
            auto r = Renderer::create();
            if (r->init(hwnd_, d.Width, d.Height)) renderer_ = std::move(r);
        }
    }
    renderOn_ = renderer_ && config().renderEnabled;
    shadowOn_ = renderer_ && renderer_->shadowsAvailable() && config().shadowEnabled;
    postOn_ = renderer_ && renderer_->postAvailable() && config().postEnabled;
    if (renderer_ && config().ueEnabled && !renderer_->ueAvailable())
        log("ue: the Unreal application is not started - BveLightUE's renderer cannot show its picture (see the r12 lines above)");
    if (renderer_ && config().ueEnabled && renderer_->ueAvailable()) {
        ue_ = std::make_unique<bl::UeLink>();
        if (ue_->start(renderer_->device(), real_, renderer_->width(), renderer_->height())) renderer_->setUeLink(ue_.get());
        else ue_.reset();
        if (ue_) ue_->headlight = (uint32_t)config().headlightStart;
    }
    pushRendererStrengths();
    // automated test aids ([Test]): read once per device (the others are in config())
    autoTest_.atSec = iniInt(L"Test", L"AutoAtSec", 0);
    autoTest_.toggleFrame = iniInt(L"Test", L"AutoToggleFrame", 0);
    {
        // ShotAtM=1200,3400: metres, as the ATS plugin is told
        readTestNumbers(L"ShotAtM", autoTest_.shotAtM);
        // FgDump=1: with each picture taken for the tests, frame generation's inputs go to a file next
        // to it (Renderer::fgDumpNext; src/BveLightUE/test/fg-reproject.py reads it)
        autoTest_.fgDump = iniInt(L"Test", L"FgDump", 0) != 0;
        if (renderer_) renderer_->fgKeepPrev = autoTest_.fgDump;
        // GlassDump=1: with each such picture, the water on the glass goes to a file next to it
        // (Renderer::glassDumpNext; src/BveLightUE/test/glass-dump.py reads it)
        autoTest_.glassDump = iniInt(L"Test", L"GlassDump", 0) != 0;
        // ShotAtSec=10,30,90: a picture at each of these seconds after the scenario started (named _t<s>), for
        // a train that stands, where ShotAtM never comes
        readTestNumbers(L"ShotAtSec", autoTest_.shotAtSec);
    }
    beginNextFrame();
}

// The strengths and ranges of shadows and post-processing, which the renderer reads every frame.
void DeviceProxy::pushRendererStrengths() {
    if (!renderer_) return;
    const Config& c = config();
    renderer_->shadowStrength = c.shadowStrength;
    renderer_->shadowAuto = c.shadowAuto;
    renderer_->shadowContrast = c.shadowContrast;
    renderer_->sunBoost = c.sunBoost;
    renderer_->skyBoost = c.skyBoost;
    renderer_->bloomAmount = c.bloomAmount;
    renderer_->aoStrength = c.aoStrength;
    renderer_->aoRange = c.aoRange;
}

DeviceProxy::~DeviceProxy() {
    if (dumpFile_) fclose(dumpFile_);
    renderer_.reset();
    log("DeviceProxy destroyed after %llu frames", (unsigned long long)frameIndex_);
    logFlush();
    d3d_->Release();
}

// Re-read the state we track from the real device. Device resets and state blocks
// change device state without going through the Set* calls.
void DeviceProxy::initTrackedState() {
    for (auto s : kTrackedRS) {
        DWORD v;
        if (SUCCEEDED(real_->GetRenderState(s, &v))) rs_[s] = v;
    }
    for (DWORD st = 0; st < 2; ++st)
        for (auto t : kTrackedTSS) {
            DWORD v;
            if (SUCCEEDED(real_->GetTextureStageState(st, t, &v))) tss_[st][t] = v;
        }
    for (auto t : kTrackedSS) {
        DWORD v;
        if (SUCCEEDED(real_->GetSamplerState(0, t, &v))) ss_[0][t] = v;
    }
    D3DMATRIX m;
    if (SUCCEEDED(real_->GetTransform(D3DTS_WORLD, &m))) world_ = m;
    if (SUCCEEDED(real_->GetTransform(D3DTS_VIEW, &m))) view_ = m;
    if (SUCCEEDED(real_->GetTransform(D3DTS_PROJECTION, &m))) proj_ = m;
    real_->GetMaterial(&material_);
    real_->GetViewport(&viewport_);
    for (DWORD i = 0; i < 8; ++i) {
        D3DLIGHT9 l{};
        BOOL on = FALSE;
        lightSet_[i] = SUCCEEDED(real_->GetLight(i, &l));
        if (lightSet_[i]) lights_[i] = l;
        lightOn_[i] = lightSet_[i] && SUCCEEDED(real_->GetLightEnable(i, &on)) && on;
    }
    for (DWORD i = 0; i < 8; ++i) {
        IDirect3DBaseTexture9* t = nullptr;
        if (SUCCEEDED(real_->GetTexture(i, &t))) {
            tex_[i] = t;
            if (t) t->Release();
        }
    }
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT off = 0, stride = 0;
    if (SUCCEEDED(real_->GetStreamSource(0, &vb, &off, &stride))) {
        vb0_ = vb, vbOffset_ = off, vbStride_ = stride;
        if (vb) vb->Release();
    }
    IDirect3DIndexBuffer9* ib = nullptr;
    if (SUCCEEDED(real_->GetIndices(&ib))) {
        ib_ = ib;
        if (ib) ib->Release();
    }
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (SUCCEEDED(real_->GetVertexDeclaration(&decl))) {
        decl_ = decl;  // also set (to an internal declaration) when the format was given as an FVF
        if (decl) decl->Release();
    }
    DWORD fvf = 0;
    if (SUCCEEDED(real_->GetFVF(&fvf))) fvf_ = fvf;
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(real_->GetVertexShader(&vs))) {
        shaderVS_ = vs != nullptr;
        if (vs) vs->Release();
    }
    IDirect3DPixelShader9* psh = nullptr;
    if (SUCCEEDED(real_->GetPixelShader(&psh))) {
        shaderPS_ = psh != nullptr;
        if (psh) psh->Release();
    }
    passDirty_ = true;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3DDevice9)) {
        *ppv = this;
        AddRef();
        return S_OK;
    }
    return real_->QueryInterface(riid, ppv);
}

ULONG STDMETHODCALLTYPE DeviceProxy::Release() {
    ULONG r = real_->Release();
    if (r == 0) delete this;
    return r;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::GetDirect3D(IDirect3D9** out) {
    if (!out) return D3DERR_INVALIDCALL;
    d3d_->AddRef();
    *out = d3d_;
    return D3D_OK;
}

// ---------------- dump helpers ----------------
void DeviceProxy::dump(const char* fmt, ...) {
    if (!dumpFile_) return;
    fprintf(dumpFile_, "%6u ", dumpSeq_++);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(dumpFile_, fmt, ap);
    va_end(ap);
    fputc('\n', dumpFile_);
}

std::string DeviceProxy::texLabel(IDirect3DBaseTexture9* t) {
    char buf[64];
    snprintf(buf, sizeof buf, "%p", (void*)t);
    std::string s = buf;
    if (const Tag* tag = tagOf(t)) s += std::string("[") + tagKindName(tag->kind) + ":" + narrow(tag->name) + "]";
    if (MirrorRes* m = mirror::find(t)) {
        char info[96];
        snprintf(info, sizeof info, "{pool=%d usage=0x%lX fmt=%d%s%s%s}", (int)m->pool, m->usage, (int)m->format,
                 m->dirty ? " dirty" : "", m->failed ? " FAILED" : "", m->res ? " mirrored" : "");
        s += info;
    } else if (t) {
        s += "{unregistered}";
    }
    return s;
}

std::string DeviceProxy::vbLabel(IDirect3DVertexBuffer9* vb) {
    char buf[64];
    snprintf(buf, sizeof buf, "%p", (void*)vb);
    std::string s = buf;
    if (const Tag* tag = tagOf(vb)) s += std::string("[") + tagKindName(tag->kind) + ":" + narrow(tag->name) + "]";
    return s;
}

static void dumpMatrix(FILE* f, const char* name, const D3DMATRIX& m) {
    if (!f) return;
    fprintf(f, "       %s = [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]\n",
            name, m._11, m._12, m._13, m._14, m._21, m._22, m._23, m._24,
            m._31, m._32, m._33, m._34, m._41, m._42, m._43, m._44);
}

// ---------------- resource creation ----------------
HRESULT STDMETHODCALLTYPE DeviceProxy::CreateTexture(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                                     IDirect3DTexture9** tex, HANDLE* shared) {
    SlowScope slow__(2);
    HRESULT hr = real_->CreateTexture(w, h, levels, usage, fmt, pool, tex, shared);
    if (SUCCEEDED(hr) && tex && *tex) {
        mirror::onCreated(*tex, ResKind::Tex, pool, usage, 0, fmt);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
                                                          IDirect3DVertexBuffer9** vb, HANDLE* shared) {
    SlowScope slow__(2);
    HRESULT hr = real_->CreateVertexBuffer(len, usage, fvf, pool, vb, shared);
    if (SUCCEEDED(hr) && vb && *vb) {
        mirror::onCreated(*vb, ResKind::VB, pool, usage, len, D3DFMT_UNKNOWN);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                                         IDirect3DIndexBuffer9** ib, HANDLE* shared) {
    SlowScope slow__(2);
    HRESULT hr = real_->CreateIndexBuffer(len, usage, fmt, pool, ib, shared);
    if (SUCCEEDED(hr) && ib && *ib) {
        mirror::onCreated(*ib, ResKind::IB, pool, usage, len, fmt);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateVertexDeclaration(const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** d) {
    HRESULT hr = real_->CreateVertexDeclaration(e, d);
    if (SUCCEEDED(hr) && d && *d) declCache_.erase(*d), layoutKeyValid_ = false;  // the address may have belonged to an older declaration
    return hr;
}

// ---------------- frame boundaries ----------------
void DeviceProxy::updateBackBufferSize() {
    if (!renderer_) return;
    IDirect3DSurface9* bb = nullptr;
    D3DSURFACE_DESC d{};
    if (SUCCEEDED(real_->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        bb->GetDesc(&d);
        bb->Release();
        renderer_->resize(d.Width, d.Height);
        dropLostRenderer();
    }
}

// The Direct3D 12 device was removed (driver reset or update, the card hung: Renderer::deviceLost).
// Nothing of it can be used again, so the Unreal link (its shared images belong to that device; the
// application is asked to end) and the renderer are given up, and BVE's own Direct3D 9 picture is
// shown for the rest of the session - the state of a start where the renderer could not be made.
// BVE started again brings Direct3D 12 back.
bool DeviceProxy::dropLostRenderer() {
    if (!renderer_ || !renderer_->deviceLost()) return false;
    log("r12: the Direct3D 12 device is lost - Unreal link and renderer closed, Direct3D 9 (original) output until BVE is started again");
    logFlush();
    renderer_->setUeLink(nullptr);
    ue_.reset();
    renderer_.reset();
    renderOn_ = shadowOn_ = postOn_ = false;
    compareFrame_ = compareRequested_ = exportFrame_ = exportRequested_ = false;
    shotRequested_ = false;
    recording_ = false;
    forwardDraws_ = true;
    log("r12: back on Direct3D 9 output");
    logFlush();
    return true;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::Reset(D3DPRESENT_PARAMETERS* pp) {
    if (pp) log("Reset %ux%u windowed=%d interval=0x%X", pp->BackBufferWidth, pp->BackBufferHeight, pp->Windowed, pp->PresentationInterval);
    HRESULT hr = real_->Reset(pp);
    log("  -> hr=0x%08lX", hr);
    dump("Reset hr=0x%08lX", hr);
    if (SUCCEEDED(hr)) {
        if (pp) {
            const bool wasWindowed = windowed_;
            windowed_ = pp->Windowed != FALSE;
            // BVE switched to or from exclusive full screen. Our picture is a child window of BVE's,
            // which an exclusive full-screen device covers: Direct3D 9's own output while it lasts, as
            // when the device is made full screen (constructor), and the setting again once windowed.
            // This frame's draws are not recorded yet, so its handling is decided anew here as well.
            if (renderer_ && windowed_ != wasWindowed) {
                renderOn_ = windowed_ && config().renderEnabled;
                recording_ = renderOn_ || compareFrame_ || exportFrame_;
                forwardDraws_ = !renderOn_ || compareFrame_;
                log("r12: %s - %s output", windowed_ ? "windowed again" : "exclusive fullscreen is not supported yet",
                    renderOn_ ? "Direct3D 12 (BveLightUE)" : "Direct3D 9 (original)");
            }
        }
        initTrackedState();
        updateBackBufferSize();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::BeginScene() {
    ++sceneCount_;
    dump("BeginScene (#%u in frame)", sceneCount_);
    return real_->BeginScene();
}

HRESULT STDMETHODCALLTYPE DeviceProxy::EndScene() {
    dump("EndScene");
    return real_->EndScene();
}

// Where the time goes inside the hooks (DeviceProxy::prof_): the processor's tick counter around a
// call, on every Nth frame only ([Phase0] HookProfileEvery; 0, the default, = never) - tens of thousands of draws
// with half a dozen state calls each make the clock itself count.
struct ProfScope {
    uint64_t* acc;
    uint64_t t0;
    ProfScope(bool on, uint64_t* a) : acc(on ? a : nullptr), t0(on ? __rdtsc() : 0) {}
    ~ProfScope() { if (acc) *acc += __rdtsc() - t0; }
};
#define PROF(k) ProfScope prof__##k(prof_, &profTicks_[k]); if (prof_) ++profCalls_[k]

namespace bl { void settingsFrame(); }  // clrhost.cpp

// VR display (docs/VR.md): BVE hides the mouse cursor on the driving screen. In VR the
// monitor picture is the operator's side screen (menus, settings), so the cursor must stay
// visible there: a hide request through Direct3D 9 is not forwarded, and Present undoes a
// Win32 hide while the pointer is over BVE's window. Non-VR behaviour is unchanged.
BOOL STDMETHODCALLTYPE DeviceProxy::ShowCursor(BOOL b) {
    return real_->ShowCursor(config().vrMode ? TRUE : b);
}

namespace {
void keepCursorVisible(HWND bveWindow) {
    if (!bveWindow) return;
    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    HWND over = WindowFromPoint(pt);
    if (!over || GetAncestor(over, GA_ROOT) != GetAncestor(bveWindow, GA_ROOT)) return;
    CURSORINFO ci{sizeof(ci)};
    if (GetCursorInfo(&ci) && !(ci.flags & CURSOR_SHOWING)) {
        for (int i = 0; i < 16 && ::ShowCursor(TRUE) < 0; ++i) {
        }
        if (!GetCursor()) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
}
}  // namespace

HRESULT STDMETHODCALLTYPE DeviceProxy::Present(const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    if (config().vrMode) keepCursorVisible(hwnd_);
    double tPresentCall = nowSec();
    double workMs = (tPresentCall - lastPresentEnd_) * 1000.0;  // CPU time of the frame, excluding the Present wait
    rec_.tBegin = lastPresentEnd_;
    dump("Present");

    HRESULT hr = D3D_OK;
    bool rendered12 = false;
    if (compareFrame_ && renderer_) {
        runCompare();
        rendered12 = true;
    } else if (renderOn_ && renderer_) {
        renderer_->shadows = shadowOn_;
        renderer_->post = postOn_;
        if (renderer_->glassMade()) {
            // Rain on the glass and the wipers live in the simulation's time: the scenario's clock, as BVE
            // hands it to the ATS plugin every frame, is the glass's (GlassBlade, glasswater.h) - it stands
            // while BVE is paused, and after a frame of any length it has moved on by what BVE's simulation
            // has. Without a plugin nothing tells the simulation's time, and the glass runs on the wall clock
            // - whether there is one is asked of this scenario: its plugin has been called since the scenario
            // was loaded, and a watched plugin is loaded now (the clock of a scenario before is not this one's).
            const AtsClock ac = atsClock();
            const uint32_t scn = ue_ ? ue_->scenarioSerial() : 0;
            if (scn != glassAtsScn_) glassAtsScn_ = scn, glassAtsCallsAtLoad_ = ac.calls;
            const bool clocked = ac.calls != glassAtsCallsAtLoad_ && atsPluginLoaded();
            renderer_->glassClock = clocked ? GlassClock::Scenario : GlassClock::Wall;
            renderer_->glassTime = clocked ? ac.timeMs / 1000.0 : tPresentCall;
            renderer_->glassResets = ac.inits;  // (a jump: the clock jumps with it, and that is no glass time)
            renderer_->glassSpeedKmh = ac.valid ? std::fabs(ac.speed) : 0.0f;
            renderer_->glassSkyOpen = ue_ ? ue_->skyOpen() : 1.0f;
            updateVehicleWiper(tPresentCall);
        }
        if (shotRequested_) {
            // automated runs: keep the shadowed image for inspection
            std::vector<uint32_t> img;
            if (autoTest_.fgDump)
                renderer_->fgDumpNext = shotFileBase(shotSuffix_) + L"_fg.bin";
            if (autoTest_.glassDump)
                renderer_->glassDumpNext = shotFileBase(shotSuffix_) + L"_glass.bin";
            renderer_->render(rec_, &img);
            if (!img.empty())
                writeBmp(shotFileBase(shotSuffix_) + L".bmp", img, renderer_->width(), renderer_->height());
            log("SHADOW image saved%s%s: instances=%u meshesBuilt=%u hdr=%d strength=%.2f r12 cpu=%.2f ms", shotSuffix_.empty() ? "" : " as ",
                narrow(shotSuffix_).c_str(), renderer_->lastRtInstances, renderer_->lastBlasBuilt, renderer_->lastHdr ? 1 : 0,
                renderer_->lastShadowStrength, renderer_->lastCpuMs);
            logFlush();
            shotRequested_ = false;
            shotSuffix_.clear();
        } else {
            renderer_->render(rec_, nullptr);
        }
        rendered12 = true;
    }
    // device removed in this frame: from here on as without a renderer (this frame's draws were not
    // forwarded to Direct3D 9, so the one picture presented below is the last one Direct3D 9 drew)
    if (rendered12 && dropLostRenderer()) rendered12 = false;
    if (exportFrame_) runExport();  // the record of this frame is cleared in beginNextFrame()
    // The view of the D3D12 output is shown or hidden only here, when the output selected for
    // this frame has a finished image. Switching it earlier shows one stale frame.
    if (!renderOn_) {
        if (renderer_) renderer_->setVisible(false);
        hr = real_->Present(src, dst, wnd, dirty);
    } else if (renderer_) {
        renderer_->setVisible(true);
    }
    if (rendered12) {
        r12MsSum_ += renderer_->lastCpuMs;
        glassMsSum_ += renderer_->lastGlassCpuMs;
        glassGpuMsSum_ += renderer_->lastGlassGpuMs;
        r12MsMax_ = std::max(r12MsMax_, renderer_->lastCpuMs);
        r12PresentMax_ = std::max(r12PresentMax_, renderer_->lastPresentMs);
        if (ue_) ueSubmitMax_ = std::max(ueSubmitMax_, ue_->lastSubmitMs);
        r12Uploads_ += renderer_->lastUploads;
        r12UploadBytes_ += renderer_->lastUploadBytes;
        r12Skipped_ += renderer_->lastSkipped;
        rtInstances_ += renderer_->lastRtInstances;
        if (renderer_->lastUe) {
            ++ueShown_;
            ueLagSum_ += renderer_->lastUeLag;
        }
        rtBlasBuilt_ += renderer_->lastBlasBuilt;
    }
    unlocks_ += mirror::takeUnlockCount();

    double tEnd = nowSec();
    if (prevFrameEnd_ < 0) prevFrameEnd_ = tEnd;  // this device's first frame
    double frameMs = (tEnd - prevFrameEnd_) * 1000.0;
    prevFrameEnd_ = tEnd;

    // A frame that took long: what it was made of. "work" is the time from the end of the last
    // Present to this one (BVE's own work with our hooks in it); the kinds are those of SlowCalls.
    if (frameMs > 80.0 && sceneFrames_ > 30 && hitchBudget_ > 0) {
        --hitchBudget_;
        const SlowCalls& sc = g_slowCalls;
        log("hitch: frame %.0f ms = work %.0f + present %.0f (render %.1f, of it the scene for the application %.1f) | in work: textures by D3DX %u in %.0f ms, "
            "meshes by D3DX %u in %.0f ms, Create* %u in %.1f ms, Unlock %u in %.1f ms | for the application %u in %.1f ms | draws %u",
            frameMs, workMs, (tEnd - tPresentCall) * 1000.0, rendered12 ? renderer_->lastCpuMs : 0.0, ue_ ? ue_->lastSubmitMs : 0.0, sc.n[0], sc.ms[0],
            sc.n[1], sc.ms[1], sc.n[2], sc.ms[2], sc.n[3], sc.ms[3], sc.n[4], sc.ms[4], cur_.dip + cur_.dp + cur_.dpup + cur_.dipup);
    }
    g_slowCalls = SlowCalls{};
    {
        // tick counter -> milliseconds, from this frame's own length; then the next frame's turn
        const uint64_t tsc = __rdtsc();
        if (prof_ && frameMs > 0.01) profTicksPerMs_ = (double)(tsc - profFrameTsc_) / frameMs, ++profFrames_;
        profFrameTsc_ = tsc;
        const int profEvery = config().hookProfileEvery, statsEvery = config().drawStatsEvery;
        prof_ = profEvery > 0 && frameIndex_ % (uint64_t)profEvery == (uint64_t)profEvery - 1;
        drawStats_ = statsEvery > 0 && frameIndex_ % (uint64_t)statsEvery == (uint64_t)statsEvery - 1;
    }
    endFrameStats(frameMs, workMs);
    if (ue_ && renderer_) ue_->paceCores(frameMs, renderer_->ueRepeats + renderer_->ueSkips);

    // finish a running dump
    if (dumpFile_) {
        fclose(dumpFile_);
        dumpFile_ = nullptr;
        log("frame dump #%d written", dumpIndex_);
        logFlush();
    }
    // start a dump of the next frame on hotkey (edge triggered)
    bool foreground = GetForegroundWindow() == GetAncestor(hwnd_, GA_ROOT);
    settingsFrame();  // BveLightUESettings.dll: its keys (settings window, borderless mode), BVE's settings window
    {
        // bvelightue.ini changed (the settings window saved, or an editor): the new values from the next frame on
        Config before;
        if (settingsReload(&before)) applySettings(before);
    }
    // Ctrl+Shift+F11 is the borderless key by default: the dump key ignores presses with both held
    bool down = foreground && config().dumpKey && (GetAsyncKeyState(config().dumpKey) & 0x8000) != 0 &&
                !((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000));
    if (down && !keyWasDown_) startDump();
    keyWasDown_ = down;

    initTrackedState();
    beginNextFrame();
    // (The automated compare no longer dumps its frame: 7.7 MB per run that nothing read, review
    // 2026-12-04 F2. The dump key still dumps a frame by hand.)
    lastPresentEnd_ = nowSec();
    return hr;
}

// Settings changed while BVE runs. Start states ([Render] / [Shadow] / [Post] Enabled, [UE] Headlight)
// act like their keys when the value changes; keys, strengths and limits are read every frame or are
// handed to the renderer here. What cannot change live is logged by settingsReload.
void DeviceProxy::applySettings(const Config& before) {
    const Config& c = config();
    if (renderer_ && windowed_ && c.renderEnabled != before.renderEnabled && renderOn_ != c.renderEnabled) {  // (not in exclusive full screen: Reset)
        renderOn_ = c.renderEnabled;
        log("output switched to %s (settings)", outputName(renderOn_));
    }
    if (renderer_ && c.shadowEnabled != before.shadowEnabled && renderer_->shadowsAvailable()) {
        shadowOn_ = c.shadowEnabled;
        log("shadows switched %s (settings)", shadowOn_ ? "on" : "off");
    }
    if (renderer_ && c.postEnabled != before.postEnabled && renderer_->postAvailable()) {
        postOn_ = c.postEnabled;
        log("HDR post-processing switched %s (settings)", postOn_ ? "on" : "off");
    }
    if (ue_ && c.headlightStart != before.headlightStart) {
        ue_->headlight = (uint32_t)c.headlightStart;
        log("head light switched %s (settings)", c.headlightStart == 0 ? "off" : c.headlightStart == 2 ? "on (high beam)" : "on (low beam)");
    }
    if (c.mute != before.mute && c.mute >= 0) setProcessMute(c.mute != 0);
    pushRendererStrengths();
    if (renderer_) renderer_->applySettings(before);  // frame rate, frame generation, its fps line, rain on the glass
    // the vehicle's wiper: [Glass] WiperPanel changed (a change of [Glass] Wiper shows by itself, updateVehicleWiper)
    if (iniSetting(L"Glass", L"WiperPanel", L"") != wiperPanelSetting_) wiperAgain_ = true;
    logFlush();
}

// The vehicle's wiper for the rain on the glass ([Glass] Wiper = auto; docs/WIPER_RESEARCH.md): the water is
// wiped where BVE draws the vehicle's wiper (Renderer::setGlassWiperImages, glassparts.h). BVE moves the wiper's
// needles by the plug-in's panel value, their Minimum / Maximum, NaturalFreq and DampingRatio before it draws
// them: none of that is read here. What is read is which needles of the vehicle's panel file (readVehiclePanel,
// panel.h) draw the wiper - their image files name the textures whose draws are the wiper's parts. The needles
// are those with the wiper's index (Subject = ats<N>), the first that applies:
//   1. [Glass] WiperPanel, else the scenario's BveLightUE.WiperPanel (a vehicle whose wiper needles are not
//      named so: every needle with that index).
//   2. The index of the panel's wiper needles (named so by an image or a comment: panel.cpp); of several,
//      the one a known wiper plugin of the vehicle names, then the one with the most needles, then the lowest.
//      Every needle with that index counts (one wiper drawn by several needles: arm and blade).
//   3. None: nothing wipes. A known plugin alone never gives the index (it only helps to choose in 2).
// Set up after each scenario load, at the ATS plugin's first call (its plugins are loaded by then: the hint of
// 2) or 3 s after the load without one, and again when [Glass] Wiper or WiperPanel change; the plug-in hints are
// looked for at each set-up, the panel file is read once per load (at the load: setUpGlassPanel needs it first).
void DeviceProxy::updateVehicleWiper(double now) {
    const uint32_t serial = ue_ ? ue_->scenarioSerial() : 0;
    const int mode = (int)renderer_->glassWiperMode();
    if (serial != wiperScn_ || mode != wiperMode_ || wiperAgain_) {
        // a scenario was loaded (another, or the same again), or the settings changed: the wiper anew (the
        // water on the glass and its window start anew in the renderer, in the frame that finds the load:
        // Renderer::newScenarioGlass)
        wiperScn_ = serial;
        wiperMode_ = mode;
        wiperAgain_ = false;
        wiperPanelSetting_ = iniSetting(L"Glass", L"WiperPanel", L"");
        wiperPending_ = true;
        wiperSince_ = now;
        wiperCalls_ = atsClock().calls;
        renderer_->resetGlassBlade();
        renderer_->setGlassWiperImages({}, {});
    }
    // (with the Unreal link no scenario is known before the first load: nothing to set up yet)
    if (!(ue_ && serial == 0) && glassPanelScn_ != serial) {
        glassPanelScn_ = serial;  // (once per load, in every wiper mode: the water rides with the panel in all)
        setUpGlassPanel(serial);
    }
    if (wiperPending_ && !(ue_ && serial == 0)) {
        const bool called = atsClock().calls != wiperCalls_;
        if (renderer_->glassWiperMode() == Renderer::WiperMode::On) {
            wiperPending_ = false;
            log("glass: our own wiper (a test tool, [Test] OwnWiper = 1) on its clock ([Test] OwnWiperSpeed), our blades drawn; the vehicle's wiper is not followed");
        } else if (renderer_->glassWiperMode() == Renderer::WiperMode::Off) {
            wiperPending_ = false;
            log("glass: wiper off: nothing wipes the drops");
        } else if (called || now - wiperSince_ > 3.0) {
            wiperPending_ = false;
            setUpVehicleWiper(serial, called);
        }
    }
}

// The vehicle's panel file, read once per load (at the load: the panel's place is needed from the first frame).
// The scenario's facts - its vehicle file among them - are taken once, in the frame the load is seen
// (UeLink::ensureScenario, when BVE has read the map and models: scenarioSerial() counts up there and scenario() is
// not changed again until the next load), so a vehicle file not known then stays not known for the load: reading
// again later would find the same.
void DeviceProxy::readVehiclePanelOnce(uint32_t serial) {
    if (wiperReadScn_ == serial) return;
    const ScenarioInfo noScenario{};
    wiperVehPanel_ = readVehiclePanel(ue_ ? ue_->scenario() : noScenario);
    wiperReadScn_ = serial;
}

// The panel's place for the rain on the glass (docs/GLASS_RAIN_DESIGN.md 2.2, glassparts.h), once per load in every
// wiper mode: [This]'s numbers, and the images whose draws tell where the panel lies on the screen in a frame
// (panelPlaceImages: none when [This] lacks Resolution or Center - then the water stays where the default view of
// the screen puts it, and the drawn wiper, whose poses are taken back through a reference draw, cannot wipe).
void DeviceProxy::setUpGlassPanel(uint32_t serial) {
    readVehiclePanelOnce(serial);
    const VehiclePanel& vp = wiperVehPanel_;
    const PanelThis& t = vp.panelThis;
    Renderer::GlassPanelSetup s;
    s.placed = t.placed;
    s.place.resolution = t.resolution, s.place.center[0] = t.center[0], s.place.center[1] = t.center[1];
    s.place.ranged[0] = t.ranged[0], s.place.ranged[1] = t.ranged[1];
    s.place.lo[0] = t.left, s.place.hi[0] = t.right, s.place.lo[1] = t.top, s.place.hi[1] = t.bottom;
    const PanelPlaceImages found = panelPlaceImages(
        t, vp.sections, [](const void* ctx, const std::wstring& written) { return panelImagePath(*static_cast<const VehiclePanel*>(ctx), written); }, &vp);
    for (const PanelPlaceImage& im : found.images) {
        char label[96];
        snprintf(label, sizeof label, "[%s] line %d", narrow(im.type).c_str(), im.line);
        s.images.push_back({im.path, std::string(label) + " " + narrow(im.written), im.x, im.y});
    }
    if (!t.placed)
        log("glass: the panel's place: [This] %s - BVE's format page gives no default for Resolution and Center, so the panel's pixels are not "
            "known: no reference draw is used, the water stays fixed to the screen (the default view), and the vehicle's drawn wiper cannot wipe "
            "(its parts' poses need the panel's place)",
            !t.found ? "not found" : "without Resolution or Center");
    else
        log("glass: the panel's place: [This] read (Resolution %g, Center %g,%g%s); %zu image(s) that tell where it lies on the screen ([PilotLamp], "
            "[DigitalNumber], [This]); %d left out as the image of more than one section, %d sections without a Location",
            t.resolution, t.center[0], t.center[1], t.ranged[0] && t.ranged[1] ? "" : t.ranged[0] ? ", no range down" : t.ranged[1] ? ", no range across" : ", no range",
            s.images.size(), found.shared, found.unplaced);
    renderer_->setGlassPanel(std::move(s));
}

// updateVehicleWiper in Wiper = auto, once its plugins are loaded: chooses the wiper's index, hands the images of
// its needles to the renderer, and writes the one log line of this load
void DeviceProxy::setUpVehicleWiper(uint32_t serial, bool called) {
    const ScenarioInfo noScenario{};
    const ScenarioInfo& scn = ue_ ? ue_->scenario() : noScenario;
    readVehiclePanelOnce(serial);
    // the plug-in hints now, not at the load: the modules loaded in the vehicle's folder are one of them, and the
    // plug-ins are loaded by the first ATS call (or 3 s after the load without one)
    const WiperHints wiperHints = findWiperPlugins(scn);
    const VehiclePanel& vp = wiperVehPanel_;
    std::vector<int> hinted;
    std::string plugins;
    for (const WiperHint& h : wiperHints.found) {
        for (const WiperOutput& o : h.outputs) hinted.push_back(o.panel);
        plugins += (plugins.empty() ? "" : "; ") + h.text;
    }
    plugins = wiperHints.found.empty() ? "no known wiper plug-in (" + wiperHints.note + ")"
                                        : "known wiper plug-ins: " + plugins + " (" + wiperHints.note + ")";
    const std::string panelFile = vp.path.empty() ? std::string("none") : narrow(vp.path);
    // (without its plug-in the wiper's needles stand: BVE draws them where they rest)
    const char* notCalled = called ? "" : "; the vehicle's ATS plug-in has not been called (none?)";

    // the index: the settings, else the panel's wiper needles
    int index = -1;
    std::string why;
    const std::wstring& ws = wiperPanelSetting_;
    wchar_t* end = nullptr;
    const long given = ws.empty() ? -1 : wcstol(ws.c_str(), &end, 10);
    if (!ws.empty() && (end == ws.c_str() || *end != 0 || given > 255)) {
        log("glass: [Glass] WiperPanel = %s is not a panel index (0..255, empty = not given): not used", narrow(ws).c_str());
    } else if (given >= 0) {
        index = (int)given;
        why = "[Glass] WiperPanel";
    }
    if (index < 0 && scn.wiperPanel >= 0) {
        index = scn.wiperPanel;
        why = "the scenario's BveLightUE.WiperPanel";
    }
    const WiperChoice c = chooseWiperIndex(vp.needles, hinted);
    if (index >= 0 && !c.candidates.empty()) {
        why += " (the panel's own wiper indices:";
        for (int i : c.candidates) why += " ats" + std::to_string(i);
        why += ")";
    }
    if (index < 0) {
        if (c.index < 0) {
            std::string reason;
            if (!vp.read) reason = vp.note;
            else if (vp.needles.empty()) reason = "the panel file " + panelFile + " has no [Needle] with Subject = ats<N>";
            else reason = "none of the " + std::to_string(vp.needles.size()) + " needles with an ats subject in the panel file " + panelFile +
                          " is named the wiper (image or comment)";
            if (!wiperHints.found.empty())
                log("glass: wiper auto: no wiper drawn - %s: the vehicle has a known wiper plug-in (%s) but its panel draws no wiper needle; "
                    "give [Glass] WiperPanel = <N> when its needles with Subject = ats<N> draw the wiper - nothing wipes the drops%s",
                    reason.c_str(), plugins.c_str(), notCalled);
            else
                log("glass: wiper auto: no wiper drawn - %s; %s - nothing wipes the drops%s", reason.c_str(), plugins.c_str(), notCalled);
            return;
        }
        index = c.index;
        why = c.why;
    }

    // the parts: every image of every needle with that index (day and night image of one needle are one part
    // where BVE draws both at the same pose)
    std::vector<Renderer::GlassWiperImage> images;
    std::vector<std::pair<uint32_t, uint32_t>> dayNight;
    std::string needles;
    int count = 0;
    auto imageOf = [&](const std::wstring& written) -> int32_t {
        const std::wstring path = panelImagePath(vp, written);
        if (path.empty()) return -1;
        for (size_t i = 0; i < images.size(); ++i)
            if (images[i].path == path) return (int32_t)i;
        images.push_back({path, narrow(written)});
        return (int32_t)images.size() - 1;
    };
    for (const PanelNeedle& n : vp.needles) {
        if (n.index != index) continue;
        ++count;
        const int32_t day = imageOf(n.daytimeImage), night = imageOf(n.nighttimeImage);
        if (day >= 0 && night >= 0 && day != night) dayNight.push_back({(uint32_t)day, (uint32_t)night});
        char buf[96];
        snprintf(buf, sizeof buf, "%sline %d: ", needles.empty() ? "" : "; ", n.line);
        needles += buf;
        needles += day >= 0 ? images[day].name : std::string("no DaytimeImage");
        if (night >= 0) needles += " / night " + images[night].name;
    }
    if (images.empty()) {
        log("glass: wiper auto: no wiper drawn - %s (from %s) has no needle with an image in the panel file %s (%s); %s - nothing wipes the drops%s",
            ("ats" + std::to_string(index)).c_str(), why.c_str(), panelFile.c_str(), vp.read ? "read" : vp.note.c_str(), plugins.c_str(), notCalled);
        return;
    }
    log("glass: wiper auto: follows the drawn wiper - the %d needle(s) with Subject = ats%d (from %s) of the panel file %s: %s; the parts are "
        "BVE's draws of these %zu image(s) after the 3D scene, each frame where it draws them (none drawn: nothing wipes); %s%s",
        count, index, why.c_str(), panelFile.c_str(), needles.c_str(), images.size(), plugins.c_str(), notCalled);
    renderer_->setGlassWiperImages(std::move(images), std::move(dayNight));
}

void DeviceProxy::startDump() {
    {
        ++dumpIndex_;
        wchar_t name[64];
        swprintf(name, 64, L"_frame%03d.txt", dumpIndex_);
        std::wstring path = config().logDir + L"BveLightUE_" + config().runTag + name;
        dumpFile_ = _wfopen(path.c_str(), L"w");
        dumpSeq_ = 0;
        if (dumpFile_) {
            fprintf(dumpFile_, "# BveLightUE frame dump #%d (frame %llu, output=%s)\n", dumpIndex_,
                    (unsigned long long)frameIndex_ + 1, renderOn_ ? "d3d12" : "d3d9");
            fprintf(dumpFile_, "# draw line: kind prim | geometry | vb/ib | tex0 | proj(P/O) viewZ worldPos | states | tags\n");
            fprintf(dumpFile_, "# state at frame start:\n");
            dumpMatrix(dumpFile_, "VIEW", view_);
            dumpMatrix(dumpFile_, "PROJ", proj_);
            log("frame dump #%d started", dumpIndex_);
        }
    }
}

// Decides how the next frame is handled. Modes only change here, between frames.
void DeviceProxy::beginNextFrame() {
    if (renderer_) {
        bool foreground = GetForegroundWindow() == GetAncestor(hwnd_, GA_ROOT);
        // The shadow key may be the same key as the output switch; Shift then selects the shadows.
        const bool sameKey = config().shadowKey == config().toggleKey;
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        bool toggle = keyHeld(foreground, config().toggleKey);
        bool shadowKey = keyHeld(foreground, config().shadowKey);
        const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        bool postKey = keyHeld(foreground, config().postKey);
        if (config().postKey == config().toggleKey) postKey = toggle && ctrl && !shift;
        if (sameKey) shadowKey = toggle && shift && !ctrl;
        if (sameKey && shift) toggle = false;
        if (config().postKey == config().toggleKey && ctrl) toggle = false;
        if (postKey && !postWasDown_ && renderer_->postAvailable()) {
            postOn_ = !postOn_;
            log("HDR post-processing switched %s", postOn_ ? "on" : "off");
            logFlush();
        }
        postWasDown_ = postKey;
        if (shadowKey && !shadowWasDown_ && renderer_->shadowsAvailable()) {
            shadowOn_ = !shadowOn_;
            log("shadows switched %s", shadowOn_ ? "on" : "off");
            logFlush();
        }
        shadowWasDown_ = shadowKey;
        // head light of the own train (drawn by the UE application). The high-beam key may be the
        // head-light key; Shift at the moment the key goes down then selects the beam, so one press
        // never does both.
        if (ue_) {
            static const char* const kHeadlightName[] = {"off", "on (low beam)", "on (high beam)"};
            const int hlVk = config().headlightKey, hbVk = config().highBeamKey;
            const bool hlDown = keyHeld(foreground, hlVk);
            const bool hbDown = foreground && hbVk && hbVk != hlVk && (GetAsyncKeyState(hbVk) & 0x8000) != 0;
            const uint32_t before = ue_->headlight;
            if (hlDown && !headlightWasDown_) {
                if (hbVk == hlVk && shift) ue_->headlight = ue_->headlight == blf::HEADLIGHT_HIGH ? blf::HEADLIGHT_LOW : blf::HEADLIGHT_HIGH;
                else ue_->headlight = ue_->headlight == blf::HEADLIGHT_OFF ? blf::HEADLIGHT_LOW : blf::HEADLIGHT_OFF;
            }
            if (hbDown && !highBeamWasDown_) ue_->headlight = ue_->headlight == blf::HEADLIGHT_HIGH ? blf::HEADLIGHT_LOW : blf::HEADLIGHT_HIGH;
            headlightWasDown_ = hlDown;
            highBeamWasDown_ = hbDown;
            if (ue_->headlight != before) {
                log("head light switched %s", kHeadlightName[ue_->headlight <= 2 ? ue_->headlight : 0]);
                logFlush();
            }
        }
        // automated runs can also name a time instead of a frame ([Test] AutoAtSec: seconds after
        // the scenario started): the comparison is made then, the image is saved 3 frames later
        AutoTest& at = autoTest_;
        if ((at.atSec > 0 || !at.shotAtSec.empty()) && sceneFrames_ > 0 && at.sceneStart == 0) at.sceneStart = nowSec();
        if (at.atSec > 0 && sceneFrames_ > 0) {
            if (at.atFrame == 0 && nowSec() - at.sceneStart >= at.atSec) at.atFrame = sceneFrames_;
        }
        const uint64_t shadowAt = at.atSec > 0 ? (at.atFrame ? at.atFrame + 3 : UINT64_MAX) : (uint64_t)config().autoShadowFrame;
        const uint64_t compareAt = at.atSec > 0 ? (at.atFrame ? at.atFrame : UINT64_MAX) : (uint64_t)config().autoCompareFrame;
        if (!at.shadowDone && config().autoShadowFrame > 0 && sceneFrames_ >= shadowAt) {
            at.shadowDone = true;
            shotRequested_ = true;
        }
        {
            // automated runs: a picture each time the train passes one of these track positions, going
            // forwards ([Test] ShotAtM): the same places on a second pass after a station jump back, for
            // comparing (named _at<m>_<n>)
            const AtsClock ck = at.shotAtM.empty() ? AtsClock{} : atsClock();
            if (ck.valid) {
                for (double x : at.shotAtM)
                    if (!shotRequested_ && shotLastLoc_ < x && ck.location >= x && ck.location - shotLastLoc_ < 20.0) {
                        wchar_t b[64];
                        swprintf(b, 64, L"_at%05.0f_%d", x, ++at.shotCount);
                        shotSuffix_ = b;
                        shotRequested_ = true;
                    }
                shotLastLoc_ = ck.location;
            }
            // ... and at these seconds after the scenario started ([Test] ShotAtSec)
            if (at.sceneStart > 0 && !shotRequested_ && at.shotSecDone < at.shotAtSec.size() &&
                nowSec() - at.sceneStart >= at.shotAtSec[at.shotSecDone]) {
                wchar_t b[64];
                swprintf(b, 64, L"_t%05.1f", at.shotAtSec[at.shotSecDone++]);
                shotSuffix_ = b;
                shotRequested_ = true;
            }
        }
        if (toggle && !toggleWasDown_ && windowed_) {  // (exclusive full screen keeps Direct3D 9: Reset)
            renderOn_ = !renderOn_;
            log("output switched to %s", outputName(renderOn_));
            logFlush();
        }
        toggleWasDown_ = toggle;
        // automated runs: switch the output once at a given scene frame
        if (!at.toggleDone && at.toggleFrame > 0 && sceneFrames_ >= (uint64_t)at.toggleFrame && windowed_) {
            at.toggleDone = true;
            renderOn_ = !renderOn_;
            log("output switched to %s (automatic)", outputName(renderOn_));
            logFlush();
        }
        bool cmp = keyHeld(foreground, config().compareKey);
        if (cmp && !compareWasDown_) compareRequested_ = true;
        compareWasDown_ = cmp;

        if (!at.compareDone && config().autoCompareFrame > 0 && sceneFrames_ >= compareAt) {
            at.compareDone = true;
            compareRequested_ = true;
        }
        bool exp = keyHeld(foreground, config().exportKey);
        if (exp && !exportWasDown_) exportRequested_ = true;
        exportWasDown_ = exp;
        if (!at.exportDone && config().autoExportFrame > 0 && sceneFrames_ >= (uint64_t)config().autoExportFrame) {
            at.exportDone = true;
            exportRequested_ = true;
        }
    }
    compareFrame_ = compareRequested_ && renderer_;
    compareRequested_ = false;
    exportFrame_ = exportRequested_ && renderer_;
    exportRequested_ = false;
    recording_ = renderer_ && (renderOn_ || compareFrame_ || exportFrame_);
    forwardDraws_ = !renderOn_ || compareFrame_;
    updateTitle(title_, hwnd_, renderer_ != nullptr, renderOn_,
                renderer_ && renderer_->shadowsAvailable() ? (shadowOn_ ? 2 : 1) : 0,
                renderer_ && renderer_->postAvailable() ? (postOn_ ? 2 : 1) : 0,
                ueTitleCode(ue_.get(), renderer_ && renderer_->lastUe),
                ue_ ? (int)ue_->headlight : 0);
    rec_.clear();
    passDirty_ = true;
}

void DeviceProxy::endFrameStats(double frameMs, double workMs) {
    cur_.uniqueMesh = (uint32_t)meshKeys_.size();
    cur_.uniqueVB = (uint32_t)vbKeys_.size();
    ++frameIndex_;
    if (cur_.dip + cur_.dp + cur_.dpup + cur_.dipup >= (uint32_t)config().autoCompareMinDraws) ++sceneFrames_;

    acc_.frames++;
    acc_.frameMsSum += frameMs;
    acc_.frameMsMax = std::max(acc_.frameMsMax, frameMs);
    acc_.workMsSum += workMs;
    acc_.workMsMax = std::max(acc_.workMsMax, workMs);
    acc_.dip += cur_.dip;
    acc_.dp += cur_.dp;
    acc_.dpup += cur_.dpup;
    acc_.dipup += cur_.dipup;
    acc_.clears += cur_.clears;
    acc_.proj += cur_.projChanges;
    acc_.view += cur_.viewChanges;
    if (cur_.drawPersp + cur_.drawOrtho > 0) {  // a frame whose draws were looked at (drawStats_)
        ++acc_.statFrames;
        acc_.statDip += cur_.dip;
        acc_.persp += cur_.drawPersp;
        acc_.ortho += cur_.drawOrtho;
        acc_.zoff += cur_.drawZOff;
        acc_.uniqueMesh += cur_.uniqueMesh;
        acc_.uniqueVB += cur_.uniqueVB;
        acc_.taggedMesh += cur_.dipTaggedMesh;
        acc_.texDraws += cur_.texDraws;
        acc_.texTagged += cur_.texTagged;
        acc_.behind += cur_.behindCamera;
        acc_.worldIdentity += cur_.worldIdentity;
        acc_.maxViewZ = std::max(acc_.maxViewZ, (double)cur_.maxViewZ);
    }

    if (dumpFile_) {
        fprintf(dumpFile_,
                "# frame summary: scenes=%u DIP=%u DP=%u DPUP=%u DIPUP=%u persp=%u ortho=%u zoff=%u zwriteoff=%u "
                "blend=%u atest=%u lightoff=%u fog=%u clears=%u(z=%u) projChanges=%u viewChanges=%u uniqueMesh=%u uniqueVB=%u "
                "behindCam=%u worldIdentity=%u maxViewZ=%.1f\n",
                sceneCount_, cur_.dip, cur_.dp, cur_.dpup, cur_.dipup, cur_.drawPersp, cur_.drawOrtho, cur_.drawZOff,
                cur_.drawZWriteOff, cur_.drawAlphaBlend, cur_.drawAlphaTest, cur_.drawLightingOff, cur_.drawFog,
                cur_.clears, cur_.clearsZ, cur_.projChanges, cur_.viewChanges, cur_.uniqueMesh, cur_.uniqueVB,
                cur_.behindCamera, cur_.worldIdentity, cur_.maxViewZ);
    }

    double now = nowSec();
    if (now - intervalStart_ >= config().statsIntervalSec && acc_.frames > 0) {
        double n = double(acc_.frames);
        const double ns = std::max(1.0, (double)acc_.statFrames);  // frames whose draws were looked at
        double span = now - intervalStart_;
        auto& lc = loadCounters();
        log("[stats %.1fs] out=%s fps=%.1f frame avg=%.2f max=%.2f ms | work(cpu) avg=%.2f max=%.2f ms | "
            "r12 cpu=%.2f ms uploads=%llu (%.1f MB) skipped=%llu unlocks=%llu | shadow=%s hdr=%s rtInst=%.0f blasBuilt=%llu | "
            "ue shown=%.0f%% lag=%.1f ueMs=%.2f submit=%.2f ms inst=%u sent(mesh=%u tex=%u mat=%u %.0f MB) pending=%.0f MB ring=%.0f MB "
            "track=%u/%u new=%u map=%zu resets=%u sheared=%u variants=%u dyn=%u camStep=%.2e/%.2e sun=%s el=%.1f az=%.1f t=%02d:%02d hdg=%.1f lights=%u cam=%c%u/%u off=%.2fmm/%.1e moved=%u rested=%u | "
            "DIP=%.0f DP=%.0f DPUP=%.0f DIPUP=%.0f | uniqueMesh=%.0f uniqueVB=%.0f | persp=%.0f ortho=%.0f zoff=%.0f | "
            "clears=%.1f proj=%.1f view=%.1f | meshTagged=%.0f%% texTagged=%.0f%% | behindCam=%.0f worldIdentity=%.0f maxViewZ=%.0f | "
            "loads mesh(file=%ld mem=%ld gen=%ld fail=%ld) tex(file=%ld mem=%ld fail=%ld)",
            span, renderOn_ ? "d3d12" : "d3d9", n / span, acc_.frameMsSum / n, acc_.frameMsMax, acc_.workMsSum / n,
            acc_.workMsMax, r12MsSum_ / n, (unsigned long long)r12Uploads_, r12UploadBytes_ / 1048576.0,
            (unsigned long long)r12Skipped_, (unsigned long long)unlocks_,
            shadowOn_ ? "on" : "off", postOn_ ? "on" : "off", rtInstances_ / n, (unsigned long long)rtBlasBuilt_,
            100.0 * ueShown_ / n, ueShown_ ? (double)ueLagSum_ / ueShown_ : 0.0, ue_ ? ue_->ueFrameMs() : 0.0f,
            ue_ ? ue_->lastSubmitMs : 0.0, ue_ ? ue_->lastInstances : 0u, ue_ ? ue_->sentMeshes : 0u, ue_ ? ue_->sentTextures : 0u,
            ue_ ? ue_->sentMaterials : 0u, ue_ ? ue_->sentBytes / 1048576.0 : 0.0, ue_ ? ue_->pendingBytes() / 1048576.0 : 0.0, ue_ ? ue_->ringBytes() / 1048576.0 : 0.0,
            ue_ ? ue_->trackInliers : 0u, ue_ ? ue_->trackCandidates : 0u, ue_ ? ue_->mapNew : 0u, ue_ ? ue_->mapSize : (size_t)0,
            ue_ ? ue_->trackResets : 0u, ue_ ? ue_->sheared : 0u, ue_ ? ue_->sentVariants : 0u, ue_ ? ue_->dynamicCount : 0u, ue_ ? ue_->jitterRot : 0.0, ue_ ? ue_->jitterPos : 0.0,
            (ue_ && ue_->sunActive) ? "time" : "route", ue_ ? ue_->sunElevation : 0.0, ue_ ? ue_->sunAzimuth : 0.0,
            ue_ ? (int)(ue_->timeOfDay / 3600) : 0, ue_ ? (int)(ue_->timeOfDay / 60) % 60 : 0, ue_ ? ue_->worldHeading() : 0.0, ue_ ? ue_->lightCount : 0u,
            ue_ ? ue_->trackKind : '-', ue_ ? ue_->trackScore : 0u, ue_ ? ue_->trackSample : 0u, ue_ ? ue_->trackErrPos * 1000.0 : 0.0, ue_ ? ue_->trackErrRot : 0.0,
            ue_ ? ue_->trackMoved : 0u, ue_ ? ue_->trackRested : 0u,
            acc_.dip / n, acc_.dp / n, acc_.dpup / n, acc_.dipup / n, acc_.uniqueMesh / ns, acc_.uniqueVB / ns,
            acc_.persp / ns, acc_.ortho / ns, acc_.zoff / ns, acc_.clears / n, acc_.proj / n, acc_.view / n,
            acc_.statDip > 0 ? 100.0 * acc_.taggedMesh / acc_.statDip : 0.0,
            acc_.texDraws > 0 ? 100.0 * acc_.texTagged / acc_.texDraws : 0.0,
            acc_.behind / ns, acc_.worldIdentity / ns, acc_.maxViewZ,
            lc.meshFile, lc.meshMemory, lc.meshGenerated, lc.meshFailed, lc.texFile, lc.texMemory, lc.texFailed);
        if (profFrames_ && profTicksPerMs_ > 0) {
            static const char* const names[P_COUNT] = {"draw statistics", "draw record", "draw to D3D9", "SetTransform", "SetMaterial", "SetTexture", "SetStreamSource",
                                                       "SetIndices", "SetRenderState", "other state"};
            std::string line;
            double sum = 0;
            for (int k = 0; k < P_COUNT; ++k) {
                const double ms = profTicks_[k] / profTicksPerMs_ / profFrames_;
                sum += ms;
                char buf[96];
                snprintf(buf, sizeof buf, "%s%s %.2f ms (%u)", k ? ", " : "", names[k], ms, profCalls_[k] / profFrames_);
                line += buf;
            }
            log("[hooks] per frame, %u frames measured: %s | together %.2f ms", profFrames_, line.c_str(), sum);
            memset(profTicks_, 0, sizeof profTicks_), memset(profCalls_, 0, sizeof profCalls_), profFrames_ = 0;
        }
        if (renderer_ && ueShown_) {
            log("[ue pace] frames=%llu repeated=%u left out=%u | longest: render %.1f ms (of it the scene for the application %.1f) present %.1f | lifted tris=%u",
                (unsigned long long)ueShown_, renderer_->ueRepeats, renderer_->ueSkips, r12MsMax_, ueSubmitMax_, r12PresentMax_, ue_ ? ue_->liftedTris : 0u);
            r12MsMax_ = r12PresentMax_ = ueSubmitMax_ = 0;
            renderer_->ueRepeats = renderer_->ueSkips = 0;
        }
        if (renderer_ && renderer_->glassMade()) {
            // (also while the water sleeps: then gpu is 0, the glass pass is not drawn)
            // blade: our own wiper's position 0..1 in the last frame (none: it does not run); sweeps: its direction
            // changes since the last line
            const float bp = renderer_->glassBladeP();
            char blade[16] = "none";
            if (bp >= 0) snprintf(blade, sizeof blade, "%.2f", bp);
            // the vehicle's drawn wiper (auto): parts = its parts / the draws of its images in the last frame the
            // glass was drawn in; paths = the parts followed along a path since the last line (a part that went
            // wipeStampStep map texels from the pose it was last stamped at, one per part and frame - only these
            // stamp); steps = the most steps one part's path took in a frame since the last line (0: no part moved
            // that far - every part at rest, creeping below the step, or new; 1 or 2: none moved more than
            // wipeStampStep in a frame, creeping); wipes = the stamps made for the map's updates; unseen / jumps =
            // moves not stamped: a pose not had / not the same part (the rigid fit leaves more than a stamp step) or
            // a corner further than the map's diagonal; bent = paths stamped whose fit left more than rounding (the
            // rest spread over the path); noref = frames that drew the wiper but had no reference draw (no poses: a
            // gap) (glassparts.h); unwiped = stamps the map took that wiped nothing (their part's image could not be
            // put on the card: glassgpu.h, update); outside = frames since the last line whose glass pass drew the
            // water and read the map off its shares 0..1 at one of its outermost reads (the screen's corner pixels,
            // a quarter pixel in from the corners) - the pass draws no water there: the view went past the range and
            // its margins (GlassRainParams::rangeMarginPx: the cab's sway, a zoom out), the map is capped
            // (mapTexelsMost), or the screen reaches past the panel plane's horizon (Renderer::GlassStats)
            // gpu: ms per frame of the glass on the graphics card (the map's updates and the glass pass;
            // timestamps, two frames late). The water: rain = the rain on the glass now (the weather's, as far
            // as the sky is open), updates of the map and of them with new still drops per second; the running
            // drops now and at most, started, ended by their life and gone over the edge since the last line;
            // those the wiper pushed and those it found no place for; whether the water is awake, the seconds
            // without rain left until it sleeps, how open the sky is; fov: the 3D scene's vertical field of view
            // (the panel follows a zoom). ref = the frames the panel's place came from a reference draw / the frames
            // the glass was drawn in since the last line; draws = the reference draws in the last of them (one
            // per reference image drawn once); check = the self-checks since the last line, refoff / refbound = of
            // the pair of reference draws with the least room under its bound (refoff - refbound the largest), its
            // disagreement on the screen in px and what float rounding explains of it (refoff > refbound: the
            // panel's place is not one transform - glassparts.h; -1: no pair compared), refpass = pairs not
            // compared, drawn in another pass (the bound's premise does not hold). cpu= is split
            // in parts: blade (the blades, the panel's draws collected and the parts followed), tick (the
            // update's CPU half) and draw (the rest: the passes set up and recorded)
            const Renderer::GlassStats gs = renderer_->takeGlassStats();
            const double gb = gs.bladeMs / n, gt = gs.tickMs / n;
            log("[glass] cpu=%.3f ms per frame (in r12 cpu; blade %.3f tick %.3f draw %.3f) speed=%.0f km/h moving=%d wiper=%s ref=%u/%u draws=%u check=%u "
                "refoff=%.4f refbound=%.4f refpass=%u parts=%u/%u paths=%u steps=%u wipes=%u unseen=%u jumps=%u bent=%u noref=%u unwiped=%u outside=%u blade=%s sweeps=%u gpu=%.3f rain=%.2f "
                "updates=%.1f stamps=%.1f drops=%d max=%u new=%u ended=%u off=%u pushed=%u lost=%u awake=%d sleepin=%.0f sky=%.2f fov=%.2f",
                glassMsSum_ / n, gb, gt, std::max(glassMsSum_ / n - gb - gt, 0.0), renderer_->glassSpeedKmh, renderer_->takeGlassClockMoved() ? 1 : 0,
                renderer_->glassWiperModeName(), gs.refFrames, gs.frames, gs.refDraws, gs.refChecks, gs.refPair ? gs.refOff : -1.0, gs.refPair ? gs.refBound : -1.0,
                gs.refOtherPass, gs.parts, gs.partDraws, gs.paths, gs.partSteps, gs.wipeStamps, gs.partsUnseen, gs.partJumps, gs.partBent, gs.partsNoRef, gs.wipesUnwiped, gs.mapOutside, blade,
                renderer_->takeGlassSweeps(), glassGpuMsSum_ / n, renderer_->glassIntensity(), gs.updates / span, gs.stamps / span,
                renderer_->glassDrops(), gs.maxDrops, gs.spawned, gs.expired, gs.leftArea, gs.pushed, gs.pushedOff,
                renderer_->glassAwake() ? 1 : 0, renderer_->glassSleepIn(), renderer_->glassSkyOpen, renderer_->glassFovDeg());
        }
        glassMsSum_ = glassGpuMsSum_ = 0;
        logFlush();
        acc_ = Accum{};
        r12MsSum_ = 0;
        r12Uploads_ = r12UploadBytes_ = r12Skipped_ = unlocks_ = 0;
        rtInstances_ = rtBlasBuilt_ = 0;
        ueShown_ = ueLagSum_ = 0;
        if (ue_) ue_->jitterRot = ue_->jitterPos = ue_->trackErrPos = ue_->trackErrRot = 0, ue_->trackMoved = ue_->trackRested = 0;
        intervalStart_ = now;
    }

    cur_ = FrameCounters{};
    meshKeys_.clear();
    vbKeys_.clear();
    sceneCount_ = 0;
}

// ---------------- recording ----------------
VertexLayout DeviceProxy::currentLayout(UINT stride) {
    VertexLayout l;
    if (decl_) {
        auto it = declCache_.find(decl_);
        if (it == declCache_.end()) it = declCache_.emplace(decl_, layoutFromDecl(decl_)).first;
        l = it->second;
    } else {
        l = layoutFromFvf(fvf_);
    }
    l.stride = (uint16_t)stride;
    return l;
}

uint32_t DeviceProxy::currentPass() {
    if (!passDirty_ && !rec_.passes.empty()) return (uint32_t)rec_.passes.size() - 1;
    passDirty_ = false;
    PassState ps;
    memset(&ps, 0, sizeof ps);
    PassConstants& c = ps.cb;
    memcpy(c.view, &view_, 64);
    memcpy(c.proj, &proj_, 64);
    colorToFloat(rs_[D3DRS_AMBIENT], c.globalAmbient);
    colorToFloat(rs_[D3DRS_FOGCOLOR], c.fogColor);
    colorToFloat(rs_[D3DRS_TEXTUREFACTOR], c.texFactor);
    c.viewport[0] = (float)viewport_.X;
    c.viewport[1] = (float)viewport_.Y;
    c.viewport[2] = (float)std::max<DWORD>(viewport_.Width, 1);
    c.viewport[3] = (float)std::max<DWORD>(viewport_.Height, 1);
    c.zRange[0] = viewport_.MinZ;
    c.zRange[1] = viewport_.MaxZ;
    // camera position: 0 = eye * R + t  =>  eye = -t * R^T
    c.eyePos[0] = -(view_._41 * view_._11 + view_._42 * view_._12 + view_._43 * view_._13);
    c.eyePos[1] = -(view_._41 * view_._21 + view_._42 * view_._22 + view_._43 * view_._23);
    c.eyePos[2] = -(view_._41 * view_._31 + view_._42 * view_._32 + view_._43 * view_._33);
    DWORD fogMode = rs_[D3DRS_FOGTABLEMODE] ? rs_[D3DRS_FOGTABLEMODE] : rs_[D3DRS_FOGVERTEXMODE];
    c.flags = (rs_[D3DRS_LIGHTING] ? PF_LIGHTING : 0) | (rs_[D3DRS_NORMALIZENORMALS] ? PF_NORMALIZE : 0) |
              (rs_[D3DRS_SPECULARENABLE] ? PF_SPECULAR : 0) | ((rs_[D3DRS_FOGENABLE] && fogMode) ? PF_FOG : 0) |
              (rs_[D3DRS_COLORVERTEX] ? PF_COLORVERTEX : 0) | (rs_[D3DRS_LOCALVIEWER] ? PF_LOCALVIEWER : 0) |
              (rs_[D3DRS_ALPHATESTENABLE] ? PF_ALPHATEST : 0);
    c.fogStart = asFloat(rs_[D3DRS_FOGSTART]);
    c.fogEnd = asFloat(rs_[D3DRS_FOGEND]);
    c.fogDensity = asFloat(rs_[D3DRS_FOGDENSITY]);
    c.fogMode = fogMode;
    c.alphaFunc = rs_[D3DRS_ALPHAFUNC];
    c.alphaRef = (float)(rs_[D3DRS_ALPHAREF] & 255);
    c.colorOp = tss_[0][D3DTSS_COLOROP];
    c.colorArg1 = tss_[0][D3DTSS_COLORARG1];
    c.colorArg2 = tss_[0][D3DTSS_COLORARG2];
    c.alphaOp = tss_[0][D3DTSS_ALPHAOP];
    c.alphaArg1 = tss_[0][D3DTSS_ALPHAARG1];
    c.alphaArg2 = tss_[0][D3DTSS_ALPHAARG2];
    c.diffuseSrc = rs_[D3DRS_DIFFUSEMATERIALSOURCE];
    c.ambientSrc = rs_[D3DRS_AMBIENTMATERIALSOURCE];
    c.emissiveSrc = rs_[D3DRS_EMISSIVEMATERIALSOURCE];
    for (int i = 0; i < 8; ++i) {
        if (!lightOn_[i]) continue;
        const D3DLIGHT9& s = lights_[i];
        LightData& d = c.lights[c.lightCount++];
        memcpy(d.diffuse, &s.Diffuse, 16);
        memcpy(d.specular, &s.Specular, 16);
        memcpy(d.ambient, &s.Ambient, 16);
        memcpy(d.pos, &s.Position, 12);
        d.range = s.Range;
        memcpy(d.dir, &s.Direction, 12);
        d.type = (uint32_t)s.Type;
        d.atten[0] = s.Attenuation0;
        d.atten[1] = s.Attenuation1;
        d.atten[2] = s.Attenuation2;
    }
    ps.vp = viewport_;
    if (!rec_.passes.empty() && memcmp(&rec_.passes.back(), &ps, sizeof ps) == 0) return (uint32_t)rec_.passes.size() - 1;
    rec_.passes.push_back(ps);
    return (uint32_t)rec_.passes.size() - 1;
}

void DeviceProxy::recordClear(DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    Cmd c{};
    c.type = CMD_CLEAR;
    c.clearFlags = flags;
    c.clearColor = color;
    c.clearZ = z;
    c.clearStencil = stencil;
    c.clearVp = viewport_;
    rec_.cmds.push_back(c);
}

void DeviceProxy::recordDraw(D3DPRIMITIVETYPE pt, UINT primCount, bool indexed, INT baseVertex, UINT start,
                             const void* upVtx, UINT upVtxCount, UINT upStride, const void* upIdx, D3DFORMAT upIdxFmt,
                             UINT minIndex, UINT numVertices) {
    if (primCount == 0) return;
    auto warn = [&](const char* what) {
        if (recWarnBudget_-- > 0) log("record: draw skipped - %s", what);
    };
    if (shaderVS_ || shaderPS_) return warn("programmable shaders are not supported");
    if (!upVtx && !vb0_) return warn("no vertex buffer");

    // Buffers that cannot be read back later (default pool): take the data from the copy made
    // when the application unlocked them, and handle the draw like one from user memory.
    if (!upVtx) {
        MirrorRes* mv = mirror::find(vb0_);
        MirrorRes* mi = indexed ? mirror::find(ib_) : nullptr;
        const bool vShadow = mv && mv->shadow, iShadow = mi && mi->shadow;
        if (vShadow || iShadow) {
            if (pt == D3DPT_TRIANGLEFAN && indexed) return warn("indexed triangle fan from a dynamic buffer");
            const UINT vstride = vbStride_;
            if (vstride == 0) return warn("zero stride");
            UINT n = vertexCountFor(pt, primCount);
            // vertices [first, first + count) of the bound buffer
            INT64 first = indexed ? (INT64)baseVertex + minIndex : (INT64)start;
            UINT count = indexed ? numVertices : n;
            if (first < 0) return warn("negative vertex range");
            std::vector<uint8_t> vtmp;
            const uint8_t* vsrc = nullptr;
            UINT64 vbegin = vbOffset_ + (UINT64)first * vstride, vbytes = (UINT64)count * vstride;
            if (vShadow) {
                if (vbegin + vbytes > mv->shadow->size()) return warn("dynamic vertex buffer drawn before it was filled");
                vsrc = mv->shadow->data() + vbegin;
            } else {
                // managed vertex buffer with a dynamic index buffer: read the range back now
                if (!mv || vbegin + vbytes > mv->bytes) return warn("vertex range outside the buffer");
                mirror::InternalScope internal;
                void* p = nullptr;
                if (FAILED(vb0_->Lock((UINT)vbegin, (UINT)vbytes, &p, D3DLOCK_READONLY)) || !p) return warn("vertex buffer lock failed");
                vtmp.assign((const uint8_t*)p, (const uint8_t*)p + vbytes);
                vb0_->Unlock();
                vsrc = vtmp.data();
            }
            if (!indexed) {
                recordDraw(pt, primCount, false, 0, 0, vsrc, count, vstride, nullptr, D3DFMT_UNKNOWN);
                return;
            }
            // indices, rebased so that index minIndex refers to the first copied vertex
            const bool idx32 = mi && mi->format == D3DFMT_INDEX32;
            const UINT isize = idx32 ? 4 : 2;
            std::vector<uint8_t> itmp((size_t)n * isize);
            if (iShadow) {
                if ((UINT64)(start + n) * isize > mi->shadow->size()) return warn("dynamic index buffer drawn before it was filled");
                memcpy(itmp.data(), mi->shadow->data() + (size_t)start * isize, itmp.size());
            } else {
                if (!mi || (UINT64)(start + n) * isize > mi->bytes) return warn("index range outside the buffer");
                mirror::InternalScope internal;
                void* p = nullptr;
                if (FAILED(ib_->Lock(start * isize, n * isize, &p, D3DLOCK_READONLY)) || !p) return warn("index buffer lock failed");
                memcpy(itmp.data(), p, itmp.size());
                ib_->Unlock();
            }
            for (UINT i = 0; i < n; ++i) {
                if (idx32) ((uint32_t*)itmp.data())[i] -= minIndex;
                else ((uint16_t*)itmp.data())[i] = (uint16_t)(((uint16_t*)itmp.data())[i] - minIndex);
            }
            recordDraw(pt, primCount, true, 0, 0, vsrc, count, vstride, itmp.data(), idx32 ? D3DFMT_INDEX32 : D3DFMT_INDEX16);
            return;
        }
    }

    const bool up = upVtx != nullptr;
    const UINT stride = up ? upStride : vbStride_;
    if (stride == 0) return warn("zero stride");

    if (pt < D3DPT_POINTLIST || pt > D3DPT_TRIANGLEFAN) return warn("unknown primitive type");
    UINT n = vertexCountFor(pt, primCount);
    const bool fan = pt == D3DPT_TRIANGLEFAN;

    // the vertex format rarely changes from one draw to the next: work it out (and look up its number) only then
    if (!layoutKeyValid_ || layoutKeyFvf_ != fvf_ || layoutKeyDecl_ != decl_ || layoutKeyStride_ != stride) {
        layoutKeyFvf_ = fvf_, layoutKeyDecl_ = decl_, layoutKeyStride_ = stride;
        layoutCur_ = currentLayout(stride);
        layoutCurId_ = layoutCur_.posOff < 0 ? 0 : renderer_->internLayout(layoutCur_);
        layoutKeyValid_ = true;
    }
    const VertexLayout& layout = layoutCur_;
    if (layout.posOff < 0) return warn("vertex format without a usable position");

    Cmd c{};
    c.type = CMD_DRAW;
    c.topology = fan ? (uint8_t)D3DPT_TRIANGLELIST : (uint8_t)pt;  // same numbering as D3D_PRIMITIVE_TOPOLOGY
    c.stride = stride;
    c.tex = tex_[0];
    if (up) {
        c.geo |= GF_VTX_ARENA;
        c.arenaVtxBytes = upVtxCount * stride;
        c.arenaVtx = rec_.arenaPush(upVtx, c.arenaVtxBytes);
    } else {
        c.vb = vb0_;
        c.vbOffset = vbOffset_;
    }
    if (fan) {
        if (indexed && !up) return warn("indexed triangle fan from an index buffer");
        std::vector<uint32_t> idx((size_t)primCount * 3);
        auto src = [&](UINT i) -> uint32_t {
            if (!indexed) return i;
            return upIdxFmt == D3DFMT_INDEX32 ? ((const uint32_t*)upIdx)[i] : ((const uint16_t*)upIdx)[i];
        };
        for (UINT i = 0; i < primCount; ++i) {
            idx[i * 3] = src(0);
            idx[i * 3 + 1] = src(i + 1);
            idx[i * 3 + 2] = src(i + 2);
        }
        c.geo |= GF_IDX_ARENA | GF_IDX32;
        c.arenaIdxBytes = primCount * 3 * 4;
        c.arenaIdx = rec_.arenaPush(idx.data(), c.arenaIdxBytes);
        c.count = primCount * 3;
        c.baseVertex = up ? 0 : (INT)start;
    } else if (indexed) {
        if (up) {
            UINT size = upIdxFmt == D3DFMT_INDEX32 ? 4 : 2;
            c.geo |= GF_IDX_ARENA | (size == 4 ? GF_IDX32 : 0);
            c.arenaIdxBytes = n * size;
            c.arenaIdx = rec_.arenaPush(upIdx, c.arenaIdxBytes);
            c.count = n;
        } else {
            if (!ib_) return warn("no index buffer");
            c.geo |= GF_IDX_MIRROR;
            c.ib = ib_;
            c.count = n;
            c.start = start;
            c.baseVertex = baseVertex;
        }
    } else {
        c.count = n;
        c.start = up ? 0 : start;
    }

    c.pass = currentPass();

    PipeKey k;
    memset(&k, 0, sizeof k);
    k.layout = layoutCurId_;
    k.topoType = (pt == D3DPT_POINTLIST) ? 1 : (pt == D3DPT_LINELIST || pt == D3DPT_LINESTRIP) ? 2 : 3;
    k.blendEnable = rs_[D3DRS_ALPHABLENDENABLE] != 0;
    k.srcBlend = (uint8_t)rs_[D3DRS_SRCBLEND];
    k.dstBlend = (uint8_t)rs_[D3DRS_DESTBLEND];
    k.blendOp = (uint8_t)rs_[D3DRS_BLENDOP];
    k.zEnable = rs_[D3DRS_ZENABLE] != D3DZB_FALSE;
    k.zWrite = rs_[D3DRS_ZWRITEENABLE] != 0;
    k.zFunc = (uint8_t)rs_[D3DRS_ZFUNC];
    k.cull = (uint8_t)rs_[D3DRS_CULLMODE];
    k.fill = (uint8_t)rs_[D3DRS_FILLMODE];
    k.colorWrite = (uint8_t)rs_[D3DRS_COLORWRITEENABLE];
    k.depthBias = (int32_t)(asFloat(rs_[D3DRS_DEPTHBIAS]) * 16777216.0f);
    k.slopeBias = asFloat(rs_[D3DRS_SLOPESCALEDEPTHBIAS]);
    if (rec_.pipes.empty() || memcmp(&rec_.pipes.back(), &k, sizeof k) != 0) rec_.pipes.push_back(k);
    c.pipe = (uint32_t)rec_.pipes.size() - 1;

    SamplerKey s;
    memset(&s, 0, sizeof s);
    s.addrU = (uint8_t)ss_[0][D3DSAMP_ADDRESSU];
    s.addrV = (uint8_t)ss_[0][D3DSAMP_ADDRESSV];
    s.mag = (uint8_t)ss_[0][D3DSAMP_MAGFILTER];
    s.min = (uint8_t)ss_[0][D3DSAMP_MINFILTER];
    s.mip = (uint8_t)ss_[0][D3DSAMP_MIPFILTER];
    s.maxAniso = (uint8_t)std::min<DWORD>(ss_[0][D3DSAMP_MAXANISOTROPY], 16);
    s.lodBias = asFloat(ss_[0][D3DSAMP_MIPMAPLODBIAS]);
    s.border = ss_[0][D3DSAMP_BORDERCOLOR];
    s.maxMip = ss_[0][D3DSAMP_MAXMIPLEVEL];
    c.sampler = UINT32_MAX;
    for (size_t i = rec_.samplers.size(); i-- > 0;)
        if (memcmp(&rec_.samplers[i], &s, sizeof s) == 0) {
            c.sampler = (uint32_t)i;
            break;
        }
    if (c.sampler == UINT32_MAX) {
        rec_.samplers.push_back(s);
        c.sampler = (uint32_t)rec_.samplers.size() - 1;
    }

    DrawConstants d;
    memset(&d, 0, sizeof d);
    memcpy(d.world, &world_, 64);
    if (!worldITValid_ || memcmp(worldForIT_, &world_, 64) != 0) {
        memcpy(worldForIT_, &world_, 64);
        inverseTranspose3(world_, worldIT_);
        worldITValid_ = true;
    }
    memcpy(d.worldIT, worldIT_, sizeof d.worldIT);
    memcpy(d.matDiffuse, &material_.Diffuse, 16);
    memcpy(d.matAmbient, &material_.Ambient, 16);
    memcpy(d.matSpecular, &material_.Specular, 16);
    memcpy(d.matEmissive, &material_.Emissive, 16);
    d.matPower = material_.Power;
    d.flags = (layout.normalOff >= 0 ? DF_HAS_NORMAL : 0) | (layout.colorOff >= 0 ? DF_HAS_COLOR : 0) |
              (layout.uvOff >= 0 ? DF_HAS_UV : 0) | (tex_[0] ? DF_HAS_TEX : 0) | (layout.posFloat4 ? DF_RHW : 0);
    rec_.draws.push_back(d);
    c.drawConst = (uint32_t)rec_.draws.size() - 1;
    rec_.cmds.push_back(c);
}

// ---------------- draws ----------------
void DeviceProxy::onDraw(const char* kind, bool indexed, bool userPtr, D3DPRIMITIVETYPE pt, INT baseVertex,
                         UINT minIndex, UINT numVertices, UINT startIndex, UINT primCount, UINT upStride) {
    bool ortho = isOrtho(proj_);
    bool zOn = rs_[D3DRS_ZENABLE] != D3DZB_FALSE;
    if (ortho) cur_.drawOrtho++; else cur_.drawPersp++;
    if (!zOn) cur_.drawZOff++;
    if (!rs_[D3DRS_ZWRITEENABLE]) cur_.drawZWriteOff++;
    if (rs_[D3DRS_ALPHABLENDENABLE]) cur_.drawAlphaBlend++;
    if (rs_[D3DRS_ALPHATESTENABLE]) cur_.drawAlphaTest++;
    if (!rs_[D3DRS_LIGHTING]) cur_.drawLightingOff++;
    if (rs_[D3DRS_FOGENABLE]) cur_.drawFog++;

    bool worldId = isIdentity(world_);
    if (worldId) cur_.worldIdentity++;
    // view-space depth of the object's origin (LH: visible z > 0)
    float wx = world_._41, wy = world_._42, wz = world_._43;
    float viewZ = wx * view_._13 + wy * view_._23 + wz * view_._33 + view_._43;
    if (!ortho) {
        if (viewZ < 0.0f && !worldId) cur_.behindCamera++;
        cur_.maxViewZ = std::max(cur_.maxViewZ, viewZ);
    }

    if (indexed && !userPtr) {
        uint64_t k = mix(mix(mix(mix((uint64_t)(uintptr_t)vb0_, (uint64_t)(uintptr_t)ib_), startIndex), primCount),
                         (uint64_t)(int64_t)baseVertex);
        meshKeys_.insert(k);
        vbKeys_.insert(vb0_);
        const Tag* vbTag = tagOf(vb0_);
        if (vbTag && vbTag->kind != TagKind::TextureFile && vbTag->kind != TagKind::TextureMemory) cur_.dipTaggedMesh++;
    }
    if (tex_[0]) {
        cur_.texDraws++;
        if (tagOf(tex_[0])) cur_.texTagged++;
    }

    if (dumpFile_) {
        char geo[128];
        if (indexed && !userPtr)
            snprintf(geo, sizeof geo, "base=%d min=%u nv=%u start=%u pc=%u", baseVertex, minIndex, numVertices, startIndex, primCount);
        else if (indexed)
            snprintf(geo, sizeof geo, "UP min=%u nv=%u pc=%u stride=%u", minIndex, numVertices, primCount, upStride);
        else if (userPtr)
            snprintf(geo, sizeof geo, "UP pc=%u stride=%u", primCount, upStride);
        else
            snprintf(geo, sizeof geo, "start=%u pc=%u", (UINT)baseVertex, primCount);
        dump("%s %s | %s | vb=%s stride=%u fvf=0x%lX decl=%p ib=%p | tex0=%s | %c viewZ=%.2f world=(%.2f,%.2f,%.2f)%s | "
             "Z=%lu ZW=%lu AB=%lu(%lu,%lu) AT=%lu(ref=%lu) L=%lu F=%lu C=%lu%s%s",
             kind, primName(pt), geo, userPtr ? "-" : vbLabel(vb0_).c_str(), userPtr ? upStride : vbStride_, fvf_,
             (void*)decl_, (void*)ib_, texLabel(tex_[0]).c_str(), ortho ? 'O' : 'P', viewZ, wx, wy, wz,
             worldId ? " worldId" : "", rs_[D3DRS_ZENABLE], rs_[D3DRS_ZWRITEENABLE], rs_[D3DRS_ALPHABLENDENABLE],
             rs_[D3DRS_SRCBLEND], rs_[D3DRS_DESTBLEND], rs_[D3DRS_ALPHATESTENABLE], rs_[D3DRS_ALPHAREF],
             rs_[D3DRS_LIGHTING], rs_[D3DRS_FOGENABLE], rs_[D3DRS_CULLMODE], shaderVS_ ? " VS" : "", shaderPS_ ? " PS" : "");
    }
}

HRESULT STDMETHODCALLTYPE DeviceProxy::DrawPrimitive(D3DPRIMITIVETYPE pt, UINT startVertex, UINT primCount) {
    cur_.dp++;
    if (drawStats_ || dumpFile_) onDraw("DP", false, false, pt, (INT)startVertex, 0, 0, 0, primCount, 0);
    if (recording_) recordDraw(pt, primCount, false, 0, startVertex, nullptr, 0, 0, nullptr, D3DFMT_UNKNOWN);
    return forwardDraws_ ? real_->DrawPrimitive(pt, startVertex, primCount) : D3D_OK;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::DrawIndexedPrimitive(D3DPRIMITIVETYPE pt, INT baseVertex, UINT minIndex, UINT numVertices,
                                                            UINT startIndex, UINT primCount) {
    cur_.dip++;
    if (drawStats_ || dumpFile_) {
        PROF(P_ONDRAW);
        onDraw("DIP", true, false, pt, baseVertex, minIndex, numVertices, startIndex, primCount, 0);
    }
    if (recording_) {
        PROF(P_RECORD);
        recordDraw(pt, primCount, true, baseVertex, startIndex, nullptr, 0, 0, nullptr, D3DFMT_UNKNOWN, minIndex, numVertices);
    }
    if (!forwardDraws_) return D3D_OK;
    PROF(P_DRAWFWD);
    return real_->DrawIndexedPrimitive(pt, baseVertex, minIndex, numVertices, startIndex, primCount);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::DrawPrimitiveUP(D3DPRIMITIVETYPE pt, UINT primCount, const void* data, UINT stride) {
    cur_.dpup++;
    if (drawStats_ || dumpFile_) onDraw("DPUP", false, true, pt, 0, 0, 0, 0, primCount, stride);
    if (recording_ && data) recordDraw(pt, primCount, false, 0, 0, data, vertexCountFor(pt, primCount), stride, nullptr, D3DFMT_UNKNOWN);
    HRESULT hr = D3D_OK;
    if (forwardDraws_) hr = real_->DrawPrimitiveUP(pt, primCount, data, stride);
    else real_->SetStreamSource(0, nullptr, 0, 0);
    vb0_ = nullptr;  // D3D9 resets stream 0 after UP draws
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE pt, UINT minIndex, UINT numVertices, UINT primCount,
                                                              const void* indexData, D3DFORMAT indexFmt, const void* vertexData,
                                                              UINT stride) {
    cur_.dipup++;
    if (drawStats_ || dumpFile_) onDraw("DIPUP", true, true, pt, 0, minIndex, numVertices, 0, primCount, stride);
    if (recording_ && vertexData && indexData)
        recordDraw(pt, primCount, true, 0, 0, vertexData, minIndex + numVertices, stride, indexData, indexFmt);
    HRESULT hr = D3D_OK;
    if (forwardDraws_) {
        hr = real_->DrawIndexedPrimitiveUP(pt, minIndex, numVertices, primCount, indexData, indexFmt, vertexData, stride);
    } else {
        real_->SetStreamSource(0, nullptr, 0, 0);
        real_->SetIndices(nullptr);
    }
    vb0_ = nullptr;  // D3D9 resets stream 0 and indices after UP draws
    ib_ = nullptr;
    return hr;
}

// ---------------- state ----------------
HRESULT STDMETHODCALLTYPE DeviceProxy::Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
    cur_.clears++;
    if (flags & D3DCLEAR_ZBUFFER) cur_.clearsZ++;
    dump("Clear count=%lu flags=%s%s%s color=0x%08lX z=%.3f", count, (flags & D3DCLEAR_TARGET) ? "T" : "",
         (flags & D3DCLEAR_ZBUFFER) ? "Z" : "", (flags & D3DCLEAR_STENCIL) ? "S" : "", color, z);
    if (recording_) {
        if (count && recWarnBudget_-- > 0) log("record: Clear with rectangles is treated as a full clear");
        recordClear(flags, color, z, stencil);
    }
    return forwardDraws_ ? real_->Clear(count, rects, flags, color, z, stencil) : D3D_OK;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) {
    PROF(P_WORLD);
    if (m && !recordingStateBlock_) {
        if (s == D3DTS_WORLD) {
            world_ = *m;
        } else if (s == D3DTS_VIEW) {
            view_ = *m;
            passDirty_ = true;
            cur_.viewChanges++;
            dump("SetTransform VIEW");
            dumpMatrix(dumpFile_, "VIEW", *m);
        } else if (s == D3DTS_PROJECTION) {
            proj_ = *m;
            passDirty_ = true;
            cur_.projChanges++;
            dump("SetTransform PROJ (%s)", isOrtho(*m) ? "ortho" : "persp");
            dumpMatrix(dumpFile_, "PROJ", *m);
        } else {
            dump("SetTransform state=%d", (int)s);
        }
    }
    return real_->SetTransform(s, m);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::MultiplyTransform(D3DTRANSFORMSTATETYPE s, const D3DMATRIX* m) {
    HRESULT hr = real_->MultiplyTransform(s, m);
    D3DMATRIX r;
    if (SUCCEEDED(real_->GetTransform(s, &r))) {
        if (s == D3DTS_WORLD) world_ = r;
        else if (s == D3DTS_VIEW) view_ = r;
        else if (s == D3DTS_PROJECTION) proj_ = r;
        passDirty_ = true;
    }
    dump("MultiplyTransform state=%d", (int)s);
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetViewport(const D3DVIEWPORT9* vp) {
    if (vp) {
        dump("SetViewport %lu,%lu %lux%lu z=%.2f..%.2f", vp->X, vp->Y, vp->Width, vp->Height, vp->MinZ, vp->MaxZ);
        if (!recordingStateBlock_) {
            viewport_ = *vp;
            passDirty_ = true;
        }
    }
    return real_->SetViewport(vp);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetRenderTarget(DWORD i, IDirect3DSurface9* s) {
    dump("SetRenderTarget %lu %p", i, (void*)s);
    HRESULT hr = real_->SetRenderTarget(i, s);
    if (SUCCEEDED(hr) && i == 0) {
        real_->GetViewport(&viewport_);  // setting a render target resets the viewport
        passDirty_ = true;
        if (recording_ && recWarnBudget_-- > 0) log("record: SetRenderTarget is not supported by the D3D12 path yet");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetMaterial(const D3DMATERIAL9* m) {
    PROF(P_MATERIAL);
    if (m) {
        if (!recordingStateBlock_) material_ = *m;
        if (dumpFile_)
            dump("SetMaterial D=(%.2f,%.2f,%.2f,%.2f) A=(%.2f,%.2f,%.2f) S=(%.2f,%.2f,%.2f) E=(%.2f,%.2f,%.2f) P=%.1f",
                 m->Diffuse.r, m->Diffuse.g, m->Diffuse.b, m->Diffuse.a, m->Ambient.r, m->Ambient.g, m->Ambient.b,
                 m->Specular.r, m->Specular.g, m->Specular.b, m->Emissive.r, m->Emissive.g, m->Emissive.b, m->Power);
    }
    return real_->SetMaterial(m);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetLight(DWORD i, const D3DLIGHT9* l) {
    if (l) {
        if (!recordingStateBlock_) {
            if (i < 8) {
                lights_[i] = *l;
                lightSet_[i] = true;
                passDirty_ = true;
            } else if (recWarnBudget_-- > 0) {
                log("record: light index %lu is ignored (only 0-7 are supported)", i);
            }
        }
        if (dumpFile_ || !lightLogged_) {
            char line[256];
            snprintf(line, sizeof line, "SetLight %lu type=%d D=(%.2f,%.2f,%.2f) A=(%.2f,%.2f,%.2f) S=(%.2f,%.2f,%.2f) dir=(%.3f,%.3f,%.3f) pos=(%.1f,%.1f,%.1f) range=%.1f",
                     i, (int)l->Type, l->Diffuse.r, l->Diffuse.g, l->Diffuse.b, l->Ambient.r, l->Ambient.g, l->Ambient.b,
                     l->Specular.r, l->Specular.g, l->Specular.b, l->Direction.x, l->Direction.y, l->Direction.z,
                     l->Position.x, l->Position.y, l->Position.z, l->Range);
            dump("%s", line);
            if (!lightLogged_) {
                log("%s", line);  // the first light of this device, for the log
                lightLogged_ = true;
            }
        }
    }
    return real_->SetLight(i, l);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::LightEnable(DWORD i, BOOL b) {
    dump("LightEnable %lu %d", i, b);
    HRESULT hr = real_->LightEnable(i, b);
    if (!recordingStateBlock_ && i < 8) {
        if (b && !lightSet_[i]) lightSet_[i] = SUCCEEDED(real_->GetLight(i, &lights_[i]));  // D3D9 creates a default light
        lightOn_[i] = b != FALSE && lightSet_[i];
        passDirty_ = true;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetRenderState(D3DRENDERSTATETYPE s, DWORD v) {
    PROF(P_RS);
    if (!recordingStateBlock_ && (unsigned)s < 256) {
        if (rs_[s] != v && isPassRS(s)) passDirty_ = true;
        rs_[s] = v;
    }
    if (dumpFile_) {
        const char* n = rsName(s);
        if (s == D3DRS_FOGSTART || s == D3DRS_FOGEND || s == D3DRS_FOGDENSITY)
            dump("RS %s=%.4f", n, asFloat(v));
        else if (n)
            dump("RS %s=%lu (0x%lX)", n, v, v);
        else
            dump("RS #%d=%lu (0x%lX)", (int)s, v, v);
    }
    return real_->SetRenderState(s, v);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::CreateStateBlock(D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** sb) {
    dump("CreateStateBlock type=%d", (int)t);
    HRESULT hr = real_->CreateStateBlock(t, sb);
    if (SUCCEEDED(hr) && sb && *sb) *sb = new StateBlockProxy(*sb, this);
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::BeginStateBlock() {
    recordingStateBlock_ = true;
    dump("BeginStateBlock");
    return real_->BeginStateBlock();
}

HRESULT STDMETHODCALLTYPE DeviceProxy::EndStateBlock(IDirect3DStateBlock9** sb) {
    recordingStateBlock_ = false;
    dump("EndStateBlock");
    HRESULT hr = real_->EndStateBlock(sb);
    if (SUCCEEDED(hr) && sb && *sb) *sb = new StateBlockProxy(*sb, this);
    return hr;
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetTexture(DWORD st, IDirect3DBaseTexture9* t) {
    PROF(P_TEXTURE);
    if (!recordingStateBlock_ && st < 8) tex_[st] = t;
    if (dumpFile_) dump("SetTexture %lu %s", st, texLabel(t).c_str());
    return real_->SetTexture(st, t);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetTextureStageState(DWORD st, D3DTEXTURESTAGESTATETYPE t, DWORD v) {
    PROF(P_OTHER);
    dump("TSS %lu type=%d val=%lu", st, (int)t, v);
    if (!recordingStateBlock_ && st < 8 && (unsigned)t < 33) {
        if (tss_[st][t] != v && st == 0) passDirty_ = true;
        tss_[st][t] = v;
    }
    return real_->SetTextureStageState(st, t, v);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetSamplerState(DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) {
    PROF(P_OTHER);
    dump("SS %lu type=%d val=%lu", s, (int)t, v);
    if (!recordingStateBlock_ && s < 8 && (unsigned)t < 14) ss_[s][t] = v;
    return real_->SetSamplerState(s, t, v);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetVertexDeclaration(IDirect3DVertexDeclaration9* d) {
    PROF(P_OTHER);
    if (!recordingStateBlock_) decl_ = d;
    dump("SetVertexDeclaration %p", (void*)d);
    return real_->SetVertexDeclaration(d);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetFVF(DWORD fvf) {
    PROF(P_OTHER);
    if (!recordingStateBlock_) {
        fvf_ = fvf;
        decl_ = nullptr;  // the FVF now defines the vertex format
    }
    dump("SetFVF 0x%lX", fvf);
    return real_->SetFVF(fvf);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetVertexShader(IDirect3DVertexShader9* s) {
    if (!recordingStateBlock_) shaderVS_ = (s != nullptr);
    dump("SetVertexShader %p", (void*)s);
    return real_->SetVertexShader(s);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetPixelShader(IDirect3DPixelShader9* s) {
    if (!recordingStateBlock_) shaderPS_ = (s != nullptr);
    dump("SetPixelShader %p", (void*)s);
    return real_->SetPixelShader(s);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetStreamSource(UINT s, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) {
    PROF(P_STREAM);
    if (!recordingStateBlock_ && s == 0) {
        vb0_ = vb;
        vbOffset_ = offset;
        vbStride_ = stride;
    }
    if (dumpFile_) dump("SetStreamSource %u %s off=%u stride=%u", s, vbLabel(vb).c_str(), offset, stride);
    return real_->SetStreamSource(s, vb, offset, stride);
}

HRESULT STDMETHODCALLTYPE DeviceProxy::SetIndices(IDirect3DIndexBuffer9* ib) {
    PROF(P_INDICES);
    if (!recordingStateBlock_) ib_ = ib;
    dump("SetIndices %p", (void*)ib);
    return real_->SetIndices(ib);
}
