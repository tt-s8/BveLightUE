// HLSL of the own Direct3D 12 picture (renderer12.cpp). Most of it is compiled at start-up with
// d3dcompiler_47. build.ps1 cuts every shader text out of this file by its raw-string delimiters (which
// must therefore appear nowhere else): kFfpShader and kAoShader are compiled with dxc (shader model 6.6,
// BL_RT=1) and embedded, and the run-time shaders are compiled with fxc as a check, so that an error
// fails the build rather than BVE at start-up. A new run-time entry point goes into that list too.
// Every constant block written from C++ has its C++ struct next to the HLSL text, with the size
// checked: change both together.
#pragma once

#include <cstddef>
#include <cstdint>

namespace bl {

// One entry per instance of the ray-traced scene: `Inst` in kFfpShader (BL_RT) and in kAoShader.
struct InstData {
    uint32_t vbSrv, ibSrv, texSrv, flags;
    uint32_t uvBase, stride, idxStart;
    float alphaScale;
};
static_assert(sizeof(InstData) == 32 && offsetof(InstData, uvBase) == 16 && offsetof(InstData, alphaScale) == 28,
              "InstData must match `Inst` in kFfpShader and kAoShader");

// Root constants b2 of the ray-traced draws: cbuffer ShadowCB in kFfpShader (BL_RT).
struct ShadowCB {
    uint32_t on;
    float strength, bias, maxDist, sunBoost, stageGain;
    uint32_t hdr;
    float pad;
};
static_assert(sizeof(ShadowCB) == 8 * 4, "ShadowCB must match cbuffer ShadowCB in kFfpShader");

// (the draw and pass constants, b0 / b1 of kFfpShader, are DrawConstants / PassConstants in recorder.h)
inline const char kFfpShader[] = R"HLSL(
#pragma pack_matrix(row_major)

struct Light {
    float4 diffuse;
    float4 specular;
    float4 ambient;
    float3 pos;   float range;
    float3 dir;   uint type;
    float3 atten; float pad;
};

cbuffer DrawCB : register(b0) {
    float4x4 gWorld;
    float4x4 gWorldIT;
    float4 gMatDiffuse, gMatAmbient, gMatSpecular, gMatEmissive;
    float gMatPower;
    uint gDrawFlags;
};

cbuffer PassCB : register(b1) {
    float4x4 gView;
    float4x4 gProj;
    float4 gGlobalAmbient;
    float4 gFogColor;
    float4 gTexFactor;
    float4 gViewport;
    float4 gZRange;
    float3 gEyePos; uint gPassFlags;
    float gFogStart, gFogEnd, gFogDensity; uint gFogMode;
    uint gAlphaFunc; float gAlphaRef; uint gLightCount; uint gColorOp;
    uint gColorArg1, gColorArg2, gAlphaOp, gAlphaArg1;
    uint gAlphaArg2, gDiffuseSrc, gAmbientSrc, gEmissiveSrc;
    Light gLights[8];
};

Texture2D gTex : register(t0);
SamplerState gSamp : register(s0);

#ifdef BL_RT
// Ray-traced sun shadows (DXIL build only, see build.ps1). One entry per instance of the scene TLAS.
// (C++: InstData; ShadowCB below: the C++ struct of the same name)
struct Inst {
    uint vbSrv, ibSrv, texSrv, flags;   // descriptor heap indices; flags: 1 = 32-bit indices, 2 = no texture alpha
    uint uvBase, stride, idxStart;      // byte offset of vertex 0's uv, vertex stride, first index
    float alphaScale;                   // material alpha
};
cbuffer ShadowCB : register(b2) {
    uint gShadowOn;
    float gShadowStrength;
    float gShadowBias;
    float gShadowMaxDist;
    float gSunBoost;    // HDR: the sun's diffuse light is multiplied by this
    float gStageGain;   // HDR: brightness of the whole stage (used for the sky)
    uint gHdr;          // 1 = the target is a float image: colours may exceed 1
    float gPadShadow;
};
StructuredBuffer<Inst> gInst : register(t1);
RaytracingAccelerationStructure gTlas : register(t2);
SamplerState gShadowSamp : register(s1);
#endif

static const uint DF_HAS_NORMAL = 1, DF_HAS_COLOR = 2, DF_HAS_UV = 4, DF_HAS_TEX = 8, DF_RHW = 16;
static const uint PF_LIGHTING = 1, PF_NORMALIZE = 2, PF_SPECULAR = 4, PF_FOG = 8, PF_COLORVERTEX = 16,
                  PF_LOCALVIEWER = 32, PF_ALPHATEST = 64;

struct VSIn {
    float4 pos : POSITION;
    float3 normal : NORMAL;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
};

struct VSOut {
    float4 pos : SV_Position;
    float4 diffuse : COLOR0;
    float4 specular : COLOR1;
    float2 uv : TEXCOORD0;
    float viewZ : TEXCOORD1;
#ifdef BL_RT
    float4 shadowCol : COLOR2;  // rgb = colour without the sun's diffuse light, a = how much the surface faces the sun
    float3 wpos : TEXCOORD2;
#endif
};

VSOut VSMain(VSIn i) {
    VSOut o;
    float3 wpos = 0;
#ifdef BL_RT
    o.shadowCol = 0;
#endif
    if (gDrawFlags & DF_RHW) {
        // pre-transformed vertex: screen-space x, y, depth z, reciprocal w
        float w = (i.pos.w != 0) ? 1.0 / i.pos.w : 1.0;
        float2 ndc = float2((i.pos.x - gViewport.x) / gViewport.z * 2 - 1,
                            1 - (i.pos.y - gViewport.y) / gViewport.w * 2);
        float z = (i.pos.z - gZRange.x) / max(gZRange.y - gZRange.x, 1e-6);
        o.pos = float4(ndc * w, z * w, w);
        o.viewZ = w;
    } else {
        float4 wp = mul(float4(i.pos.xyz, 1), gWorld);
        float4 vp = mul(wp, gView);
        o.pos = mul(vp, gProj);
        o.viewZ = vp.z;
        wpos = wp.xyz;
    }
    // Direct3D 9 puts pixel centres on integer coordinates; shift by half a pixel to match. (The glass's view of
    // the panel counts this shift: glassparts.h, kGlassDrawShift - change both together.) gZRange.z is the
    // target's scale against the viewport (the cab panel apart drawn larger than the window for the headset,
    // docs/VR.md; 0 = 1): half a pixel of the target, not of the window.
    float pixelScale = gZRange.z > 0 ? gZRange.z : 1.0;
    o.pos.xy += float2(1.0 / (gViewport.z * pixelScale), -1.0 / (gViewport.w * pixelScale)) * o.pos.w;

    float4 vcolor = (gDrawFlags & DF_HAS_COLOR) ? i.color : float4(1, 1, 1, 1);
    float4 diffuse = vcolor;
    float3 specular = 0;
    if ((gPassFlags & PF_LIGHTING) && !(gDrawFlags & DF_RHW)) {
        bool useVertex = (gPassFlags & PF_COLORVERTEX) && (gDrawFlags & DF_HAS_COLOR);
        float4 md = (useVertex && gDiffuseSrc == 1) ? vcolor : gMatDiffuse;
        float3 ma = (useVertex && gAmbientSrc == 1) ? vcolor.rgb : gMatAmbient.rgb;
        float3 me = (useVertex && gEmissiveSrc == 1) ? vcolor.rgb : gMatEmissive.rgb;

        float3 n = 0;
        if (gDrawFlags & DF_HAS_NORMAL) {
            n = mul(i.normal, (float3x3)gWorldIT);
            if (gPassFlags & PF_NORMALIZE) n = normalize(n);
        }
        float3 toEye = (gPassFlags & PF_LOCALVIEWER) ? normalize(gEyePos - wpos)
                                                      : -normalize(float3(gView._13, gView._23, gView._33));
        float3 amb = gGlobalAmbient.rgb;
        float3 dif = 0;
#ifdef BL_RT
        float3 sunDif = 0;
        float sunNdl = 0;
        bool haveSun = false;
#endif
        for (uint k = 0; k < gLightCount; ++k) {
            Light L = gLights[k];
            float3 dir;
            float att = 1;
            if (L.type == 3) {
                dir = -normalize(L.dir);
            } else {
                float3 d = L.pos - wpos;
                float dist = length(d);
                dir = d / max(dist, 1e-6);
                att = (dist > L.range) ? 0 : 1.0 / max(L.atten.x + L.atten.y * dist + L.atten.z * dist * dist, 1e-6);
            }
            amb += L.ambient.rgb * att;
            float ndl = max(dot(n, dir), 0);
            dif += L.diffuse.rgb * ndl * att;
#ifdef BL_RT
            if (L.type == 3 && !haveSun) {
                haveSun = true;
                sunDif = L.diffuse.rgb * ndl;
                sunNdl = ndl;
            }
#endif
            if ((gPassFlags & PF_SPECULAR) && ndl > 0 && gMatPower > 0) {
                float3 h = normalize(dir + toEye);
                specular += L.specular.rgb * pow(max(dot(n, h), 0), gMatPower) * att;
            }
        }
        diffuse.rgb = saturate(me + ma * amb + md.rgb * dif);
        diffuse.a = md.a;
        specular = saturate(gMatSpecular.rgb * specular);
#ifdef BL_RT
        // strength up to 1 removes that share of the sun's light; above 1 see the pixel shader
        o.shadowCol.rgb = saturate(me + ma * amb + md.rgb * (dif - sunDif * min(gShadowStrength, 1.0)));
        o.shadowCol.a = sunNdl;
        // the extra sun light comes on top of the Direct3D 9 result, so that surfaces the game
        // already shows at full brightness (sky, self-lit signs) keep their look
        if (gHdr) diffuse.rgb += md.rgb * sunDif * (gSunBoost - 1.0);
#endif
    }
    o.diffuse = diffuse;
#ifdef BL_RT
    if (gHdr) {
        o.diffuse.rgb *= gStageGain;
        o.shadowCol.rgb *= gStageGain;
    }
#endif
    o.specular = float4(specular, 0);
    o.uv = (gDrawFlags & DF_HAS_UV) ? i.uv : float2(0, 0);
#ifdef BL_RT
    o.wpos = wpos;
#endif
    return o;
}

float4 StageArg(uint arg, float4 diffuse, float4 current, float4 tex, float4 spec) {
    float4 v;
    switch (arg & 0xF) {
    case 0: v = diffuse; break;
    case 1: v = current; break;
    case 2: v = tex; break;
    case 3: v = gTexFactor; break;
    case 4: v = spec; break;
    default: v = current; break;
    }
    if (arg & 0x10) v = 1 - v;
    if (arg & 0x20) v = v.aaaa;
    return v;
}

float4 StageOp(uint op, float4 a, float4 b) {
    switch (op) {
    case 2: return a;
    case 3: return b;
    case 4: return a * b;
    case 5: return saturate(a * b * 2);
    case 6: return saturate(a * b * 4);
    case 7: return saturate(a + b);
    case 8: return saturate(a + b - 0.5);
    case 9: return saturate((a + b - 0.5) * 2);
    case 10: return saturate(a - b);
    case 11: return saturate(a + b - a * b);
    default: return a * b;
    }
}

#ifdef BL_RT
// Opacity of a triangle at the point where a ray crosses it (texture alpha x material alpha).
// The same as HitAlpha in kAoShader (there with gSamp): change both together.
float HitAlpha(Inst inst, uint prim, float2 bc) {
    if (inst.flags & 2) return inst.alphaScale;  // no texture alpha: the material alone
    ByteAddressBuffer ib = ResourceDescriptorHeap[NonUniformResourceIndex(inst.ibSrv)];
    ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(inst.vbSrv)];
    uint first = inst.idxStart + prim * 3;
    uint3 idx;
    if (inst.flags & 1) {
        idx = ib.Load3(first * 4);
    } else {
        uint addr = first * 2;
        uint2 w = ib.Load2(addr & ~3u);
        idx = (addr & 2) ? uint3(w.x >> 16, w.y & 0xffff, w.y >> 16) : uint3(w.x & 0xffff, w.x >> 16, w.y & 0xffff);
    }
    float2 uv0 = asfloat(vb.Load2(inst.uvBase + idx.x * inst.stride));
    float2 uv1 = asfloat(vb.Load2(inst.uvBase + idx.y * inst.stride));
    float2 uv2 = asfloat(vb.Load2(inst.uvBase + idx.z * inst.stride));
    float2 uv = uv0 * (1 - bc.x - bc.y) + uv1 * bc.x + uv2 * bc.y;
    Texture2D tex = ResourceDescriptorHeap[NonUniformResourceIndex(inst.texSrv)];
    return saturate(tex.SampleLevel(gShadowSamp, uv, 0).a * inst.alphaScale);
}

