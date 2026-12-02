// Native ARM/NEON render-submission & visibility hooks for NFSC.exe.
//
// 1. 0x0071e660 Effect::SetTransforms (thiscall, ret 0xc; 0 direct callers, vtable +0x8):
//    Replaces 263 x86 instructions + 6-8 dynamic_call COM round-trips + x87 math with ARM NEON matrix/vector
//    transforms and direct FxEffect parameter writes. Setting native_transforms (default on).
// 2. 0x00727230 MeshFlush (cdecl, 9 callers, #1 Vita leaf at 7.3% CPU):
//    Replaces the 1,000-1,500 draws/frame flush loop + its direct helpers (0x71dfa0, 0x7234a0, 0x71dce0, 0x71de10,
//    0x71deb0, 0x71ecb0) with direct C++ Device/FxEffect calls (zero dynamic_call / lookup / guest-stack round-trips
//    on the hot path, redundant SetStreamSource & unchanged SetMaterial skips). Setting native_mesh_flush (default on).
// 3. 0x0079fdb0 SceneryBVH::Walk (thiscall, ret 4; 1 caller, #4 Vita leaf at 4.3% CPU):
//    Replaces the iterative BVH traversal + per-node allowPreemption + 64-bit frustum/size round-trips with a
//    register-resident ARM NEON BVH walk and inlined fast-cull pre-check (culling ~85% of instances before calling
//    sub_79fa60). Setting native_scenery_bvh (default on).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <winapi/d3d9_internal.h>
#include <winapi/d3d9_native.h>
#include <x86.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace nfsc
{

void sub_727230_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79fdb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79fa60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79afa0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_723600(win32::WinApplication* app, x86::CPU& cpu);
void sub_71e030(win32::WinApplication* app, x86::CPU& cpu);
void sub_71e540(win32::WinApplication* app, x86::CPU& cpu);
void sub_714cc0(win32::WinApplication* app, x86::CPU& cpu);
void sub_70ec20(win32::WinApplication* app, x86::CPU& cpu);
void sub_71ecb0(win32::WinApplication* app, x86::CPU& cpu);
void sub_71deb0(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a910_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a960(win32::WinApplication* app, x86::CPU& cpu);
void sub_7b39b0(win32::WinApplication* app, x86::CPU& cpu);
void sub_46efb0(win32::WinApplication* app, x86::CPU& cpu);
void sub_402800(win32::WinApplication* app, x86::CPU& cpu);
void sub_7472d0(win32::WinApplication* app, x86::CPU& cpu);
void sub_729320(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

win32::MethodPtr s_origSetTransforms = nullptr;

inline void mulMat4(const float* a, const float* b, float* out)
{
#ifdef __ARM_NEON
    const float32x4_t b0 = vld1q_f32(b + 0);
    const float32x4_t b1 = vld1q_f32(b + 4);
    const float32x4_t b2 = vld1q_f32(b + 8);
    const float32x4_t b3 = vld1q_f32(b + 12);
    for (int i = 0; i < 4; ++i)
    {
        const float32x4_t row = vld1q_f32(a + 4 * i);
        float32x4_t v = vmulq_lane_f32(b0, vget_low_f32(row), 0);
        v = vmlaq_lane_f32(v, b1, vget_low_f32(row), 1);
        v = vmlaq_lane_f32(v, b2, vget_high_f32(row), 0);
        v = vmlaq_lane_f32(v, b3, vget_high_f32(row), 1);
        vst1q_f32(out + 4 * i, v);
    }
#else
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out[i * 4 + j] = a[i * 4 + 0] * b[0 + j] + a[i * 4 + 1] * b[4 + j]
                           + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
#endif
}

inline void transformVec4(const float v[4], const float m[16], float out[4])
{
#ifdef __ARM_NEON
    const float32x4_t vv = vld1q_f32(v);
    float32x4_t r = vmulq_lane_f32(vld1q_f32(m + 0), vget_low_f32(vv), 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 4), vget_low_f32(vv), 1);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 8), vget_high_f32(vv), 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 12), vget_high_f32(vv), 1);
    vst1q_f32(out, r);
#else
    for (int j = 0; j < 4; ++j)
        out[j] = v[0] * m[0 + j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
#endif
}

inline void normalize3(const float in[3], float out[3])
{
    const float lenSq = in[0] * in[0] + in[1] * in[1] + in[2] * in[2];
    if (lenSq > 0.0f)
    {
        const float inv = 1.0f / std::sqrt(lenSq);
        out[0] = in[0] * inv;
        out[1] = in[1] * inv;
        out[2] = in[2] * inv;
    }
    else
    {
        out[0] = in[0];
        out[1] = in[1];
        out[2] = in[2];
    }
}