// Share of the sun's light that reaches `origin`: 1 = all of it, 0 = something solid is in the way.
// Glass and other translucent surfaces let through what their transparency allows.
float SunVisibility(float3 origin, float3 dir, float tmin) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = gShadowMaxDist;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gTlas, RAY_FLAG_NONE, 0xFF, ray);
    float through = 1.0;
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        float a = HitAlpha(gInst[q.CandidateInstanceID()], q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics());
        if (a > 0.95) {
            q.CommitNonOpaqueTriangleHit();
        } else {
            through *= 1.0 - a;
            if (through < 0.02) q.Abort();
        }
    }
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) return 0.0;
    return through < 0.02 ? 0.0 : through;
}
#endif

float4 PSMain(VSOut i) : SV_Target {
    float4 tex = float4(1, 1, 1, 1);
    if (gDrawFlags & DF_HAS_TEX) tex = gTex.Sample(gSamp, i.uv);
#ifdef BL_RT
    float3 geoN = cross(ddx(i.wpos), ddy(i.wpos));
#endif

    // alpha first: pixels that fail the alpha test need no lighting
    float alpha = i.diffuse.a;
    if (gColorOp != 1 && gAlphaOp != 1)
        alpha = StageOp(gAlphaOp, StageArg(gAlphaArg1, i.diffuse, i.diffuse, tex, i.specular),
                        StageArg(gAlphaArg2, i.diffuse, i.diffuse, tex, i.specular)).a;
    if (gPassFlags & PF_ALPHATEST) {
        float a = floor(saturate(alpha) * 255.0 + 0.5);
        bool keep = true;
        switch (gAlphaFunc) {
        case 1: keep = false; break;
        case 2: keep = a < gAlphaRef; break;
        case 3: keep = a == gAlphaRef; break;
        case 4: keep = a <= gAlphaRef; break;
        case 5: keep = a > gAlphaRef; break;
        case 6: keep = a != gAlphaRef; break;
        case 7: keep = a >= gAlphaRef; break;
        default: keep = true; break;
        }
        if (!keep) discard;
    }

#ifdef BL_RT
    if (gShadowOn && i.shadowCol.a > 0.004) {
        float3 sunDir = float3(0, 1, 0);
        for (uint k = 0; k < gLightCount; ++k)
            if (gLights[k].type == 3) { sunDir = -normalize(gLights[k].dir); break; }
        float3 n = normalize(geoN);
        if (dot(n, sunDir) < 0) n = -n;
        float bias = gShadowBias * max(1.0, distance(i.wpos, gEyePos) / 25.0);
        float vis = SunVisibility(i.wpos + n * bias, sunDir, bias);
        // Routes often use a strong ambient light, which leaves shadows faint. A strength above 1
        // also takes away that share of the remaining light. It fades out where the surface turns
        // away from the sun, so that it meets the unshadowed far side without a step.
        float extra = saturate(gShadowStrength - 1.0) * smoothstep(0.0, 0.25, i.shadowCol.a);
        i.diffuse.rgb = lerp(i.shadowCol.rgb * (1.0 - extra), i.diffuse.rgb, vis);
        i.specular.rgb *= vis;
    }
#endif

    float4 cur = i.diffuse;
    if (gColorOp != 1) {
        float3 rgb = StageOp(gColorOp, StageArg(gColorArg1, i.diffuse, cur, tex, i.specular),
                             StageArg(gColorArg2, i.diffuse, cur, tex, i.specular)).rgb;
        cur = float4(rgb, alpha);
    }
#ifdef BL_RT
    if (gPassFlags & PF_SPECULAR) cur.rgb = gHdr ? cur.rgb + i.specular.rgb : saturate(cur.rgb + i.specular.rgb);
#else
    if (gPassFlags & PF_SPECULAR) cur.rgb = saturate(cur.rgb + i.specular.rgb);
#endif

    if (gPassFlags & PF_FOG) {
        float d = abs(i.viewZ);
        float f = 1;
        if (gFogMode == 1) f = exp(-d * gFogDensity);
        else if (gFogMode == 2) f = exp(-(d * gFogDensity) * (d * gFogDensity));
        else if (gFogMode == 3) f = (gFogEnd - d) / max(gFogEnd - gFogStart, 1e-6);
        cur.rgb = lerp(gFogColor.rgb, cur.rgb, saturate(f));
    }
    return cur;
}
)HLSL";

// The vertex shader of the full-screen passes: one triangle over the whole target, made from
// SV_VertexID alone (no vertex buffer). The run-time shaders below take it with
// `#include "fullscreen.hlsl"` (served from here by the include handler in d3dutil.cpp; build.ps1
// writes it to build\fullscreen.hlsl for its check); with
// BL_FULL_NO_UV defined before the include, V holds the position only. (kAoShader keeps a copy of
// the BL_FULL_NO_UV form: build.ps1 compiles that text alone.)
inline const char kHlslFullscreenName[] = "fullscreen.hlsl";
inline const char kHlslFullscreen[] = R"FULL(
struct V {
    float4 pos : SV_Position;
#ifndef BL_FULL_NO_UV
    float2 uv : TEXCOORD0;
#endif
};

V VSFull(uint id : SV_VertexID) {
    V o;
#ifdef BL_FULL_NO_UV
    float2 uv = float2((id << 1) & 2, id & 2);
#else
    o.uv = float2((id << 1) & 2, id & 2);
    float2 uv = o.uv;
#endif
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
)FULL";

// Root constants b0 of kPostShader (cbuffer C), 8 values. PSAoBlur gives three of them another meaning.
struct PostCB {
    float texel[2];   // size of one texel of the source image; PSAoBlur: the direction, (1,0) or (0,1)
    float threshold;  // PSAoBlur: projection term P33
    float intensity;  // PSAoBlur: projection term P43
    float knee;
    float aoStrength;
    float debugAo;
    float pad;
};
static_assert(sizeof(PostCB) == 8 * 4, "PostCB must match cbuffer C in kPostShader");

// Post-processing of the HDR scene image: bloom and tone mapping. Compiled at start-up.
// The scene image holds the game's gamma-encoded colours; values above 1 are "brighter than white".
inline const char kPostShader[] = R"POST(
cbuffer C : register(b0) {  // C++: PostCB
    float2 gTexel;      // size of one texel of the source image
    float gThreshold;
    float gIntensity;
    float gKnee;
    float gAoStrength;
    float gDebugAo;   // 1 = show the ambient occlusion alone
    float gPad;
};
Texture2D gA : register(t0);
Texture2D gB : register(t1);
Texture2D gC : register(t2);
SamplerState gLin : register(s0);

#include "fullscreen.hlsl"

float3 ToLinear(float3 c) { return pow(max(c, 0), 2.2); }

float3 Box4(Texture2D t, float2 uv) {
    return (t.SampleLevel(gLin, uv + gTexel * float2(-1, -1), 0).rgb + t.SampleLevel(gLin, uv + gTexel * float2(1, -1), 0).rgb +
            t.SampleLevel(gLin, uv + gTexel * float2(-1, 1), 0).rgb + t.SampleLevel(gLin, uv + gTexel * float2(1, 1), 0).rgb) * 0.25;
}

// the part of each pixel that is brighter than the threshold, in linear light, at half size
float4 PSBright(V i) : SV_Target {
    float3 sum = 0;
    static const float2 o[4] = {float2(-1, -1), float2(1, -1), float2(-1, 1), float2(1, 1)};
    for (int k = 0; k < 4; ++k) {
        float3 c = ToLinear(gA.SampleLevel(gLin, i.uv + gTexel * o[k], 0).rgb);
        float m = max(c.r, max(c.g, c.b));
        c *= max(m - gThreshold, 0) / max(m, 1e-4);
        sum += c / (1 + max(c.r, max(c.g, c.b)));  // weighted: single very bright pixels do not flicker
    }
    sum *= 0.25;
    return float4(sum / max(1 - max(sum.r, max(sum.g, sum.b)), 0.05), 1);
}

float4 PSDown(V i) : SV_Target { return float4(Box4(gA, i.uv), 1); }
// the picture drawn by the Unreal Engine application, as it is
float4 PSCopy(V i) : SV_Target { return float4(gA.Load(int3(i.pos.xy, 0)).rgb, 1); }
float4 PSUp(V i) : SV_Target { return float4(Box4(gA, i.uv), 1); }  // added onto the larger level

// Smooths the noisy ambient occlusion along one axis (gTexel = (1,0) or (0,1)) without blurring
// across depth edges. gA = occlusion, gB = depth buffer; gThreshold / gIntensity hold the two
// projection terms that turn a depth value into a distance.
float4 PSAoBlur(V i) : SV_Target {
    int2 p = int2(i.pos.xy);
    int2 dir = int2(gTexel);
    float zc = gIntensity / (gB.Load(int3(p, 0)).r - gThreshold);
    float sum = 0, wsum = 0;
    for (int k = -4; k <= 4; ++k) {
        int2 q = p + dir * k;
        float z = gIntensity / (gB.Load(int3(q, 0)).r - gThreshold);
        float w = exp(-k * k / 8.0) * saturate(1.0 - abs(z - zc) / (0.04 * zc * max(abs(k), 1)));
        sum += gA.Load(int3(q, 0)).r * w;
        wsum += w;
    }
    return sum / max(wsum, 1e-4);
}

// scene + bloom, then a tone curve that leaves normal colours alone and compresses the highlights
float4 PSComposite(V i) : SV_Target {
    float3 c = ToLinear(gA.SampleLevel(gLin, i.uv, 0).rgb);
    if (gDebugAo > 0.5) return float4(gC.Load(int3(i.pos.xy, 0)).rrr, 1);
    c *= lerp(1.0, gC.Load(int3(i.pos.xy, 0)).r, gAoStrength);
    c += Box4(gB, i.uv) * gIntensity;
    float k = gKnee;
    float3 over = max(c - k, 0) / (1 - k);
    c = min(c, k) + (1 - k) * (1 - exp(-over));
    return float4(pow(c, 1.0 / 2.2), 1);
}
)POST";

// Constant buffer b1 of kAoShader (cbuffer AoCB).
struct AoCB {
    float invView[16];
    float projInfo[4];  // 1/P11, 1/P22, P33, P43
    float size[4];      // width, height, 1/width, 1/height
    float range, fadeStart, fadeEnd, bias;
};
static_assert(sizeof(AoCB) == 112, "AoCB must match cbuffer AoCB in kAoShader");