// Direct implementation of Effect::SetTransforms (0x0071e660); returns false only if fixed-function device lookup fails.
bool setTransformsCore(win32::WinApplication* app, x86::CPU& cpu, reg32 self, win32::d3d9::FxEffect* fx,
                       win32::d3d9::Device* dev, reg32 worldMatAddr, reg32 viewAddr, uint8_t flag)
{
    const reg32 curEffect = rc::ld32(0x00ab0ba4u);
    const reg32 lastEffect = rc::ld32(0x00b1f2e4u);
    const reg32 viewId = rc::ld32(viewAddr);
    const reg32 lastViewId = rc::ld32(0x00a651a4u);

    if (worldMatAddr == rc::ld32(0x00b1f2e8u) && curEffect == lastEffect && viewId == lastViewId)
        return true;

    const reg32 viewMatAddr = viewAddr + 0x100u;
    const reg32 projMatAddr = viewAddr + 0xc0u;
    const reg32 vpMatAddr = flag ? (viewAddr + 0x190u) : (viewAddr + 0x140u);
    const uint8_t usesShader = rc::ld8(self + 0x40u);

    if (__builtin_expect(!usesShader && !dev, 0))
    {
        win32::d3d9::Object* d = win32::d3d9::lookup(rc::ld32(0x00ab0abcu));
        if (!d || d->kind() != win32::d3d9::KindDevice)
            return false;
        dev = static_cast<win32::d3d9::Device*>(d);
    }

    if (viewId != lastViewId)
    {
        if (!usesShader)
        {
            dev->SetTransform(app, cpu, 2u, reinterpret_cast<const win32::d3d9::D3DMATRIX*>(rc::host(viewMatAddr)));
            dev->SetTransform(app, cpu, 3u, reinterpret_cast<const win32::d3d9::D3DMATRIX*>(rc::host(projMatAddr)));
        }
        rc::st32(0x00a651a4u, viewId);
    }
    else if (curEffect != lastEffect)
    {
        if (!usesShader)
        {
            dev->SetTransform(app, cpu, 2u, reinterpret_cast<const win32::d3d9::D3DMATRIX*>(rc::host(viewMatAddr)));
            dev->SetTransform(app, cpu, 3u, reinterpret_cast<const win32::d3d9::D3DMATRIX*>(rc::host(projMatAddr)));
        }
    }

    rc::st32(0x00b1f2e4u, curEffect);
    rc::st32(0x00b1f2e8u, worldMatAddr);

    const float* const world = reinterpret_cast<const float*>(rc::host(worldMatAddr));
    if (!fx)
        fx = win32::d3d9::fxLookup(rc::ld32(self + 0x44u));

    // [self + 0x1740]: transposed orthonormalized 3x3 world basis.
    if (const reg32 hNorm = rc::ld32(self + 0x1740u))
    {
        float r0[3], r1[3], r2[3];
        normalize3(world + 0, r0);
        normalize3(world + 4, r1);
        r2[0] = r0[1] * r1[2] - r0[2] * r1[1];
        r2[1] = r0[2] * r1[0] - r0[0] * r1[2];
        r2[2] = r0[0] * r1[1] - r0[1] * r1[0];
        const float nt[16] = {
            r0[0], r1[0], r2[0], 0.0f,
            r0[1], r1[1], r2[1], 0.0f,
            r0[2], r1[2], r2[2], 0.0f,
            0.0f,  0.0f,  0.0f,  1.0f,
        };
        win32::d3d9::fxSetMatrixDirect(fx, hNorm, nt);
    }

    // [self + 0x4f8]: cmWorldView = world * view.
    if (const reg32 hWv = rc::ld32(self + 0x4f8u))
    {
        float wv[16];
        mulMat4(world, reinterpret_cast<const float*>(rc::host(viewMatAddr)), wv);
        win32::d3d9::fxSetMatrixDirect(fx, hWv, wv);
    }

    // [self + 0x4d0]: cmWorld = world.
    if (const reg32 hW = rc::ld32(self + 0x4d0u))
        win32::d3d9::fxSetMatrixDirect(fx, hW, world);

    // Fixed-function world transform or shader WorldViewProj ([self + 0x1588]).
    if (!usesShader)
    {
        dev->SetTransform(app, cpu, 0x100u, reinterpret_cast<const win32::d3d9::D3DMATRIX*>(world));
    }
    else
    {
        float wvp[16];
        mulMat4(world, reinterpret_cast<const float*>(rc::host(vpMatAddr)), wvp);
        win32::d3d9::fxSetMatrixDirect(fx, rc::ld32(self + 0x1588u), wvp);
    }

    // [self + 0xd40] cvLocalEyePos and [self + 0xd68] cvLocalLightVec (via rigid inverse 0x70e5a0).
    const reg32 hEye = rc::ld32(self + 0xd40u);
    const reg32 hLight = rc::ld32(self + 0xd68u);
    if (hEye || hLight)
    {
        const float tx = -world[12], ty = -world[13], tz = -world[14];
        const float invWorld[16] = {
            world[0], world[4], world[8],  0.0f,
            world[1], world[5], world[9],  0.0f,
            world[2], world[6], world[10], 0.0f,
            tx * world[0] + ty * world[1] + tz * world[2],
            tx * world[4] + ty * world[5] + tz * world[6],
            tx * world[8] + ty * world[9] + tz * world[10],
            1.0f,
        };
        if (hEye)
        {
            const float* cam = reinterpret_cast<const float*>(rc::host(viewAddr + 0x40u));
            const float cam4[4] = { cam[0], cam[1], cam[2], 1.0f };
            float localEye[4];
            transformVec4(cam4, invWorld, localEye);
            win32::d3d9::fxSetVectorDirect(fx, hEye, localEye);
        }
        if (hLight)
        {
            const float* light = reinterpret_cast<const float*>(rc::host(rc::ld32(0x00b77f34u) + 0x160u));
            float localLight[4];
            transformVec4(light, invWorld, localLight);
            normalize3(localLight, localLight);
            win32::d3d9::fxSetVectorDirect(fx, hLight, localLight);
        }
    }

    // [self + 0xc78]: cmHeadlight1WVP = (world * headlightVP) * bias (sub_73fa80).
    if (const reg32 hHl = rc::ld32(self + 0xc78u))
    {
        const reg32 tech = rc::ld32(self + 0x1754u);
        if (tech && rc::ld32(tech + 0x14u) == 1u)
        {
            const float* hlVp = reinterpret_cast<const float*>(rc::host(0x00b47a90u + 9u * 0x1e0u + 0x140u));
            float tmp[16], hlMat[16];
            mulMat4(world, hlVp, tmp);
            for (int r = 0; r < 4; ++r)
            {
                const float w = tmp[r * 4 + 3];
                hlMat[r * 4 + 0] = 0.5f * (tmp[r * 4 + 0] + w);
                hlMat[r * 4 + 1] = 0.5f * (tmp[r * 4 + 1] + w);
                hlMat[r * 4 + 2] = 0.5f * (tmp[r * 4 + 2] + w);
                hlMat[r * 4 + 3] = w;
            }
            win32::d3d9::fxSetMatrixDirect(fx, hHl, hlMat);
        }
    }
    return true;
}

void nativeSetTransforms(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_enabled_setting;
    if (__builtin_expect(!s_enabled_setting.get("native_transforms", true), 0))
        return s_origSetTransforms(app, cpu);

    const reg32 sp = cpu.esp;
    if (!setTransformsCore(app, cpu, cpu.ecx, nullptr, nullptr, rc::ld32(sp + 4u), rc::ld32(sp + 8u),
                           rc::ld8(sp + 12u)))
        return s_origSetTransforms(app, cpu);
    cpu.esp = sp + 16u;
}

// ---- Native 0x00727230 MeshFlush helpers ---------------------------------------------------------------------------

inline win32::d3d9::Buffer* lookupBuffer(reg32 guest)
{
    win32::d3d9::Object* o = guest ? win32::d3d9::lookup(guest) : nullptr;
    return o && (o->kind() == win32::d3d9::KindVertexBuffer || o->kind() == win32::d3d9::KindIndexBuffer)
        ? static_cast<win32::d3d9::Buffer*>(o) : nullptr;
}

// Direct sub_71dce0: bind diffuse texture + stage-0 wrap modes + alpha-test/blend/zwrite/colorwrite states.
inline void applyTexAndBlendStates(win32::WinApplication* app, x86::CPU& cpu, win32::d3d9::Device* dev,
                                   reg32 eff, win32::d3d9::FxEffect* fx, reg32 diffTexGuest, reg32 flagsAddr)
{
    win32::d3d9::fxSetTextureDirect(fx, rc::ld32(eff + 0x660u), diffTexGuest);
    const uint32_t f = rc::ld32(flagsAddr);
    dev->SetSamplerState(app, cpu, 0u, 1u, (f >> 12) & 3u);
    dev->SetSamplerState(app, cpu, 0u, 2u, (f >> 14) & 3u);
    dev->SetRenderState(app, cpu, 0x0fu, (f >> 2) & 1u);
    dev->SetRenderState(app, cpu, 0x18u, (uint32_t(rc::ld8(flagsAddr + 3u)) & 0x0fu) << 4);
    dev->SetRenderState(app, cpu, 0x19u, 5u);
    dev->SetRenderState(app, cpu, 0x1bu, (f >> 3) & 1u);
    dev->SetRenderState(app, cpu, 0x13u, (f >> 4) & 0x0fu);
    dev->SetRenderState(app, cpu, 0x14u, (f >> 8) & 0x0fu);
    dev->SetRenderState(app, cpu, 0x0eu, f & 1u);
    dev->SetRenderState(app, cpu, 0xa8u, ((f & 0x400000u) | 0x380000u) >> 19);
}

// Direct sub_71de10: bind secondary textures (normal/misc/env/spec) from globals 0xb1db7c..0xb1db88.
inline void applyExtraTextures(reg32 eff, win32::d3d9::FxEffect* fx)
{
    if (const reg32 t0 = rc::ld32(0x00b1db7cu))
        if (const reg32 h = rc::ld32(eff + 0xf70u))
            win32::d3d9::fxSetTextureDirect(fx, h, t0);
    if (const reg32 t1 = rc::ld32(0x00b1db80u))
        if (const reg32 h = rc::ld32(eff + 0xca0u))
            win32::d3d9::fxSetTextureDirect(fx, h, t1);
    if (const reg32 t2 = rc::ld32(0x00b1db84u))
        if (const reg32 h = rc::ld32(eff + 0x12e0u))
            win32::d3d9::fxSetTextureDirect(fx, h, t2);
    if (const reg32 t3 = rc::ld32(0x00b1db88u))
        if (const reg32 h = rc::ld32(eff + 0xf98u))
            win32::d3d9::fxSetTextureDirect(fx, h, t3);
}