// Ray-traced ambient occlusion: for every pixel of the 3D scene, how much of the sky dome right
// above the surface is blocked by nearby geometry. Compiled to DXIL by build.ps1.
inline const char kAoShader[] = R"AO(
#pragma pack_matrix(row_major)

struct Inst {  // the same as in kFfpShader (C++: InstData)
    uint vbSrv, ibSrv, texSrv, flags;
    uint uvBase, stride, idxStart;
    float alphaScale;
};
cbuffer AoCB : register(b1) {  // C++: AoCB
    float4x4 gInvView;
    float4 gProjInfo;   // 1/P11, 1/P22, P33, P43
    float4 gSize;       // width, height, 1/width, 1/height
    float gRange, gFadeStart, gFadeEnd, gBias;
};
Texture2D<float> gDepth : register(t0);
StructuredBuffer<Inst> gInst : register(t1);
RaytracingAccelerationStructure gTlas : register(t2);
SamplerState gSamp : register(s1);

// = kHlslFullscreen with BL_FULL_NO_UV (this text is compiled alone by build.ps1)
struct V {
    float4 pos : SV_Position;
};

V VSFull(uint id : SV_VertexID) {
    V o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// view-space position of a pixel (the scene is drawn half a pixel off, as Direct3D 9 does)
float3 ViewPos(int2 p) {
    float z = gProjInfo.w / (gDepth.Load(int3(p, 0)) - gProjInfo.z);
    float2 ndc = float2(p.x * gSize.z * 2 - 1, 1 - p.y * gSize.w * 2);
    return float3(ndc.x * gProjInfo.x * z, ndc.y * gProjInfo.y * z, z);
}

// Opacity of a triangle at the point where a ray crosses it (texture alpha x material alpha).
// The same as HitAlpha in kFfpShader (there with gShadowSamp): change both together.
float HitAlpha(Inst inst, uint prim, float2 bc) {
    if (inst.flags & 2) return inst.alphaScale;  // no texture alpha: the material alone
    ByteAddressBuffer ib = ResourceDescriptorHeap[NonUniformResourceIndex(inst.ibSrv)];
    ByteAddressBuffer vb = ResourceDescriptorHeap[NonUniformResourceIndex(inst.vbSrv)];
    uint first = inst.idxStart + prim * 3;
    uint3 idx;
    if (inst.flags & 1) {
        idx = ib.Load3(first * 4);
    } else {
        uint addr = first * 2;
        uint2 w = ib.Load2(addr & ~3u);
        idx = (addr & 2) ? uint3(w.x >> 16, w.y & 0xffff, w.y >> 16) : uint3(w.x & 0xffff, w.x >> 16, w.y & 0xffff);
    }
    float2 uv0 = asfloat(vb.Load2(inst.uvBase + idx.x * inst.stride));
    float2 uv1 = asfloat(vb.Load2(inst.uvBase + idx.y * inst.stride));
    float2 uv2 = asfloat(vb.Load2(inst.uvBase + idx.z * inst.stride));
    float2 uv = uv0 * (1 - bc.x - bc.y) + uv1 * bc.x + uv2 * bc.y;
    Texture2D tex = ResourceDescriptorHeap[NonUniformResourceIndex(inst.texSrv)];
    return saturate(tex.SampleLevel(gSamp, uv, 0).a * inst.alphaScale);
}

float Occluded(float3 origin, float3 dir, float tmin) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = gRange;
    // Faces the game does not draw (seen from behind, back-face culling) do not count either:
    // otherwise invisible sides of models would darken what is seen through them.
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES |
             RAY_FLAG_CULL_BACK_FACING_TRIANGLES> q;
    q.TraceRayInline(gTlas, RAY_FLAG_NONE, 0xFF, ray);
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        // glass and other translucent surfaces do not darken what is next to them
        if (HitAlpha(gInst[q.CandidateInstanceID()], q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()) > 0.9)
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1.0 : 0.0;
}

float PSAo(V i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float d = gDepth.Load(int3(p, 0));
    if (d >= 1.0) return 1.0;  // sky
    float3 P = ViewPos(p);
    if (P.z >= gFadeEnd) return 1.0;

    // surface normal from the depth buffer; of each pair of neighbours, the one on the same surface
    float3 l = ViewPos(p + int2(-1, 0)), r = ViewPos(p + int2(1, 0));
    float3 u = ViewPos(p + int2(0, -1)), dn = ViewPos(p + int2(0, 1));
    float3 dx = abs(l.z - P.z) < abs(r.z - P.z) ? P - l : r - P;
    float3 dy = abs(u.z - P.z) < abs(dn.z - P.z) ? P - u : dn - P;
    float3 n = normalize(cross(dy, dx));
    if (dot(n, P) > 0) n = -n;

    float3 wp = mul(float4(P, 1), gInvView).xyz;
    float3 wn = normalize(mul(n, (float3x3)gInvView));
    float3 t = normalize(abs(wn.y) < 0.99 ? cross(wn, float3(0, 1, 0)) : cross(wn, float3(1, 0, 0)));
    float3 b = cross(wn, t);
    float bias = gBias * max(1.0, P.z / 25.0);
    float3 origin = wp + wn * bias * 2;

    // 4 rays spread over the hemisphere; the pattern repeats every few pixels and is blurred afterwards
    float noise = frac(52.9829189 * frac(dot(float2(p), float2(0.06711056, 0.00583715))));
    float occ = 0;
    for (int k = 0; k < 4; ++k) {
        float u1 = (k + noise) * 0.25;
        float phi = 6.2831853 * frac(noise * 3.7 + k * 0.618034);
        float rr = sqrt(u1);
        float3 dir = t * (rr * cos(phi)) + b * (rr * sin(phi)) + wn * sqrt(1 - u1);
        occ += Occluded(origin, dir, bias);
    }
    float ao = 1.0 - occ * 0.25;
    return lerp(ao, 1.0, saturate((P.z - gFadeStart) / max(gFadeEnd - gFadeStart, 1e-3)));
}
)AO";

// The constant buffers of kGlassShader - GlassCB (b0): the glass pass, our blades and the motion vectors of both;
// RainCB (b1): the passes of one update on the water map - made from the one table, glasscb.hlsl (it says what
// each float is): a row is a member holding its four floats by name. A row is four floats, so in the shader's
// cbuffer each row fills one 16-byte register of its own (HLSL's packing: a variable does not straddle a
// register, and four floats leave nothing over); here each row is 16 bytes at 16 x its number, which the
// assertions below hold.
#define BL_CB(T, reg) struct T {
#define BL_ROW(p, row, a, b, c, d) struct { float a, b, c, d; } row;
#define BL_CB_END };
#include "glasscb.hlsl"
#undef BL_CB
#undef BL_ROW
#undef BL_CB_END
#define BL_CB(T, reg) static_assert(sizeof(T) == 0
#define BL_ROW(p, row, a, b, c, d) + 4 * sizeof(float)
#define BL_CB_END , "a row of glasscb.hlsl is four floats, nothing between two");
#include "glasscb.hlsl"
#undef BL_CB
#undef BL_ROW
#undef BL_CB_END
// The names of a buffer's floats, "<row>.<name>" in their order, a space after each (kGlassCBNames,
// kRainCBNames): the test dump of the water writes them next to the values ([Test] GlassDump, glassgpu.h:
// writeGlassDump), and its readers look every constant up by its name.
#define BL_CB(T, reg) inline constexpr char k##T##Names[] =
#define BL_ROW(p, row, a, b, c, d) #row "." #a " " #row "." #b " " #row "." #c " " #row "." #d " "
#define BL_CB_END ;
#include "glasscb.hlsl"
#undef BL_CB
#undef BL_ROW
#undef BL_CB_END
// The same table as the text the glass shader's `#include "glasscb.hlsl"` is served at run time (ShaderIncludes,
// d3dutil.cpp): written back here from the file, row by row, without its comments - so the run-time shader and
// build.ps1's check of the file itself read one table.
inline const char kHlslGlassCbName[] = "glasscb.hlsl";
#define BL_CB(T, reg) "BL_CB(" #T ", " #reg ")\n"
#define BL_ROW(p, row, a, b, c, d) "BL_ROW(" #p ", " #row ", " #a ", " #b ", " #c ", " #d ")\n"
#define BL_CB_END "BL_CB_END\n"
inline const char kHlslGlassCb[] =
#include "glasscb.hlsl"
    ;
#undef BL_CB
#undef BL_ROW
#undef BL_CB_END

// `#include "glasswiper.hlsl"` of the glass shader: the water map's place on the picture and the wiper mask, the one text the CPU half compiles as
// well (src/glasswiper.hlsl; wiper-header.ps1 writes it into glasswiper_hlsl.h as kHlslGlassWiper).
inline const char kHlslGlassWiperName[] = "glasswiper.hlsl";

// Rain on the cab's front glass and the windscreen wipers (weather rain / heavyrain, docs/GLASS_RAIN_DESIGN.md;
// the scheme was designed with an existing screen-space rain effect as a guide). The water lies in a map (RGBA
// 16-bit float: R the water's height, G and B its normal's x and y as n x 0.5 + 0.5) that lies on a glass wider than the picture, with square texels, fixed
// to the cab's panel over the panel's range (glasswiper.hlsl: GlassMapOfPicture with the place glassparts.h's
// glassMapPlace chose, the rows map of both buffers) and as many glass units across and down as that range needs
// (the row extent of RainCB: the update's lengths are glass units); each frame's view
// (glassview.h) says where it lies on the screen then. At most 20 times a second the renderer
// updates it through a second texture of the same kind, "temp": PSRainStamp writes the new still drops of
// the tiling drop pattern into temp's green, PSRainStrip adds the running drops' strips (the dot texture) to its three colours,
// PSRainMerge adds the old map's height, a little drier, to its red, and PSRainFinal makes the new map from
// temp: the height (new drops take the old water away where they land and leave their core), the normal from
// the height, and nothing where the update's wipe mask says it is wiped (written before by PSWipeStamp - the
// vehicle's wiper parts as BVE draws them - and PSWipeBand - our own wiper, a test tool). PSGlass draws the picture of the Unreal Engine application
// seen through the map every frame, in place of the plain copy and before BVE's cab panel (the panel's frame
// covers what is not glass): shifted by the normal as the engine's "pixel normal offset" refraction does it.
// Our own blades (PSBlades) are blended over it. Under frame generation PSGlassMotion and PSBladeMotion write
// the motion of what is on the glass over the scene's motion vectors.
inline const char kGlassShader[] = R"GLASS(
// the constants: cbuffer GlassCB (b0) with the floats g_<row>_<name> and cbuffer RainCB (b1) with r_<row>_<name>,
// from the table the C++ side makes its structs of (glasscb.hlsl)
#define BL_CB(T, reg) cbuffer T : register(reg) {
#define BL_ROW(p, row, a, b, c, d) float p##_##row##_##a, p##_##row##_##b, p##_##row##_##c, p##_##row##_##d;
#define BL_CB_END };
#include "glasscb.hlsl"
struct StripVertex {  // C++: GlassStripVertex
    float4 a;  // x, y on the map (its UV: shares of the texture, whatever its extent); u, v in the strip's profile
};
Texture2D gA : register(t0);    // the application's picture
Texture2D gMap : register(t1);  // glass pass: the water map; an update's passes: the texture they read (pattern, old map, temp)
StructuredBuffer<StripVertex> gStrips : register(t2);
Texture2D<float> gSceneDepth : register(t3);  // the application's depth (reversed Z, infinite far plane), when it is shared
Texture2D gDot : register(t4);  // an update's passes: the running drops' dot
Texture2D<float> gKeep : register(t5);  // PSRainFinal: the update's wipe mask (what of the water stays: 1 all, 0 none)
Texture2D<uint> gOpaque : register(t6);  // PSWipeStamp: the pooled image of the wiper part being stamped (glasswipe.h: GlassOpaqueMips)
struct WipeRecord {  // C++: glassgpu.cpp's WipeRecord - a stamp (glasswipe.h) with its corners in map texels
    float4 x, y, u, v;
    float4 map;      // the map's width and height, texels
};
StructuredBuffer<WipeRecord> gWipes : register(t7);  // VSWipeStamp, PSWipeStamp: the stamps of one part image
SamplerState gLin : register(s0);     // linear, clamped
SamplerState gWrap : register(s1);    // linear between texels and mip levels, repeating
SamplerState gPatternSampler : register(s2);  // an update's passes: the pattern's and the dot's (GlassRainParams::textureAnisotropy), repeating

#include "fullscreen.hlsl"
#include "glasswiper.hlsl"

// ---- an update of the map

// New still drops into temp's green. The drop pattern (R the drop's height, B its id) is repeated over the
// glass, placed anew by the update's random number: scaled (repetitions per glass unit), shifted, turned about
// (0.5, 0.5), and read with gPatternSampler and a bias on the level of detail (GlassRainParams::dropMipBias).
// Only the drops whose id lies in the band between the last "drop time" and this one are kept (GlassDropKept);
// the ids of each repetition of the pattern are shifted by its column and its row (the two parts of the
// floor of the pattern's coordinate, added). The pattern is placed on the unit coordinates g (the map's UV
// times its extent), and the point it is turned about is a fixed point of g - not the map's middle - so the
// drops stamped at g are the same for every extent (a wider map is more of the same glass).
float4 PSRainStamp(V i) : SV_Target {
    float rnd = r_drop_random;
    float2 g = i.uv * float2(r_extent_x, r_extent_y);
    float2 uv = g * lerp(r_drop2_scaleMin, r_drop2_scaleMax, rnd) + (rnd + float2(r_drop2_offsetU, r_drop2_offsetV));
    float a = rnd * r_drop3_rotateSpeed, c = cos(a), s = sin(a);
    float2 d = uv - 0.5;
    float2 p = float2(d.x * c - d.y * s, d.x * s + d.y * c) + 0.5;
    float4 t = gMap.SampleBias(gPatternSampler, p, r_drop3_mipBias);
    float2 tile = floor(p);
    float id = fmod(t.b + rnd + frac((tile.x + tile.y) * r_drop3_tileStep), 1);
    return float4(0, GlassPow(t.r, r_drop_exp) * GlassDropKept(id, r_drop_start, r_drop_end, r_drop3_keepSharp), 0, 1);
}

// The running drops' strips, added to temp's red, green and blue alike (drawn white): the dot texture, read
// with gPatternSampler - the body between the drop's two places reads its middle row all along, a
// cap at either end one half of it.
struct SV {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};
SV VSRainStrip(uint vid : SV_VertexID) {
    StripVertex s = gStrips[vid];
    SV o;
    o.pos = float4(s.a.x * 2 - 1, 1 - s.a.y * 2, 0, 1);
    o.uv = s.a.zw;
    return o;
}
float4 PSRainStrip(SV i) : SV_Target {
    float t = gDot.Sample(gPatternSampler, i.uv).r;
    return float4(t, t, t, 0);
}

// The old map's height, a little drier, added to temp's red.
float4 PSRainMerge(V i) : SV_Target { return float4(gMap.Load(int3(i.pos.xy, 0)).r * r_merge_keep, 0, 0, 0); }