// Direct sub_71deb0: texture UV offset (handles 99%+ scrollMode 0 & 3 natively; falls back for animated scroll).
inline void applyTexScroll(win32::WinApplication* app, x86::CPU& cpu, reg32 scratchEsp,
                           reg32 eff, win32::d3d9::FxEffect* fx, reg32 texInfo)
{
    const reg32 hOff = rc::ld32(eff + 0x430u);
    if (!hOff || !texInfo)
        return;
    const uint8_t mode = rc::ld8(texInfo + 0x36u);
    if (mode == 0u)
    {
        if (rc::ld32(eff + 0x1778u) != 1u)
        {
            static const float Zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            win32::d3d9::fxSetVectorDirect(fx, hOff, Zero4);
            rc::st32(eff + 0x1778u, 1u);
        }
        return;
    }
    if (mode == 3u)
    {
        const float s = rc::ldf32(0x009e8b28u);
        const float off[4] = {
            float(int16_t(rc::ld16(texInfo + 0x42u))) * s,
            float(int16_t(rc::ld16(texInfo + 0x44u))) * s,
            0.0f, 0.0f
        };
        win32::d3d9::fxSetVectorDirect(fx, hOff, off);
        rc::st32(eff + 0x1778u, 0u);
        return;
    }
    cpu.esp = scratchEsp - 8u;
    rc::st32(cpu.esp + 4u, texInfo);
    cpu.ecx = eff;
    sub_71deb0(app, cpu);
}

inline void endCurrentEffect(win32::WinApplication* app, x86::CPU& cpu, reg32 scratchEsp,
                             reg32 eff, win32::d3d9::FxEffect* fx)
{
    win32::d3d9::fxEndPassDirect(fx);
    // eff->vtable[5]() (__thiscall, 0 stack args).
    const reg32 endHook = rc::ld32(rc::ld32(eff) + 0x14u);
    cpu.esp = scratchEsp - 4u;
    cpu.ecx = eff;
    app->dynamic_call(endHook, cpu);
    if (cpu.terminate)
        return;
    win32::d3d9::fxEndDirect(fx);
    rc::st32(0x00ab0ba4u, 0u);
}

void meshFlushNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const int32_t initCount = int32_t(rc::ld32(0x00ab0bf0u));
    if (initCount == 0)
    {
        cpu.esp += 4u;
        return;
    }
    if (initCount < 0)
    {
        rc::st32(0x00ab0bb8u, 0u);
        rc::st32(0x00ab0becu, 0u);
        rc::st32(0x00ab0bf0u, 0u);
        cpu.esp += 4u;
        return;
    }

    if (__builtin_expect(win32::d3d9::bridge::g_deferPending, 0))
        win32::d3d9::bridge::drain(0x00727230u);

    win32::d3d9::Object* devObj = win32::d3d9::lookup(rc::ld32(0x00ab0abcu));
    if (__builtin_expect(!devObj || devObj->kind() != win32::d3d9::KindDevice, 0))
        return sub_727230_guest(app, cpu);
    win32::d3d9::Device* const dev = static_cast<win32::d3d9::Device*>(devObj);

    const reg32 savedEsp = cpu.esp;
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    const reg32 scratchEsp = savedEsp - 64u;

    reg32 sortPtr = rc::ld32(0x00b1db90u);
    reg32 curEff = 0u;
    uint8_t curPass = 0xffu;
    win32::d3d9::FxEffect* curFx = nullptr;
    reg32 lastVbGuest = 0u;
    reg32 lastVbStride = 0u;

    static pf::LazyBool s_nativeTransforms_setting;
    const bool useNativeTransforms = s_nativeTransforms_setting.get("native_transforms", true);

    for (int32_t idx = 0; idx < int32_t(rc::ld32(0x00ab0bf0u)); ++idx, sortPtr += 8u)
    {
        const reg32 entry = 0x00ab2780u + rc::ld32(sortPtr) * 0x68u;
        const reg32 entryEff = rc::ld32(entry + 0x2cu);
        const uint8_t entryPass = rc::ld8(entry + 0x64u);

        if (curEff != entryEff || curPass != entryPass)
        {
            if (curEff)
            {
                endCurrentEffect(app, cpu, scratchEsp, curEff, curFx);
                if (cpu.terminate)
                    return;
            }
            // sub_723600(entryEff, 0, 0, entryPass) (__thiscall, ret 0xc)
            cpu.esp = scratchEsp - 16u;
            rc::st32(cpu.esp + 4u, 0u);
            rc::st32(cpu.esp + 8u, 0u);
            rc::st32(cpu.esp + 12u, uint32_t(entryPass));
            cpu.ecx = entryEff;
            sub_723600(app, cpu);
            if (cpu.terminate)
                return;
            rc::st32(0x00b1df64u, rc::ld32(0x00b1df64u) + 1u);
            curEff = entryEff;
            curPass = entryPass;
            curFx = win32::d3d9::fxLookup(rc::ld32(curEff + 0x44u));
            lastVbGuest = 0u;
            lastVbStride = 0u;
        }

        // Inlined sub_73eae0([ [0xab08f4] + 4 ]).
        const reg32 viewIdx = rc::ld32(rc::ld32(0x00ab08f4u) + 4u);
        const reg32 viewAddr = 0x00b47a90u + viewIdx * 0x1e0u;
        const uint8_t flag = rc::ld8(rc::ld32(entry + 0x40u) + 0x34u) != 0 ? 1u : 0u;
        const reg32 activeEff = rc::ld32(0x00ab0ba4u);
        win32::d3d9::FxEffect* const activeFx = (activeEff == curEff)
            ? curFx : win32::d3d9::fxLookup(rc::ld32(activeEff + 0x44u));
        const reg32 effVtbl = rc::ld32(activeEff);
        const reg32 worldMatAddr = rc::ld32(entry + 0x38u);

        // Effect::SetTransforms (vtable +8).
        const reg32 setTfFn = rc::ld32(effVtbl + 8u);
        if (__builtin_expect(useNativeTransforms && setTfFn == 0x0071e660u, 1))
        {
            setTransformsCore(app, cpu, activeEff, activeFx, dev, worldMatAddr, viewAddr, flag);
        }
        else
        {
            cpu.esp = scratchEsp - 16u;
            rc::st32(cpu.esp + 4u, worldMatAddr);
            rc::st32(cpu.esp + 8u, viewAddr);
            rc::st32(cpu.esp + 12u, uint32_t(flag));
            cpu.ecx = activeEff;
            app->dynamic_call(setTfFn, cpu);
            if (cpu.terminate)
                return;
        }

        rc::st32(0x00b1df54u, rc::ld32(0x00b1df54u) + 1u);
        if (worldMatAddr == 0x00b1def0u)
            rc::st32(0x00b1df60u, rc::ld32(0x00b1df60u) + 1u);

        const reg32 isDynStrip = rc::ld32(entry + 0x20u);
        const reg32 meshObj = isDynStrip ? 0u : rc::ld32(rc::ld32(entry + 0x24u));

        // Direct sub_71dfa0: SH lighting context.
        if (const reg32 lightCtx = rc::ld32(entry + 0x30u))
        {
            if (rc::ld32(lightCtx) == 0u && rc::ld32(activeEff + 0x1784u) != lightCtx)
            {
                rc::st32(activeEff + 0x1784u, lightCtx);
                if (const reg32 hSh = rc::ld32(activeEff + 0xc28u))
                    win32::d3d9::fxSetVectorArrayDirect(activeFx, hSh,
                        reinterpret_cast<const float*>(rc::host(lightCtx + 0x130u)), 10u);
                if (const reg32 hM1 = rc::ld32(activeEff + 0xd90u))
                    win32::d3d9::fxSetMatrixDirect(activeFx, hM1,
                        reinterpret_cast<const float*>(rc::host(lightCtx + 0x10u)));
                if (const reg32 hM2 = rc::ld32(activeEff + 0xdb8u))
                    win32::d3d9::fxSetMatrixDirect(activeFx, hM2,
                        reinterpret_cast<const float*>(rc::host(lightCtx + 0x50u)));
            }
        }

        // Effect::SetMaterial (vtable +4): fast-skip unchanged material for standard 0x0071e030.
        if (const reg32 mat = rc::ld32(entry + 0x34u))
        {
            const reg32 setMatFn = rc::ld32(effVtbl + 4u);
            if (setMatFn == 0x0071e030u)
            {
                if (rc::ld32(activeEff + 0x778u) != 0u && mat != rc::ld32(activeEff + 0x1780u))
                {
                    cpu.esp = scratchEsp - 12u;
                    rc::st32(cpu.esp + 4u, mat);
                    rc::st32(cpu.esp + 8u, rc::ld32(entry + 0x28u));
                    cpu.ecx = activeEff;
                    sub_71e030(app, cpu);
                    if (cpu.terminate)
                        return;
                }
            }
            else
            {
                cpu.esp = scratchEsp - 12u;
                rc::st32(cpu.esp + 4u, mat);
                rc::st32(cpu.esp + 8u, rc::ld32(entry + 0x28u));
                cpu.ecx = activeEff;
                app->dynamic_call(setMatFn, cpu);
                if (cpu.terminate)
                    return;
            }
        }

        // Optional animated/skinning parameters (sub_71e540).
        if (const reg32 anim = rc::ld32(entry + 0x60u))
        {
            cpu.esp = scratchEsp - 8u;
            rc::st32(cpu.esp + 4u, anim);
            cpu.ecx = activeEff;
            sub_71e540(app, cpu);
            if (cpu.terminate)
                return;
        }

        const reg32 mesh = rc::ld32(entry + 0x1cu);
        if (__builtin_expect(!isDynStrip, 1))
        {
            // Direct sub_7234a0: dirty-checked state + textures + UV scroll.
            const reg32 renderBits = rc::ld32(entry + 0x28u);
            const uint32_t e0 = rc::ld32(entry);
            const uint32_t e2 = rc::ld32(entry + 0x08u);
            const uint32_t e3 = rc::ld32(entry + 0x0cu);
            const uint32_t e4 = rc::ld32(entry + 0x10u);
            const uint32_t e5 = rc::ld32(entry + 0x14u);
            const uint32_t e6 = rc::ld32(entry + 0x18u);

            const uint32_t diff =
                (rc::ld32(0x00ab0b88u) - renderBits) |
                (rc::ld32(0x00ab0b8cu) - activeEff) |
                (rc::ld32(0x00b1db70u) - e0) |
                (rc::ld32(0x00b1db78u) - e2) |
                (rc::ld32(0x00b1db7cu) - e3) |
                (rc::ld32(0x00b1db80u) - e4) |
                (rc::ld32(0x00b1db84u) - e5) |
                (rc::ld32(0x00b1db88u) - e6);

            rc::st32(0x00ab0b88u, renderBits);
            rc::st32(0x00ab0b8cu, activeEff);
            rc::st32(0x00b1db70u, e0);
            rc::st32(0x00b1db78u, e2);
            rc::st32(0x00b1db7cu, e3);
            rc::st32(0x00b1db80u, e4);
            rc::st32(0x00b1db84u, e5);
            rc::st32(0x00b1db88u, e6);

            if (diff != 0u)
            {
                uint32_t cull = 1u;
                if ((e0 & 2u) && rc::ld8(0x00a650e4u) != 0u)
                {
                    const uint32_t flip = ((renderBits >> 18) & 1u) ^ (rc::ld32(0x00a6523cu) == 2u ? 1u : 0u);
                    cull = flip ? 2u : 3u;
                }
                dev->SetRenderState(app, cpu, 0x16u, cull);
                applyTexAndBlendStates(app, cpu, dev, activeEff, activeFx, e2, entry);
                if (e0 & 0x40000u)
                    applyExtraTextures(activeEff, activeFx);
                applyTexScroll(app, cpu, scratchEsp, activeEff, activeFx, rc::ld32(entry + 4u));
                if (cpu.terminate)
                    return;
            }

            if (const reg32 extra = rc::ld32(entry + 0x3cu))
            {
                cpu.esp = scratchEsp - 12u;
                rc::st32(cpu.esp + 4u, extra);
                rc::st32(cpu.esp + 8u, mesh);
                sub_714cc0(app, cpu);
                if (cpu.terminate)
                    return;
                lastVbGuest = 0u;
            }

            if (rc::ld32(mesh + 0x74u) == 0u && rc::ld32(mesh + 0x40u) > 0u)
            {
                if (int32_t(rc::ld32(0x00ab0bf8u)) >= 3 || rc::ld32(meshObj + 0x28u) == 0u)
                    continue;
                cpu.esp = scratchEsp - 4u;
                cpu.ecx = meshObj;
                sub_70ec20(app, cpu);
                if (cpu.terminate)
                    return;
                rc::st32(0x00ab0bf8u, rc::ld32(0x00ab0bf8u) + 1u);
                lastVbGuest = 0u;
            }

            if (const reg32 vbGuest = rc::ld32(mesh + 0x74u))
            {
                const reg32 stride = rc::ld32(curEff + 8u);
                if (vbGuest != lastVbGuest || stride != lastVbStride)
                {
                    dev->SetStreamSource(app, cpu, 0u, lookupBuffer(vbGuest), 0u, stride);
                    lastVbGuest = vbGuest;
                    lastVbStride = stride;
                }
                rc::st32(0x00ab0bb4u, vbGuest);
                rc::st32(0x00b1df48u, rc::ld32(0x00b1df48u) + 1u);
            }

            const reg32 ibGuest = rc::ld32(meshObj + 0x28u);
            if (ibGuest != rc::ld32(0x00ab0bb8u))
            {
                dev->SetIndices(app, cpu, lookupBuffer(ibGuest));
                rc::st32(0x00ab0bb8u, ibGuest);
                rc::st32(0x00b1df4cu, rc::ld32(0x00b1df4cu) + 1u);
            }

            const uint32_t primCount = rc::ld32(mesh + 0x60u);
            if (rc::ld32(meshObj + 0x2cu) != 0u && rc::ld32(mesh + 0x40u) < 0xffffu
                && primCount > 0u && rc::ld32(meshObj + 0x28u) != 0u)
            {
                const uint32_t startIdx = rc::ld32(mesh + 0x64u);
                const uint32_t numVerts = rc::ld32(mesh + 0x78u);
                if (__builtin_expect((e0 & 0x200000u) == 0u, 1))
                {
                    win32::d3d9::fxCommitChangesDirect(curFx, cpu);
                    dev->DrawIndexedPrimitive(app, cpu, 4u, 0, 0u, numVerts, startIdx, primCount);
                }
                else
                {
                    cpu.esp = scratchEsp - 20u;
                    rc::st32(cpu.esp + 4u, numVerts);
                    rc::st32(cpu.esp + 8u, startIdx);
                    rc::st32(cpu.esp + 12u, primCount);
                    rc::st32(cpu.esp + 16u, entry);
                    cpu.ecx = curEff;
                    sub_71ecb0(app, cpu);
                    if (cpu.terminate)
                        return;
                }
            }
        }
        else
        {
            // Dynamic triangle-strip path (skidmarks, trails, dynamic quads).
            const reg32 texInfo = rc::ld32(entry + 0x40u);
            const reg32 texHdr = rc::ld32(texInfo);
            applyTexAndBlendStates(app, cpu, dev, curEff, curFx, rc::ld32(texHdr + 0x10u), texHdr + 8u);
            applyTexScroll(app, cpu, scratchEsp, curEff, curFx, texInfo);
            if (cpu.terminate)
                return;
            dev->SetRenderState(app, cpu, 0x16u, 1u);
            dev->SetRenderState(app, cpu, 0x0eu, 0u);
            rc::st32(0x00ab0bb4u, 0u);
            lastVbGuest = 0u;
            lastVbStride = 0u;
            win32::d3d9::fxCommitChangesDirect(curFx, cpu);
            const int32_t passes = int32_t(rc::ld32(curEff + 0x14u));
            const void* verts = rc::host(mesh + 4u);
            for (int32_t p = 0; p < passes; ++p)
                dev->DrawPrimitiveUP(app, cpu, 5u, rc::ld32(mesh) - 2u, verts, 0x18u);
            dev->SetRenderState(app, cpu, 0x0eu, 1u);
            rc::st32(0x00b1df44u, rc::ld32(0x00b1df44u) + 1u);
            const reg32 pool = rc::ld32(0x00ab09acu);
            rc::st32(mesh, rc::ld32(pool + 0x10u));
            rc::st32(pool + 0x18u, rc::ld32(pool + 0x18u) - 1u);
            rc::st32(pool + 0x10u, mesh);
        }
    }

    if (curEff)
    {
        endCurrentEffect(app, cpu, scratchEsp, curEff, curFx);
        if (cpu.terminate)
            return;
    }

    rc::st32(0x00ab0bb8u, 0u);
    rc::st32(0x00ab0becu, 0u);
    rc::st32(0x00ab0bf0u, 0u);

    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = savedEsp + 4u;
}