// The wipe mask of an update (an R32 float target the map's size, set to 1 before; both writers blend by the
// minimum): what of the water stays at a texel, 1 all of it, 0 none. A 32-bit float so that our own wiper's
// soft band edge reaches the map's pass exactly as that pass worked it out itself before the mask (the
// regression anchor of test/glasswarp.cpp).
// Writer 1: the stamps of the vehicle's drawn wiper parts: none of the water stays in a texel the stamp wipes -
// the part opaque anywhere in it (glasswiper.hlsl's rule, the CPU's too). Each stamp is drawn as its quad grown
// by 0.75 texel on every side (more than half a texel's diagonal: every texel whose square touches the quad has
// its centre inside), or its box grown by a texel where a corner is sharper than 41 degrees; PSWipeStamp decides
// each texel by the rule itself, from the stamp (no value is interpolated). A stamp that cannot wipe
// (GlassWipeValid) is drawn as nothing.
struct WipeV {
    float4 pos : SV_Position;
    nointerpolation uint id : TEXCOORD0;
};
static const float kWipeGrow = 0.75;
WipeV VSWipeStamp(uint vid : SV_VertexID) {
    WipeRecord r = gWipes[vid / 6];
    const uint corner[6] = {0, 1, 2, 0, 2, 3};
    uint k = corner[vid % 6];
    float2 p[4] = {float2(r.x.x, r.y.x), float2(r.x.y, r.y.y), float2(r.x.z, r.y.z), float2(r.x.w, r.y.w)};
    WipeV o;
    o.id = vid / 6;
    float2 q = p[k];
    if (GlassWipeValid(p[0], p[1], p[2], p[3]) < 0.5) {
        q = p[0];  // (all six at one point: nothing drawn)
    } else {
        float area = 0;
        [unroll] for (int j = 0; j < 4; ++j) area += GlassWipeCross(p[j].x, p[j].y, p[(j + 1) % 4].x, p[(j + 1) % 4].y);
        float turn = area > 0 ? 1 : -1;
        // each corner moved out to where its two edges, each moved out by kWipeGrow, meet (n1 + n2) / (1 + n1.n2)
        bool sharp = false;
        float2 grown = q;
        [unroll] for (int c = 0; c < 4; ++c) {
            float2 e1 = p[c] - p[(c + 3) % 4], e2 = p[(c + 1) % 4] - p[c];
            float2 n1 = turn * float2(e1.y, -e1.x) / length(e1), n2 = turn * float2(e2.y, -e2.x) / length(e2);
            float meet = 1 + dot(n1, n2);
            sharp = sharp || meet < 0.25;  // (a corner sharper than 41 degrees inside: its tip would go past 2.1 texels)
            if (c == (int)k) grown = p[c] + kWipeGrow * (n1 + n2) / max(meet, 0.25);
        }
        if (sharp) {
            float2 lo = min(min(p[0], p[1]), min(p[2], p[3])) - 1, hi = max(max(p[0], p[1]), max(p[2], p[3])) + 1;
            const float2 box[4] = {lo, float2(hi.x, lo.y), hi, float2(lo.x, hi.y)};
            grown = box[k];
        }
        q = grown;
    }
    o.pos = float4(q.x / r.map.x * 2 - 1, 1 - q.y / r.map.y * 2, 0, 1);
    return o;
}
float PSWipeStamp(WipeV i) : SV_Target {
    WipeRecord r = gWipes[i.id];
    float2 p0 = float2(r.x.x, r.y.x), p1 = float2(r.x.y, r.y.y), p2 = float2(r.x.z, r.y.z), p3 = float2(r.x.w, r.y.w);
    float2 t0 = float2(r.u.x, r.v.x), t1 = float2(r.u.y, r.v.y), t2 = float2(r.u.z, r.v.z), t3 = float2(r.u.w, r.v.w);
    float2 c = floor(i.pos.xy);  // the texel's top left corner
    if (GlassWipeTouches(c, p0, p1, p2, p3) < 0.5) return 1;
    float2 lo = GlassWipeFoot(0, c, p0, p1, p2, p3, t0, t1, t2, t3);
    float2 hi = GlassWipeFoot(1, c, p0, p1, p2, p3, t0, t1, t2, t3);
    if (lo.x > hi.x || lo.y > hi.y) return 1;
    uint width, height, levels;
    gOpaque.GetDimensions(0, width, height, levels);
    float2 size = float2(width, height);
    float level = GlassWipeLevel(lo, hi, size, levels);
    float2 a = GlassWipeTexel(lo, level, size), b = GlassWipeTexel(hi, level, size);
    [loop] for (float y = a.y; y <= b.y; y += 1)  // (at most 4 x 8 texels: GlassWipeLevel)
        [loop] for (float x = a.x; x <= b.x; x += 1)
            if (gOpaque.Load(int3(x, y, level)) != 0) return 0;
    return 1;
}
// Writer 2: our own wiper (the test tool [Test] OwnWiper): the band its blades passed in this update - between
// the lowest and the highest blade position, with the soft edge wipeSharp - of each of its blades.
float PSWipeBand(V i) : SV_Target {
    float keep = 1;
    [unroll] for (int b = 0; b < 2; ++b) {
        if (b < (int)r_picture_blades) {
            float2 m = WiperBladeMask(GlassPictureOfMap(i.uv, r_picture_width, r_picture_glassWidth, r_map_aspect, float2(r_map_atU, r_map_atV)) - (b == 0 ? float2(r_pivots_x0, r_pivots_y0) : float2(r_pivots_x1, r_pivots_y1)), r_sweep_length, r_picture_rubberStart, r_sweep_angle0, r_sweep_angle1);
            keep *= 1 - (1 - saturate((r_wipe_from - m.x) * r_merge_wipeSharp)) * (1 - saturate((m.x - r_wipe_to) * r_merge_wipeSharp)) * m.y;
        }
    }
    return keep;
}

// The new map from temp (R the old height and this update's strips, G the new still drops and the strips, B
// the strips): the height - a new drop takes the old water away where it lies and leaves its own core; the
// normal from temp's red here and a little to the right and below (the engine's NormalFromHeightmap: not made
// unit length; the step is normalOffset glass units, so normalOffset / extent of the
// map's UV on each axis) - so from the old height, and from a running drop's strip as it is drawn in this update;
// and dry (height 0, a flat normal) as far as the update's wipe mask says. Which wiper wiped, and its shape, this
// pass does not know.
float4 PSRainFinal(V i) : SV_Target {
    float3 t = gMap.Load(int3(i.pos.xy, 0)).rgb;
    float h = GlassNewHeight(t.r, t.g, t.b, r_finish_eraseStill, r_finish_eraseMoving, r_finish_coreExpStill, r_finish_coreExpMoving);
    float h0 = gMap.SampleLevel(gWrap, i.uv, 0).r;
    float hx = gMap.SampleLevel(gWrap, i.uv + float2(r_merge_normalOffset * r_extent_invX, 0), 0).r;
    float hy = gMap.SampleLevel(gWrap, i.uv + float2(0, r_merge_normalOffset * r_extent_invY), 0).r;
    float2 n = float2(h0 - hx, h0 - hy) * r_merge_normalIntensity;
    float keep = gKeep.Load(int3(i.pos.xy, 0));
    return float4(lerp(float3(kGlassDryHeight, kGlassFlatNormal, kGlassFlatNormal), float3(h, n * 0.5 + 0.5), keep), kGlassMapAlpha);
}
)GLASS" R"GLASS2(
// (one string in two pieces, each its own delimiter: MSVC takes no piece longer than 16380 bytes - a longer one
// is the compile error C2026, so the build itself says when a piece has grown too long; the pieces split where
// the update ends and the glass pass begins - and build.ps1's shader check joins them by their delimiters, in
// this order)

// ---- the glass pass

// the scene's distance from the eye at a pixel, cm
float SceneCm(float2 px) { return g_depth2_nearCm / max(gSceneDepth.Load(int3(px, 0)), 1e-12); }

// This frame's view (glasswiper.hlsl: GlassViewPoint; glasscb.hlsl: the rows toMap, toScreen, toPrev): a screen
// pixel to the map's shares, the map back to the screen, a pixel to the same glass point's pixel in the frame
// before; and a screen pixel to the glass pixels (the default view's pixels, fixed to the map) and back.
float2 ToMap(float2 px) {
    return GlassViewPoint(px, g_toMap0_m0, g_toMap0_m1, g_toMap0_m2, g_toMap1_m0, g_toMap1_m1, g_toMap1_m2, g_toMap2_m0, g_toMap2_m1, g_toMap2_m2);
}
float2 ToScreen(float2 uv) {
    return GlassViewPoint(uv, g_toScreen0_m0, g_toScreen0_m1, g_toScreen0_m2, g_toScreen1_m0, g_toScreen1_m1, g_toScreen1_m2, g_toScreen2_m0, g_toScreen2_m1,
                          g_toScreen2_m2);
}
float2 ToPrevious(float2 px) {
    return GlassViewPoint(px, g_toPrev0_m0, g_toPrev0_m1, g_toPrev0_m2, g_toPrev1_m0, g_toPrev1_m1, g_toPrev1_m2, g_toPrev2_m0, g_toPrev2_m1, g_toPrev2_m2);
}
float2 GlassOfScreen(float2 px) { return GlassPictureOfMap(ToMap(px), g_screen_width, g_refract_glassWidth, g_map_aspect, float2(g_map_atU, g_map_atV)); }
float2 ScreenOfGlass(float2 d) { return ToScreen(GlassMapOfPicture(d, g_screen_width, g_refract_glassWidth, g_map_aspect, float2(g_map_atU, g_map_atV))); }

// The water at a pixel: its height that shows (z) and its normal's x and y - the map's two values cut to 0..1
// before the 0.5 is taken off, at the look's strength (GlassRainParams::lookMul), weaker where the scene lies
// close behind the glass. The map is read where this frame's view puts the pixel; a pixel outside the map has no water (the map lies over the panel's range and covers it, as many
// glass units as that takes, unless the range is longer than GlassRainParams::mapTexelsMost allows: glassparts.h,
// glassMapOnPanel). (The map is read with the repeating sampler, no nearer its edges than half a
// texel of its texture, so that it does not take in the opposite edge.)
float3 Water(float2 px) {
    if (g_look_water < 0.5) return 0;  // (no water drawn: no bend, no motion of it either)
    float2 uv = ToMap(px);
    if (!(uv.x >= 0 && uv.x <= 1 && uv.y >= 0 && uv.y <= 1)) return 0;
    float2 edge = float2(g_edge_halfTexelU, g_edge_halfTexelV);
    float3 w = gMap.SampleLevel(gWrap, clamp(uv, edge, 1 - edge), 0).rgb;
    float mul = g_look_normal;
    if (g_depth_given > 0.5) mul *= clamp((SceneCm(px) - g_depth_glassCm) * g_depth_perCm, g_depth_lookMin, 1);
    return float3((saturate(w.gb) - 0.5) * 2 * mul, w.r * g_look_fade);
}
// The engine's refraction by the normal ("pixel normal offset"), as its distortion passes make it: the picture's
// shift at a pixel through water of normal n (UV; 0: none). The glass faces the eye, so the shift is the
// normal's x and y times refraction - 1 and the engine's constants in a fixed view - a shift on the glass,
// so a fixed number of the map's texels (the default view's shares of the picture), which this frame's view
// takes to the screen (a zoom makes it larger, as a real drop's); a normal whose refraction - 1 share is below a
// pixel of that view is none; nothing in front of the glass is drawn into it (the shift fades out within 1 cm
// behind the glass); the engine keeps the shift in a buffer of few levels, scaled up (at most 1 there, in
// steps); and a shift that leads out of the picture is none.
float2 Bend(float2 px, float2 n) {
    if (all(abs(n) * g_refract_index < float2(g_depth2_pixelU, g_depth2_pixelV))) return 0;
    float2 size = float2(g_screen_width, g_screen_height), inv = float2(g_screen_invWidth, g_screen_invHeight);
    float2 to = ScreenOfGlass(GlassOfScreen(px) - n * g_refract_shift * size);
    if (to.x == kGlassNowhere) return 0;
    float2 uv = px * inv, shift = to * inv - uv;
    if (g_depth_given > 0.5) shift *= saturate(SceneCm((uv + shift) * size) - g_depth_glassCm);
    shift = sign(shift) * round(saturate(abs(shift) * g_refract_bufferScale) * g_depth2_bufferLevels) / (g_depth2_bufferLevels * g_refract_bufferScale);
    float2 at = uv + shift;
    return all(at >= 0) && all(at <= 1) ? shift : 0;
}

float4 PSGlass(V i) : SV_Target {
    float2 px = i.pos.xy;
    float3 c = gA.Load(int3(px, 0)).rgb;
    if (g_look_water > 0.5) {
        // Whether a place is shifted is a yes or no, so one read of the picture at the shifted place would leave
        // the water's edges as stairs: four places in the pixel each do their one read and the pixel is their
        // mean. A pixel where none of them finds anything keeps the picture as it is, bit
        // for bit.
        float3 sum = 0;
        bool changed = false;
        for (int k = 0; k < 4; k++) {
            float2 p = px + float2(k & 1, k >> 1) * 0.5 - 0.25;
            float3 w = Water(p);
            float3 s = c;
            float2 shift = Bend(p, w.xy);
            if (any(shift != 0)) {
                s = gA.SampleLevel(gLin, p * float2(g_screen_invWidth, g_screen_invHeight) + shift, 0).rgb;
                changed = true;
            }
            // the water's own colour over it, by its own opacity
            float a = g_look_opacity * w.z;
            if (a > 0) changed = true;
            sum += s * (1 - a) + float3(g_tint_red, g_tint_green, g_tint_blue) * w.z * a;
        }
        if (changed) c = sum * 0.25;
    }
    // alpha 1, as the plain copy leaves it (PSCopy) and as Direct3D 9's back buffer without alpha reads: BVE's
    // draws after it may blend by the destination's alpha (the renderer takes their blend factors as given)
    return float4(c, 1);
}

// ---- our own blades (full screen, blended over everything: c x (1 - 0.93 a) + 0.008 a)

// How much of a blade covers the glass pixel px (0..1; glass pixels: the default view's, fixed to the map, in
// which our wiper's fan, the window and the blades' sizes are given), and which blade (the one that covers it
// most).
float BladeCover(float2 px, out int which) {
    which = 0;
    float m = g_bladeSize_hubRadius;
    if (px.x < g_visible_left - m || px.x > g_visible_right + m || px.y < g_visible_top - m || px.y > g_visible_bottom + m) return 0;
    // dark, close to the eye (out of focus), smeared by their own motion
    const float bw = g_bladeSize_softEdge;
    float2 e = float2(cos(g_blade_angle), -sin(g_blade_angle));
    float2 n = float2(-e.y, e.x);
    float a = 0;
    [unroll] for (int b = 0; b < 2; ++b) {
        if (b < (int)g_wiper_blades) {
            float2 q = px - (b == 0 ? float2(g_pivot0_x, g_pivot0_y) : float2(g_pivot1_x, g_pivot1_y));
            float al = dot(q, e), ac = abs(dot(q, n));
            float L = g_wiper_length;
            float wArm = g_bladeSize_armWidth, wRub = g_bladeSize_rubberWidth;
            float sweep = GlassBladeSmear(al, g_blade_moved, wRub, g_wiper_smearMax);
            float w1 = wArm + sweep, w2 = wRub + sweep;
            float aArm = (wArm / w1) * smoothstep(w1 * 0.5 + bw, w1 * 0.5 - bw, ac) * smoothstep(-bw, bw, al) *
                         smoothstep(bw, -bw, al - L * 0.97);
            float aRub = (wRub / w2) * smoothstep(w2 * 0.5 + bw, w2 * 0.5 - bw, ac) *
                         smoothstep(-bw, bw, al - L * g_wiper_rubberStart) * smoothstep(bw, -bw, al - L);
            float aHub = smoothstep(g_bladeSize_hubRadius + bw, g_bladeSize_hubRadius - bw, length(q));
            float ab = max(max(aArm, aRub * 0.97), aHub);
            if (ab > a) a = ab, which = b;
        }
    }
    return a;
}
float4 PSBlades(V i) : SV_Target {
    int which;
    float a = BladeCover(GlassOfScreen(i.pos.xy), which);
    if (a <= 0) discard;
    return float4(0.008 * a, 0.008 * a, 0.008 * a, 0.93 * a);
}

// ---- motion vectors for frame generation: drawn over the scene's (kFgShader's PSMotion) into its R16G16
// target, where what is on the glass shows. A vector leads to where the pixel was in the frame before, in
// shares of the screen.

// The water is fixed to the glass: where it bends the picture (the same shift as PSGlass), the glass's own
// motion - the pixel the same glass point had in the frame before (exactly 0 when toPrevious is exactly the
// identity, as the CPU half hands it when the view did not move; a toPrevious that is the identity only within
// rounding gives vectors of that rounding's size). A pixel whose glass point had no place in the frame before
// (beyond that view's horizon) keeps the scene's vector. (At the pixel's middle: a pixel only touched at one of
// PSGlass's four places is left to the scene's vector.)
float2 PSGlassMotion(V i) : SV_Target {
    float2 px = i.pos.xy;
    if (all(Bend(px, Water(px).xy) == 0)) discard;
    float2 before = ToPrevious(px);
    if (before.x == kGlassNowhere) discard;
    return (before - px) * float2(g_screen_invWidth, g_screen_invHeight);
}
// Our blades: each point of a blade where it was in the frame before - turned back about its pivot by the
// angle the blade moved since, about the pivot as it was then and as far out along the blade as it was then
// (glass pixels; the window and the blades can change between two frames), that glass point on the screen
// now, and its pixel in the frame before (the glass's own motion). What is more than 0.3 opaque takes the
// blade's motion; a mixed value would be the motion of neither. A point that is nowhere on the way (beyond the
// horizon of this view or of the one before) has no motion to give: the scene's vector stays.
float2 PSBladeMotion(V i) : SV_Target {
    int which;
    float2 px = i.pos.xy, d = GlassOfScreen(px);
    if (BladeCover(d, which) <= 0.3) discard;
    float2 pivot = which == 0 ? float2(g_pivot0_x, g_pivot0_y) : float2(g_pivot1_x, g_pivot1_y), q = d - pivot;
    float2 pivotThen = which == 0 ? float2(g_prevPivot_x0, g_prevPivot_y0) : float2(g_prevPivot_x1, g_prevPivot_y1);
    float a = atan2(-q.y, q.x) + (g_blade_angleBefore - g_blade_angle), r = length(q) * g_blade_lengthBefore / max(g_wiper_length, 1e-3);
    float2 now = ScreenOfGlass(pivotThen + r * float2(cos(a), -sin(a)));
    if (now.x == kGlassNowhere) discard;
    float2 before = ToPrevious(now);
    if (before.x == kGlassNowhere) discard;
    return (before - px) * float2(g_screen_invWidth, g_screen_invHeight);
}
)GLASS2";