// ---- Native 0x0079fdb0 SceneryBVH::Walk ----------------------------------------------------------------------------

struct FrustumPlanes
{
#ifdef __ARM_NEON
    float32x4_t nx0, ny0, nz0, w0;
    float32x4_t ax0, ay0, az0;
#endif
    float p[6][4];
    float ap[6][3];

    void load(reg32 viewPtr)
    {
        const float* src = reinterpret_cast<const float*>(rc::host(rc::ld32(viewPtr) + 0x140u));
        for (int k = 0; k < 6; ++k)
        {
            p[k][0] = src[k * 4 + 0];
            p[k][1] = src[k * 4 + 1];
            p[k][2] = src[k * 4 + 2];
            p[k][3] = src[k * 4 + 3];
            ap[k][0] = std::fabs(p[k][0]);
            ap[k][1] = std::fabs(p[k][1]);
            ap[k][2] = std::fabs(p[k][2]);
        }
#ifdef __ARM_NEON
        const float nxa[4] = { p[0][0], p[1][0], p[2][0], p[3][0] };
        const float nya[4] = { p[0][1], p[1][1], p[2][1], p[3][1] };
        const float nza[4] = { p[0][2], p[1][2], p[2][2], p[3][2] };
        const float wa[4]  = { p[0][3], p[1][3], p[2][3], p[3][3] };
        nx0 = vld1q_f32(nxa); ny0 = vld1q_f32(nya); nz0 = vld1q_f32(nza); w0 = vld1q_f32(wa);
        ax0 = vabsq_f32(nx0); ay0 = vabsq_f32(ny0); az0 = vabsq_f32(nz0);
#endif
    }

    // Returns 0 = outside, 1 = intersecting, 2 = fully inside (matches native_math.cpp::frustumNative).
    inline uint8_t testAabb(const float* lo, const float* hi) const
    {
        const float cx = 0.5f * (hi[0] + lo[0]);
        const float cy = 0.5f * (hi[1] + lo[1]);
        const float cz = 0.5f * (hi[2] + lo[2]);
        const float ex = hi[0] - cx;
        const float ey = hi[1] - cy;
        const float ez = hi[2] - cz;

        bool crossing = false;
#ifdef __ARM_NEON
        const float32x4_t r = vmlaq_n_f32(vmlaq_n_f32(vmulq_n_f32(ax0, ex), ay0, ey), az0, ez);
        const float32x4_t d = vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(w0, nx0, cx), ny0, cy), nz0, cz);
        const float32x4_t zero = vdupq_n_f32(0.0f);
        const uint32x4_t outMask = vcltq_f32(vaddq_f32(d, r), zero);
        const uint32x2_t outOr = vorr_u32(vget_low_u32(outMask), vget_high_u32(outMask));
        if (vget_lane_u32(vpmax_u32(outOr, outOr), 0) != 0u)
            return 0u;
        const uint32x4_t crMask = vcltq_f32(vsubq_f32(d, r), zero);
        const uint32x2_t crOr = vorr_u32(vget_low_u32(crMask), vget_high_u32(crMask));
        if (vget_lane_u32(vpmax_u32(crOr, crOr), 0) != 0u)
            crossing = true;
        for (int k = 4; k < 6; ++k)
        {
            const float rk = ap[k][0] * ex + ap[k][1] * ey + ap[k][2] * ez;
            const float dk = p[k][0] * cx + p[k][1] * cy + p[k][2] * cz + p[k][3];
            if (dk + rk < 0.0f)
                return 0u;
            if (dk - rk < 0.0f)
                crossing = true;
        }
#else
        for (int k = 0; k < 6; ++k)
        {
            const float rk = ap[k][0] * ex + ap[k][1] * ey + ap[k][2] * ez;
            const float dk = p[k][0] * cx + p[k][1] * cy + p[k][2] * cz + p[k][3];
            if (dk + rk < 0.0f)
                return 0u;
            if (dk - rk < 0.0f)
                crossing = true;
        }
#endif
        return crossing ? 1u : 2u;
    }
};

float bvhSceneryScale()
{
    static float s_scale = 0.0f;
    if (s_scale == 0.0f)
    {
        const char* text = pf::Config::getString("scenery_scale", "0.5");
        const float v = float(atof(text));
        s_scale = v > 0.0f && v <= 4.0f ? v : 1.0f;
    }
    return s_scale;
}

struct SceneryCullCtx
{
    reg32    instBase;
    reg32    infoBase;
    reg32    occMaskBase;
    reg32    viewParam;
    reg32    viewPtr;
    uint32_t viewFlags;
    int32_t  occId;
    float    eyeX, eyeY, eyeZ;
    float    fwdX, fwdY, fwdZ;
    float    pixScale;
    float    radiusBias;
    float    baseScale;
    float    bigRadius;
    float    smallRadius;
    float    invRadiusSpan;
    bool     craneFallback;
    float    craneMinRadius;
    int32_t  missingLodMinSize;
    FrustumPlanes frustum;

    void init(reg32 thisPtr, reg32 vp)
    {
        instBase = rc::ld32(thisPtr + 0x20u);
        infoBase = rc::ld32(thisPtr + 0x18u);
        occMaskBase = rc::ld32(thisPtr + 0x34u);
        viewParam = vp;
        viewPtr = rc::ld32(vp);
        viewFlags = rc::ld32(vp + 4u);
        occId = int32_t(rc::ld32(vp + 0x44u));
        eyeX = rc::ldf32(vp + 0x20u);
        eyeY = rc::ldf32(vp + 0x24u);
        eyeZ = rc::ldf32(vp + 0x28u);
        fwdX = rc::ldf32(vp + 0x30u);
        fwdY = rc::ldf32(vp + 0x34u);
        fwdZ = rc::ldf32(vp + 0x38u);
        pixScale = rc::ldf32(vp + 0x40u);
        radiusBias = rc::ldf32(0x009ee7c8u);
        baseScale = bvhSceneryScale();
        static pf::LazyFloat s_bigRadius_setting;
        static pf::LazyFloat s_smallRadius_setting;
        static pf::LazyBool  s_craneFallback_setting;
        static pf::LazyFloat s_craneMinRadius_setting;
        static pf::LazyInt   s_missingLodMinSize_setting;
        bigRadius = s_bigRadius_setting.get("scenery_big_radius", 14.0f, 0.0f, 1000.0f);
        smallRadius = s_smallRadius_setting.get("scenery_small_radius", 6.0f, 0.0f, 1000.0f);
        invRadiusSpan = (bigRadius > smallRadius) ? (1.0f / (bigRadius - smallRadius)) : 0.0f;
        craneFallback = s_craneFallback_setting.get("crane_fallback", true);
        craneMinRadius = s_craneMinRadius_setting.get("crane_fallback_min_radius", 8.0f, 0.0f, 1000.0f);
        missingLodMinSize = int32_t(s_missingLodMinSize_setting.get("missing_lod_min_size", 24));
        frustum.load(viewPtr);
    }
};