// Root constants b0 of kFgShader (cbuffer C), 24 values.
struct FgCB {
    float clipToPrevClip[16];
    float size[4];    // width, height, 1 / width, 1 / height
    float object[4];  // x: how many times the application's object motion is added (0 = not at all); yzw unused
};
static_assert(sizeof(FgCB) == 24 * 4, "FgCB must match cbuffer C in kFgShader");

// Inputs of frame generation, NVIDIA DLSS or AMD FSR (docs/FRAMEGEN.md). Compiled at start-up, only with
// [Render] FrameGen on.
inline const char kFgShader[] = R"FG(
cbuffer C : register(b0) {               // C++: FgCB
    row_major float4x4 gClipToPrevClip;  // this picture's clip space -> the previous picture's (Unreal's matrices)
    float4 gSize;                        // width, height, 1 / width, 1 / height
    float4 gObject;                      // x: times the object motion is added (0 = not at all)
};
Texture2D<float> gDepth : register(t0);  // the application's depth (reversed Z, infinite far plane)
Texture2D gHudless : register(t1);       // the picture before the cab panel and the 2D
Texture2D gFinal : register(t2);         // the finished picture
Texture2D<float2> gObjectMotion : register(t3);  // the application's object motion (blf::ImageCamera::motionFromSeq)

#define BL_FULL_NO_UV
#include "fullscreen.hlsl"

struct MvOut {
    float2 mv : SV_Target0;     // to where the pixel was in the previous picture, screen units (0..1)
    float depth : SV_Target1;   // the depth, copied (the shared texture is rewritten by the application)
};

// Two parts. The camera's: where a pixel of standing scenery was follows from its depth and the two
// cameras alone (exact, whatever pictures were left out or shown twice in between). The object's: what
// the application's engine saw the pixel move beyond that (other trains: whatever the engine draws a
// velocity for) between its last two pictures, in the same units and direction, taken gObject.x times -
// the pictures shown here are not always the engine's last two (docs/FRAMEGEN.md).
MvOut PSMotion(V i) {
    int2 p = int2(i.pos.xy);
    float d = gDepth.Load(int3(p, 0));
    float2 uv = (float2(p) + 0.5) * gSize.zw;
    float4 clip = float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1);
    float4 prev = mul(clip, gClipToPrevClip);
    MvOut o;
    o.mv = 0;
    if (prev.w > 1e-6) {
        float2 pn = prev.xy / prev.w;
        o.mv = float2(pn.x * 0.5 + 0.5, 0.5 - pn.y * 0.5) - uv;
    }
    if (gObject.x != 0) o.mv += gObject.x * gObjectMotion.Load(int3(p, 0));  // (not read when unused: it may never have been written)
    o.depth = d;
    return o;
}

// The cab panel and BVE's 2D: wherever the finished picture differs from the one before them.
// Alpha 0 or 1 keeps "final = ui + (1 - alpha) * hudless" exact (premultiplied colour).
float4 PSUi(V i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float3 h = gHudless.Load(int3(p, 0)).rgb;
    float3 f = gFinal.Load(int3(p, 0)).rgb;
    return any(f != h) ? float4(f, 1) : float4(0, 0, 0, 0);
}
)FG";

// Root constants b0 of kLabelShader (cbuffer C), 8 values, seen by both shader stages.
struct LabelCB {
    float rect[4];    // left, top, width, height in pixels
    float target[4];  // 1 / width, 1 / height of the target
};
static_assert(sizeof(LabelCB) == 8 * 4, "LabelCB must match cbuffer C in kLabelShader");

// A small text label (the shown frame rate with frame generation): one quad, pixel for pixel from a
// texture that already holds the text on its translucent strip (premultiplied alpha).
inline const char kLabelShader[] = R"LB(
cbuffer C : register(b0) {  // C++: LabelCB
    float4 gRect;    // left, top, width, height in pixels
    float4 gTarget;  // 1 / width, 1 / height of the target
};
Texture2D gLabel : register(t0);

float4 VSLabel(uint id : SV_VertexID) : SV_Position {
    float2 c = float2(id & 1, id >> 1);  // triangle strip of 4
    float2 p = gRect.xy + c * gRect.zw;
    return float4(p.x * gTarget.x * 2 - 1, 1 - p.y * gTarget.y * 2, 0, 1);
}

float4 PSLabel(float4 pos : SV_Position) : SV_Target {
    return gLabel.Load(int3(int2(pos.xy - gRect.xy), 0));
}
)LB";

}  // namespace bl