// Native 0x0079fa60: culls, selects LOD (including crane_fallback), allocates matrix and enqueues one scenery instance.
static inline void sceneryEnqueueOne(win32::WinApplication* app, x86::CPU& cpu, const SceneryCullCtx& ctx,
                                     reg32 scratchEsp, int32_t instIdx, uint8_t leafVis)
{
    const reg32 inst = ctx.instBase + uint32_t(instIdx) * 96u;
    if (ctx.occId >= 0)
    {
        const int32_t group = int16_t(rc::ld16(inst + 0x1cu));
        if (rc::ld8(ctx.occMaskBase + uint32_t((group << 7) + (ctx.occId >> 3))) & uint8_t(1u << (ctx.occId & 7)))
            return;
    }
    uint32_t fl = rc::ld32(inst + 0x0cu);
    if ((fl & 0x100u) != 0u && int32_t(rc::ld32(0x00a65398u)) >= 2)
        return;
    uint32_t flTest = fl;
    if ((flTest & 0x8000000u) || (flTest & 0x80u))
        flTest |= 0x8000080u;
    if (((flTest ^ 0xffffffc0u) & ctx.viewFlags) & 0x80000ffu)
        return;

    if (leafVis == 1u)
    {
        const float* lo = reinterpret_cast<const float*>(rc::host(inst));
        const float* hi = reinterpret_cast<const float*>(rc::host(inst + 0x10u));
        leafVis = ctx.frustum.testAabb(lo, hi);
        if (leafVis == 0u)
            return;
    }

    const int32_t infoIdx = int16_t(rc::ld16(inst + 0x54u));
    const reg32 info = ctx.infoBase + uint32_t(infoIdx) * 72u;
    const float r = rc::ldf32(info + 0x38u) + ctx.radiusBias;
    const float* pos = reinterpret_cast<const float*>(rc::host(inst + 0x20u));
    const float dx = pos[0] - ctx.eyeX;
    const float dy = pos[1] - ctx.eyeY;
    const float dz = pos[2] - ctx.eyeZ;
    const float dot = dx * ctx.fwdX + dy * ctx.fwdY + dz * ctx.fwdZ;
    if (-r > dot)
        return;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float t = dist - r;
    float sz = (t > r) ? (r / t * ctx.pixScale) : ctx.pixScale;
    if (ctx.baseScale != 1.0f)
    {
        float extra = ctx.baseScale;
        if (ctx.invRadiusSpan > 0.0f && r > ctx.smallRadius)
            extra = (r >= ctx.bigRadius) ? 1.0f : (ctx.baseScale + (1.0f - ctx.baseScale) * ((r - ctx.smallRadius) * ctx.invRadiusSpan));
        sz *= extra;
    }
    int32_t size = int32_t(sz);
    if (size <= 1)
        return;
    if (fl & 0x2000000u)
        size += 10;

    reg32 model = 0u;
    if (ctx.viewFlags & 0x3000u)
    {
        if (size >= 32)
        {
            if (fl & 0x200u)
                model = rc::ld32(info + 0x30u);
            else if (fl & 0x1000100u)
                model = rc::ld32(info + 0x28u);
            else
                model = rc::ld32(info + 0x34u);
        }
    }
    else if (ctx.viewFlags & 0x40u)
    {
        if (size >= 32)
            model = rc::ld32(info + 0x30u);
    }
    else
    {
        const int32_t gDetail = int32_t(rc::ld32(0x00ab0a38u));
        if (gDetail >= 3)
        {
            if (size >= 23)
                model = rc::ld32(info + 0x30u);
        }
        else if (size >= 18)
        {
            bool pickLow = false;
            const reg32 hiModel = rc::ld32(info + 0x28u);
            if (hiModel)
            {
                const reg32 geom = rc::ld32(hiModel + 0x0cu);
                if (geom && int16_t(rc::ld16(geom + 0x14u)) >= 40)
                {
                    float rGeom = rc::ldf32(geom + 0x9cu);
                    if (rGeom < ctx.radiusBias)
                        rGeom = ctx.radiusBias;
                    if (dist >= 25.0f && (float(size) / rGeom) < 8.699999809265137f)
                        pickLow = true;
                }
            }
            if (pickLow)
                model = rc::ld32(info + 0x30u);
            else
            {
                const uint32_t wl = rc::ld32(0x00a65370u);
                model = (wl == 2u || wl == 3u) ? rc::ld32(info + 0x28u) : rc::ld32(info + 0x30u);
            }
        }
    }

    // Preserve crane_fallback (identical to native_math.cpp::sub_79a910): keep large structures (radius >= craneMinRadius)
    // at full distance (size >= 18) AND rescue map entities lacking a low-LOD mesh (info+0x30 == 0) in the main view once
    // they reach missing_lod_min_size (default 24 px), so world_detail=0 never makes signs, pillars, barriers, gates,
    // storefronts or pursuit breakers vanish completely while distant tiny clutter and mirror/envmap views stay culled.
    // The crane branch keeps its 18 px floor; the missing-LOD branch honours the setting below 18 px (a gate at 10 px is
    // ~35 m out instead of ~20 m) because it is the only LOD those objects have.
    if (ctx.craneFallback && model == 0u && rc::ld32(0x00a65370u) < 2u && rc::ld32(0x00ab0b98u) == 0u
        && rc::ld32(info + 0x30u) == 0u)
    {
        const bool crane = size >= 18 && rc::ldf32(info + 0x38u) >= ctx.craneMinRadius;
        const bool noLowLod = (ctx.viewFlags & 0x3040u) == 0u && ctx.missingLodMinSize >= 0
                           && size >= ctx.missingLodMinSize;
        if (crane || noLowLod)
            model = rc::ld32(info + 0x28u);
    }

    // Inline sub_79a910_guest fast path: bit 0 caches whether the scenery info's extra-draw check was evaluated.
    uint32_t infoFlags = rc::ld32(info + 0x3cu);
    if (__builtin_expect((infoFlags & 1u) == 0u, 0))
    {
        cpu.esp = scratchEsp - 8u;
        rc::st32(cpu.esp + 4u, info);
        sub_79a910_guest(app, cpu);
        if (cpu.terminate)
            return;
        infoFlags = rc::ld32(info + 0x3cu);
    }
    if (__builtin_expect((infoFlags & 2u) != 0u, 0))
    {
        cpu.esp = scratchEsp - 16u;
        rc::st32(cpu.esp + 4u, ctx.viewParam);
        rc::st32(cpu.esp + 8u, info);
        rc::st32(cpu.esp + 12u, inst);
        sub_79a960(app, cpu);
        if (cpu.terminate)
            return;
    }

    if (model == 0u)
        return;

    if (fl & 0x400u)
    {
        const reg32 cursor = rc::ld32(ctx.viewParam + 0x0cu);
        if (cursor < rc::ld32(ctx.viewParam + 0x10u))
        {
            rc::st32(ctx.viewParam + 0x0cu, cursor + 12u);
            rc::st32(cursor, model + leafVis);
            rc::st32(cursor + 4u, 0u);
            rc::st32(cursor + 8u, inst);
        }
        return;
    }

    // Inline sub_402850(1): frame linear matrix pool bump allocator (64 bytes).
    const reg32 cur = rc::ld32(0x00a8ff34u);
    const reg32 lim = rc::ld32(0x00a8ff38u);
    if (__builtin_expect(cur + 64u >= lim, 0))
    {
        rc::st32(0x00a8ff44u, 1u);
        rc::st32(0x00a8ff48u, rc::ld32(0x00a8ff48u) + 64u);
        return;
    }
    rc::st32(0x00a8ff34u, cur + 64u);

    // Inline sub_70f850 + sub_70f820: copy 3x3 rotation [inst+0x2c..0x4c] and translation [inst+0x20..0x28].
    float* m = reinterpret_cast<float*>(rc::host(cur));
    const float* s = reinterpret_cast<const float*>(rc::host(inst));
    m[0] = s[11]; m[1] = s[12]; m[2]  = s[13]; m[3]  = 0.0f;
    m[4] = s[14]; m[5] = s[15]; m[6]  = s[16]; m[7]  = 0.0f;
    m[8] = s[17]; m[9] = s[18]; m[10] = s[19]; m[11] = 0.0f;
    m[12] = s[8]; m[13] = s[9]; m[14] = s[10]; m[15] = 1.0f;

    if ((fl & ctx.viewFlags) & 0x100u)
        m[14] += 2.0f;
    if (ctx.viewFlags & 0x1000u)
        m[10] = -m[10];

    const reg32 cursor = rc::ld32(ctx.viewParam + 0x0cu);
    if (cursor >= rc::ld32(ctx.viewParam + 0x10u))
        return;
    rc::st32(ctx.viewParam + 0x0cu, cursor + 12u);
    rc::st32(cursor, model + leafVis);

    if (__builtin_expect((fl & 0x4000u) != 0u && (ctx.viewFlags & 0x8000u) != 0u, 0))
    {
        const reg32 swayMat = scratchEsp - 96u;
        const int32_t deg = int32_t(m[12] * 60.0f) % 360;
        cpu.esp = swayMat - 20u;
        rc::st32(cpu.esp + 4u, ctx.viewPtr);
        rc::st32(cpu.esp + 8u, swayMat);
        rc::st32(cpu.esp + 12u, uint32_t(deg));
        rc::st32(cpu.esp + 16u, cur);
        sub_7b39b0(app, cpu);
        if (cpu.terminate)
            return;
        cpu.esp = swayMat - 16u;
        rc::st32(cpu.esp + 4u, cur);
        rc::st32(cpu.esp + 8u, cur);
        rc::st32(cpu.esp + 12u, swayMat);
        sub_46efb0(app, cpu);
        if (cpu.terminate)
            return;
    }

    rc::st32(cursor + 4u, cur);
    rc::st32(cursor + 8u, inst);
}

void sceneryBvhWalkNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 savedEsp = cpu.esp;
    const reg32 thisPtr = cpu.ecx;
    const reg32 viewParam = rc::ld32(savedEsp + 4u);
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    const reg32 scratchEsp = savedEsp - 32u;

    const reg32 treeBase = rc::ld32(thisPtr + 0x2cu);
    SceneryCullCtx ctx;
    ctx.init(thisPtr, viewParam);

    reg32 nodeStack[128];
    uint8_t visStack[128];
    int sp = 0;
    nodeStack[sp] = treeBase;
    visStack[sp] = 1u;
    ++sp;

    while (sp > 0)
    {
        --sp;
        const reg32 node = nodeStack[sp];
        uint8_t vis = visStack[sp];

        if (vis == 1u)
        {
            const float* lo = reinterpret_cast<const float*>(rc::host(node));
            const float* hi = reinterpret_cast<const float*>(rc::host(node + 0x10u));
            vis = ctx.frustum.testAabb(lo, hi);
        }
        if (vis == 0u)
            continue;

        const int16_t childCount = int16_t(rc::ld16(node + 0x0cu));
        if (childCount <= 0)
            continue;

        const int16_t* children = reinterpret_cast<const int16_t*>(rc::host(node + 0x1cu));
        for (int i = 0; i < int(childCount); ++i)
        {
            const int32_t ch = int32_t(children[i]);
            if (ch < 0)
            {
                if (__builtin_expect(sp < 128, 1))
                {
                    nodeStack[sp] = treeBase - uint32_t(ch * 48);
                    visStack[sp] = vis;
                    ++sp;
                }
                continue;
            }
            sceneryEnqueueOne(app, cpu, ctx, scratchEsp, ch, vis);
            if (cpu.terminate)
                return;
        }
    }

    cpu.ecx = thisPtr;
    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = savedEsp + 8u;
}

void sceneryEnqueueNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 savedEsp = cpu.esp;
    const reg32 thisPtr = cpu.ecx;
    const int32_t instIdx = int32_t(rc::ld32(savedEsp + 4u));
    const reg32 viewParam = rc::ld32(savedEsp + 8u);
    const uint8_t leafVis = uint8_t(rc::ld32(savedEsp + 12u));
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    SceneryCullCtx ctx;
    ctx.init(thisPtr, viewParam);
    sceneryEnqueueOne(app, cpu, ctx, savedEsp - 32u, instIdx, leafVis);
    if (cpu.terminate)
        return;
    cpu.ecx = thisPtr;
    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = savedEsp + 16u;
}

// ---- Native 0x0079afa0 ScenerySection::RenderList (thiscall, ret 8; #2 guest leaf at 1.23 ms/f) --------------------

void sceneryRenderListNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 savedEsp = cpu.esp;
    const reg32 thisPtr  = cpu.ecx;
    const reg32 view     = rc::ld32(savedEsp + 4u);
    const uint32_t passFlags = rc::ld32(savedEsp + 8u);
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    const reg32 scratchEsp = savedEsp - 32u;

    const reg32 camPosAddr = rc::ld32(view + 0x40u) + 0x40u;
    uint32_t baseFlags = 0u;
    uint32_t excludeMask = 0u;
    uint32_t includeMask = 0u;

    if (passFlags & 1u)
        baseFlags = 0x1000u;
    if (passFlags & 0x400u)
        includeMask = 0x100000u;
    if (passFlags & 0x80u)
        baseFlags |= 0x100u;
    if (passFlags & 0x10u)
        includeMask = 0x2000u;
    else if (passFlags & 8u)
        excludeMask = 0x2000u;

    const uint32_t hasBit8 = passFlags & 0x100u;
    if (hasBit8 || (passFlags & 0x2200u))
        includeMask = 0x10000u;
    if (passFlags & 0x800u)
        excludeMask |= 0x400000u;
    if (passFlags & 0x1000u)
        includeMask = 0x1000000u;

    const int32_t viewCount = int32_t(rc::ld32(thisPtr + 0x3c0u));
    if (viewCount <= 0)
    {
        cpu.esp = savedEsp + 12u;
        return;
    }

    reg32 viewEntry = thisPtr;
    int32_t idx = 0;
    while (idx < viewCount && rc::ld32(viewEntry) != view)
    {
        ++idx;
        viewEntry += 0x50u;
    }
    if (idx >= viewCount)
    {
        cpu.esp = savedEsp + 12u;
        return;
    }

    reg32 cur = rc::ld32(viewEntry + 8u);
    reg32 end = rc::ld32(viewEntry + 0x0cu);
    if (cur >= end)
    {
        cpu.esp = savedEsp + 12u;
        return;
    }

    const float* camPos = reinterpret_cast<const float*>(rc::host(camPosAddr));
    const float dynLightDistSq = rc::ldf32(0x009ee7f0u);
    const bool acceptAll = (includeMask == 0u && excludeMask == 0u);
    const uint32_t hasPassBit9 = passFlags & 0x200u;
    const uint32_t hasPassBit13 = passFlags & 0x2000u;

    // Precompute view stats bucket (0x0079b2ed..0x0079b331) once per call.
    const int32_t viewId = int32_t(rc::ld32(view + 8u));
    uint32_t statBucket = 4u;
    if (viewId == 1 || viewId == 2)
        statBucket = 4u;
    else if (viewId == 4 || viewId == 5)
        statBucket = 5u;
    else if (viewId >= 0x16 && viewId <= 0x1b)
        statBucket = 3u;
    else if (viewId == 3)
        statBucket = 6u;

    for (; cur < end; cur += 12u, end = rc::ld32(viewEntry + 0x0cu))
    {
        const reg32 inst = rc::ld32(cur + 8u);
        const uint32_t instFl = rc::ld32(inst + 0x0cu);
        if (instFl & 0x80000u)
        {
            if (rc::ld32(0x00ab0a98u) != 0u)
                continue;
        }
        if (instFl & 0x40000u)
        {
            if (rc::ld32(0x00ab0a98u) == 0u && (instFl & 0x100u) == 0u)
                continue;
        }

        const reg32 packed = rc::ld32(cur);
        const reg32 model = packed & 0xfffffffcu;
        const uint32_t visTag = packed & 3u;
        rc::st32(0x00b69c04u, model);

        uint32_t rflags = baseFlags;
        if (instFl & 0x10000u)    rflags |= 0x200u;
        if (instFl & 0x200u)      rflags |= 0x2000u;
        if (instFl & 0x1000000u)  rflags |= 0x100000u;
        if (instFl & 0x100u)      rflags |= 0x1020000u;
        if (instFl & 0x400000u)   rflags |= 0x40000u;
        if (instFl & 0x20000u)    rflags |= 0x800000u;
        if (instFl & 0x80000u)    rflags |= 0x400000u;

        if (hasPassBit9)
        {
            const uint32_t b26 = (instFl >> 26) & 1u;
            if (((instFl & 0x300000u) != 0u && b26 == 0u) || (instFl & 0x40000000u) != 0u)
                rflags |= 0x10000u;
        }
        if (hasPassBit13 && (instFl & 0x40000000u) != 0u)
            rflags |= 0x10000u;
        if (hasBit8 && (instFl & 0x40300000u) != 0u)
            rflags |= 0x10000u;
        if (visTag == 2u)
            rflags |= 4u;

        if (!acceptAll && (rflags & includeMask) == 0u && (excludeMask == 0u || (rflags & excludeMask) != 0u))
            continue;

        const reg32 mat = rc::ld32(cur + 4u);
        reg32 useMat = mat;
        reg32 lightCtx = 0u;
        bool skipRender = false;
        if (mat == 0u)
        {
            useMat = 0x00b1def0u;
        }
        else
        {
            // Inline sub_558aa0(model): checks (geom && (geom->flags & 0x840) != 0).
            const reg32 geom = rc::ld32(model + 0x0cu);
            if (geom && (rc::ld16(geom + 0x0eu) & 0x0840u) != 0u)
            {
                const float* mpos = reinterpret_cast<const float*>(rc::host(mat + 0x30u));
                const float dx = mpos[0] - camPos[0];
                const float dy = mpos[1] - camPos[1];
                const float dz = mpos[2] - camPos[2];
                const float dsq = dx * dx + dy * dy + dz * dz;
                if (dsq < dynLightDistSq)
                {
                    cpu.esp = scratchEsp - 8u;
                    rc::st32(cpu.esp + 4u, 0x1d0u);
                    sub_402800(app, cpu);
                    if (cpu.terminate)
                        return;
                    lightCtx = cpu.eax;
                    if (lightCtx == 0u)
                    {
                        skipRender = true;
                    }
                    else
                    {
                        const reg32 m2 = rc::ld32(0x00b69c04u);
                        const reg32 g2 = rc::ld32(m2 + 0x0cu);
                        const uint32_t gFlags = rc::ld16(g2 + 0x0eu);
                        cpu.esp = scratchEsp - 32u;
                        rc::st32(cpu.esp + 4u, lightCtx);
                        rc::st32(cpu.esp + 8u, 0x00a6cfe0u);
                        rc::st32(cpu.esp + 12u, mat);
                        rc::st32(cpu.esp + 16u, rc::ld32(view + 0x40u));
                        rc::st32(cpu.esp + 20u, camPosAddr);
                        rc::st32(cpu.esp + 24u, view);
                        rc::st32(cpu.esp + 28u, gFlags);
                        sub_7472d0(app, cpu);
                        if (cpu.terminate)
                            return;
                        rflags &= ~0x200u;
                    }
                }
                else
                {
                    lightCtx = rc::ld32(view + 0x4cu);
                }
            }
        }

        const reg32 finalModel = rc::ld32(0x00b69c04u);
        if (!skipRender)
        {
            cpu.esp = scratchEsp - 28u;
            rc::st32(cpu.esp + 4u, finalModel);
            rc::st32(cpu.esp + 8u, useMat);
            rc::st32(cpu.esp + 12u, lightCtx);
            rc::st32(cpu.esp + 16u, rflags);
            rc::st32(cpu.esp + 20u, 0u);
            rc::st32(cpu.esp + 24u, 0u);
            cpu.ecx = view;
            sub_729320(app, cpu);
            if (cpu.terminate)
                return;
        }

        // Inline sub_73a4b0(statBucket, [0xb69c04]).
        const reg32 statModel = rc::ld32(0x00b69c04u);
        const reg32 statGeom = rc::ld32(statModel + 0x0cu);
        if (statGeom)
        {
            rc::st32(0x00b42960u + statBucket * 4u, rc::ld32(0x00b42960u + statBucket * 4u) + 1u);
            const int32_t tris = int16_t(rc::ld16(statGeom + 0x14u));
            rc::st32(0x00b42e48u + statBucket * 4u, uint32_t(int32_t(rc::ld32(0x00b42e48u + statBucket * 4u)) + tris));
        }
        rc::st32(0x00b69c04u, 0u);
    }

    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = savedEsp + 12u;
}

}

namespace native
{

void sub_727230(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_enabled_setting;
    if (__builtin_expect(!s_enabled_setting.get("native_mesh_flush", true), 0))
        return sub_727230_guest(app, cpu);
    meshFlushNative(app, cpu);
}

void sub_79fdb0(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_enabled_setting;
    if (__builtin_expect(!s_enabled_setting.get("native_scenery_bvh", true), 0))
        return sub_79fdb0_guest(app, cpu);
    sceneryBvhWalkNative(app, cpu);
}

void sub_79fa60(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_enabled_setting;
    if (__builtin_expect(!s_enabled_setting.get("native_scenery_bvh", true), 0))
        return sub_79fa60_guest(app, cpu);
    sceneryEnqueueNative(app, cpu);
}

void sub_79afa0(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_enabled_setting;
    if (__builtin_expect(!s_enabled_setting.get("native_scenery_bvh", true), 0))
        return sub_79afa0_guest(app, cpu);
    sceneryRenderListNative(app, cpu);
}

}

void installRenderNatives(win32::WinApplication& app)
{
    s_origSetTransforms = app.replaceMethod(0x0071e660u, &nativeSetTransforms);
    if (s_origSetTransforms)
        pf::logInfo("render: native NEON Effect::SetTransforms installed at 0x0071e660 (native_transforms)");
    else
        pf::logError("render: 0x0071e660 not registered");
    pf::logInfo("render: native MeshFlush (0x727230=%s), SceneryBVH+Cull+List (0x79fdb0/0x79fa60/0x79afa0=%s)",
                pf::Config::getBool("native_mesh_flush", true) ? "on" : "off",
                pf::Config::getBool("native_scenery_bvh", true) ? "on" : "off");
}

}
