// Native versions of the hottest EA audio kernels of NFSC.exe (generate.py NATIVE_OVERRIDES), after
// NFSUG2_VITA's audio_kernels.h. Run 71's audio-thread profile: 0x8AD305 15.5 %, 0x89F363 9.2 %, 0x8AD12E 3.8 %.
//
// 0x8AD305 mix    (dst, src, gain, n): dst[i] += src[i] * gain
// 0x8AD12E scale  (dst, src, gain, n): dst[i]  = src[i] * gain
//   Both take an SSE path ([0xBC6E88] set, all three 16-byte aligned) or an x87 one; single precision either way
//   in the result, so float NEON math matches the SSE path exactly and the x87 path to rounding.
// 0x89F363 filter (n, a, b, c, d, x0, in, buf, out1, out2, accumulate): per frame i, with x = x0 then y(i-1):
//   y = in[i] - x * a - b * buf[i + 1]          stored to out1[i] as float, the next x reads it back
//   z = (c * buf[i] + buf[i + 1]) * d           out2[i] = z, or out2[i] += z when accumulate
//   returns the last x in st0 (x0 when n <= 0). Computed in double like the translated x87 code.
//
// Setting audio_kernel_check=N: the first N calls of each kernel also run the translated body on a copy and log
// any difference (then restore the native result).

#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <arm_neon.h>
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_8ad305_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8ad12e_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_89f363_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_537310_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8b074c_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_89f4f6_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8b6d00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8abbb2_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8a1090_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_536c40(win32::WinApplication* app, x86::CPU& cpu);
void sub_8a3d74(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

inline reg32 arg(const x86::CPU& cpu, int n)
{
    return rc::ld32(cpu.esp + 4 + 4 * n);
}

inline float argf(const x86::CPU& cpu, int n)
{
    return rc::ldf32(cpu.esp + 4 + 4 * n);
}

void mix(float* dst, const float* src, float gain, int32_t n)
{
    int32_t i = 0;
    const float32x4_t g = vdupq_n_f32(gain);
    for (; i + 8 <= n; i += 8)
    {
        float32x4_t d0 = vld1q_f32(dst + i);
        float32x4_t d1 = vld1q_f32(dst + i + 4);
        const float32x4_t s0 = vld1q_f32(src + i);
        const float32x4_t s1 = vld1q_f32(src + i + 4);
        vst1q_f32(dst + i,     vmlaq_f32(d0, s0, g));
        vst1q_f32(dst + i + 4, vmlaq_f32(d1, s1, g));
    }
    for (; i + 4 <= n; i += 4)
        vst1q_f32(dst + i, vmlaq_f32(vld1q_f32(dst + i), vld1q_f32(src + i), g));
    for (; i < n; ++i)
        dst[i] = dst[i] + src[i] * gain;
}

void scale(float* dst, const float* src, float gain, int32_t n)
{
    int32_t i = 0;
    const float32x4_t g = vdupq_n_f32(gain);
    for (; i + 8 <= n; i += 8)
    {
        const float32x4_t s0 = vld1q_f32(src + i);
        const float32x4_t s1 = vld1q_f32(src + i + 4);
        vst1q_f32(dst + i,     vmulq_f32(s0, g));
        vst1q_f32(dst + i + 4, vmulq_f32(s1, g));
    }
    for (; i + 4 <= n; i += 4)
        vst1q_f32(dst + i, vmulq_f32(vld1q_f32(src + i), g));
    for (; i < n; ++i)
        dst[i] = src[i] * gain;
}

// The guest loops run while dst < dst + n * 4 (unsigned): n <= 0 does nothing. They use the pointers as given;
// the SSE path requires n to be a multiple of 16 floats, the x87 one of 4 (aligned case) or any n.
float* floats(reg32 address)
{
    return reinterpret_cast<float*>(rc::host(address));
}

int s_checks = -1;

int checksLeft()
{
    if (s_checks < 0)
        s_checks = std::max(0, pf::Config::getInt("audio_kernel_check", 0));
    return s_checks;
}

struct Region
{
    reg32 address;
    reg32 bytes;
};

// Runs the translated body on the current memory after the native one ran on a saved copy; compares, logs,
// and leaves the native result in place.
template <typename Native, typename Guest>
void checked(win32::WinApplication* app, x86::CPU& cpu, const char* name, std::initializer_list<Region> outputs,
             Native native, Guest guest, bool fpuResult)
{
    --s_checks;
    std::vector<std::vector<uint8_t>> before;
    for (const Region& r : outputs)
        before.emplace_back(rc::host(r.address), rc::host(r.address) + r.bytes);
    const reg32 depth = cpu.fpu.count;
    native(app, cpu);
    const double nativeResult = fpuResult ? cpu.fpu.pop() : 0.0;
    std::vector<std::vector<uint8_t>> mine;
    size_t k = 0;
    for (const Region& r : outputs)
    {
        mine.emplace_back(rc::host(r.address), rc::host(r.address) + r.bytes);
        memcpy(rc::host(r.address), before[k++].data(), r.bytes);
    }
    guest(app, cpu);
    const double guestResult = fpuResult ? cpu.fpu.pop() : 0.0;
    reg32 differing = 0;
    float worst = 0.0f;
    k = 0;
    for (const Region& r : outputs)
    {
        const float* g = floats(r.address);
        const float* m = reinterpret_cast<const float*>(mine[k].data());
        for (reg32 i = 0; i < r.bytes / 4; ++i)
        {
            if (memcmp(&g[i], &m[i], 4) != 0)
            {
                ++differing;
                worst = std::max(worst, std::fabs(g[i] - m[i]));
            }
        }
        memcpy(rc::host(r.address), mine[k++].data(), r.bytes);
    }
    // Registers stay as the translated body left them (valid guest state); the x87 stack gets the native result.
    cpu.fpu.count = depth;
    if (fpuResult)
        cpu.fpu.push(nativeResult);
    if (differing || nativeResult != guestResult)
        pf::logInfo("audio kernel %s: %u floats differ (largest gap %g), result %.9g vs %.9g (native vs guest)", name,
                    unsigned(differing), double(worst), nativeResult, guestResult);
    else if (s_checks == 0)
        pf::logInfo("audio kernel check: last check (%s) identical", name);
}

void mixNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 3));
    if (n > 0)
        mix(floats(arg(cpu, 0)), floats(arg(cpu, 1)), argf(cpu, 2), n);
}

void scaleNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 3));
    if (n > 0)
        scale(floats(arg(cpu, 0)), floats(arg(cpu, 1)), argf(cpu, 2), n);
}

void filterNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 0));
    const float af = argf(cpu, 1), bf = argf(cpu, 2), cf = argf(cpu, 3), df = argf(cpu, 4);
    float x = argf(cpu, 5);
    const float* in = floats(arg(cpu, 6));
    const float* buf = floats(arg(cpu, 7));
    float* out1 = floats(arg(cpu, 8));
    float* out2 = floats(arg(cpu, 9));
    const bool accumulate = arg(cpu, 10) != 0;
    if (n <= 0)
    {
        cpu.fpu.push(double(x));
        return;
    }
    const uintptr_t uOut1 = reinterpret_cast<uintptr_t>(out1);
    const uintptr_t uOut2 = reinterpret_cast<uintptr_t>(out2);
    const uintptr_t uBuf = reinterpret_cast<uintptr_t>(buf);
    const uintptr_t uIn = reinterpret_cast<uintptr_t>(in);
    const uintptr_t bytes = uintptr_t(n) * 4u;
    const auto overlaps = [](uintptr_t a, uintptr_t aLen, uintptr_t b, uintptr_t bLen)
    { return a < b + bLen && b < a + aLen; };
    const bool splitSafe = !overlaps(uOut1, bytes, uBuf, bytes + 4u)
                        && !overlaps(uOut2, bytes, uBuf, bytes + 4u)
                        && !overlaps(uOut2, bytes, uIn, bytes)
                        && !overlaps(uOut1, bytes, uOut2, bytes);
    if (__builtin_expect(splitSafe, 1))
    {
        // Pass 1 (out2): zero loop-carried dependency -> 4-wide ARM NEON.
        int32_t i = 0;
        const float32x4_t vc = vdupq_n_f32(cf);
        const float32x4_t vd = vdupq_n_f32(df);
        if (accumulate)
        {
            for (; i + 4 <= n; i += 4)
            {
                const float32x4_t b0 = vld1q_f32(buf + i);
                const float32x4_t b1 = vld1q_f32(buf + i + 1);
                const float32x4_t z = vmulq_f32(vmlaq_f32(b1, b0, vc), vd);
                vst1q_f32(out2 + i, vaddq_f32(vld1q_f32(out2 + i), z));
            }
            for (; i < n; ++i)
                out2[i] += (cf * buf[i] + buf[i + 1]) * df;
        }
        else
        {
            for (; i + 4 <= n; i += 4)
            {
                const float32x4_t b0 = vld1q_f32(buf + i);
                const float32x4_t b1 = vld1q_f32(buf + i + 1);
                vst1q_f32(out2 + i, vmulq_f32(vmlaq_f32(b1, b0, vc), vd));
            }
            for (; i < n; ++i)
                out2[i] = (cf * buf[i] + buf[i + 1]) * df;
        }
        // Pass 2 (out1): tight single-precision VFP 1-pole recurrence (rounded to float each step like guest).
        for (int32_t j = 0; j < n; ++j)
        {
            const float y = (in[j] - x * af) - bf * buf[j + 1];
            out1[j] = y;
            x = y;
        }
    }
    else
    {
        for (int32_t i = 0; i < n; ++i)
        {
            const float y = (in[i] - x * af) - bf * buf[i + 1];
            out1[i] = y;
            const float z = (cf * buf[i] + buf[i + 1]) * df;
            out2[i] = accumulate ? (z + out2[i]) : z;
            x = y;
        }
    }
    cpu.fpu.push(double(x));
}

// 0x8AB884 EA XAS v1 4-bit ADPCM decoder: decodes one 76-byte block per channel into 128 floats (4 sub-blocks of 32
// samples, decoded 4-wide in NEON matching the guest SSE path bit-for-bit). Returns 0x80 in eax.
win32::MethodPtr s_xasGuest = nullptr;

void xasDecodeNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 decoder = arg(cpu, 0);
    const reg32 outDesc = arg(cpu, 1);
    if (int32_t(rc::ld32(decoder + 0x38u)) <= 0)
    {
        const reg32 savedEsp = cpu.esp;
        cpu.esp = savedEsp - 4u;
        cpu.ecx = decoder;
        sub_8a3d74(app, cpu);
        cpu.esp = savedEsp;
        const reg32 block = cpu.eax;
        rc::st32(decoder + 0x34u, rc::ld32(block));
        rc::st32(decoder + 0x38u, rc::ld32(block + 4u));
    }
    const uint32_t channels = rc::ld8(decoder + 0x2eu);
    if (channels > 0)
    {
        const uint32_t stride = rc::ld16(outDesc + 0x0eu);
        const reg32 outBase = rc::ld32(outDesc + 0x04u);
        const float* const coefTable = floats(0x00a04330u);
        const float* const scaleTable = floats(0x00a04350u);
        constexpr float Int16Scale = 1.0f / 32768.0f;
        for (uint32_t ch = 0; ch < channels; ++ch)
        {
            const reg32 srcAddr = rc::ld32(decoder + 0x34u);
            const uint8_t* src = rc::host(srcAddr);
            float* dst = floats(outBase + ch * stride * 4u);
            float c1[4], c2[4], sc[4], h0[4], h1[4];
            for (int k = 0; k < 4; ++k)
            {
                const uint8_t b0 = src[4 * k + 0];
                const int8_t  b1 = int8_t(src[4 * k + 1]);
                const uint8_t b2 = src[4 * k + 2];
                const int8_t  b3 = int8_t(src[4 * k + 3]);
                const uint32_t ci = b0 & 0xfu;
                c1[k] = coefTable[ci * 2u + 0u];
                c2[k] = coefTable[ci * 2u + 1u];
                sc[k] = scaleTable[b2 & 0xfu];
                h0[k] = float(int32_t(uint32_t(int32_t(b1)) << 8) + int32_t(b0 & 0xf0u)) * Int16Scale;
                h1[k] = float(int32_t(uint32_t(int32_t(b3)) << 8) + int32_t(b2 & 0xf0u)) * Int16Scale;
                dst[k * 32 + 0] = h0[k];
                dst[k * 32 + 1] = h1[k];
            }
            const float32x4_t vc1 = vld1q_f32(c1);
            const float32x4_t vc2 = vld1q_f32(c2);
            const float32x4_t vsc = vld1q_f32(sc);
            float32x4_t vprev0 = vld1q_f32(h0);
            float32x4_t vprev1 = vld1q_f32(h1);
            const uint8_t* p = src + 16;
            float* out0 = dst + 2;
            float* out1 = dst + 34;
            float* out2 = dst + 66;
            float* out3 = dst + 98;
            for (int g = 0; g < 15; ++g, p += 4, out0 += 2, out1 += 2, out2 += 2, out3 += 2)
            {
                const int32_t hi[4] = {
                    int32_t(uint32_t(p[0] & 0xf0u) << 24),
                    int32_t(uint32_t(p[1] & 0xf0u) << 24),
                    int32_t(uint32_t(p[2] & 0xf0u) << 24),
                    int32_t(uint32_t(p[3] & 0xf0u) << 24),
                };
                const int32_t lo[4] = {
                    int32_t(uint32_t(p[0]) << 28),
                    int32_t(uint32_t(p[1]) << 28),
                    int32_t(uint32_t(p[2]) << 28),
                    int32_t(uint32_t(p[3]) << 28),
                };
                const float32x4_t fhi = vmulq_f32(vcvtq_f32_s32(vld1q_s32(hi)), vsc);
                const float32x4_t flo = vmulq_f32(vcvtq_f32_s32(vld1q_s32(lo)), vsc);
                const float32x4_t n1 = vaddq_f32(vmulq_f32(vprev0, vc2), vaddq_f32(fhi, vmulq_f32(vprev1, vc1)));
                const float32x4_t n2 = vaddq_f32(vmulq_f32(vprev1, vc2), vaddq_f32(flo, vmulq_f32(n1, vc1)));
                const float32x4x2_t zipped = vzipq_f32(n1, n2);
                vst1_f32(out0, vget_low_f32(zipped.val[0]));
                vst1_f32(out1, vget_high_f32(zipped.val[0]));
                vst1_f32(out2, vget_low_f32(zipped.val[1]));
                vst1_f32(out3, vget_high_f32(zipped.val[1]));
                vprev0 = n1;
                vprev1 = n2;
            }
            rc::st32(decoder + 0x34u, srcAddr + 0x4cu);
        }
    }
    rc::st32(decoder + 0x38u, rc::ld32(decoder + 0x38u) - 0x80u);
    cpu.eax = 0x80u;
}

inline bool audioDspExtra()
{
    static pf::LazyBool s_setting;
    return s_setting.get("audio_dsp_extra", true);
}

inline bool rangesOverlap(reg32 a, reg32 b, uint32_t bytes)
{
    return (a < b) ? (b - a < bytes) : (a - b < bytes);
}

// 0x00537310: audio spline 32-float block -> saturated int16_t PCM (10.67M PGO hits under EA SND lock).
// __thiscall bool(void* this_ecx, int32_t startSample, int32_t count, int16_t* dst), ret 0xc.
inline void callSplineRefill(win32::WinApplication* app, x86::CPU& cpu, reg32 thisPtr, int32_t block)
{
    const reg32 savedEsp = cpu.esp;
    const reg32 savedEbx = cpu.ebx, savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
    cpu.esp = savedEsp - 24u;
    rc::st32(cpu.esp + 4u, reg32(block));
    cpu.ecx = thisPtr;
    sub_536c40(app, cpu);
    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esi = savedEsi;
    cpu.edi = savedEdi;
    cpu.esp = savedEsp;
}

void splineToInt16Native(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 thisPtr = cpu.ecx;
    const int32_t startSample = int32_t(arg(cpu, 0));
    const int32_t count = int32_t(arg(cpu, 1));
    const reg32 dstGuest = arg(cpu, 2);

    const int32_t total = int32_t(rc::ld32(thisPtr + 0x14u));
    if (startSample < 0 || startSample + count - 1 >= total)
    {
        cpu.eax = (cpu.eax & 0xffffff00u);
        return;
    }

    const int32_t startBlock = startSample >> 5;
    if (startBlock != int32_t(rc::ld32(thisPtr + 0x2cu)))
        callSplineRefill(app, cpu, thisPtr, startBlock);

    if (count > 0)
    {
        const float* blockBase = reinterpret_cast<const float*>(rc::host(thisPtr + 0x30u));
        int16_t* dst = reinterpret_cast<int16_t*>(rc::host(dstGuest));
        int32_t idx = startSample & 31;
        int32_t rem = count;
        const float32x4_t vlo = vdupq_n_f32(-32768.0f);
        const float32x4_t vhi = vdupq_n_f32(32767.0f);
        const float32x4_t vzero = vdupq_n_f32(0.0f);
        const float32x4_t vposHalf = vdupq_n_f32(0.5f);
        const float32x4_t vnegHalf = vdupq_n_f32(-0.5f);

        while (rem > 0)
        {
            const int32_t avail = 32 - idx;
            const int32_t chunk = rem < avail ? rem : avail;
            const float* src = blockBase + idx;
            int32_t i = 0;
            for (; i + 4 <= chunk; i += 4)
            {
                float32x4_t v = vld1q_f32(src + i);
                v = vminq_f32(vmaxq_f32(v, vlo), vhi);
                const float32x4_t bias = vbslq_f32(vcltq_f32(v, vzero), vnegHalf, vposHalf);
                const int32x4_t iv = vcvtq_s32_f32(vaddq_f32(v, bias));
                vst1_s16(dst + i, vqmovn_s32(iv));
            }
            for (; i < chunk; ++i)
            {
                float v = src[i];
                if (v < -32768.0f)
                    v = -32768.0f;
                else if (v > 32767.0f)
                    v = 32767.0f;
                const int32_t iv = int32_t(v < 0.0f ? v - 0.5f : v + 0.5f);
                dst[i] = int16_t(iv < -32768 ? -32768 : (iv > 32767 ? 32767 : iv));
            }
            dst += chunk;
            idx += chunk;
            rem -= chunk;
            if (idx == 32)
            {
                const int32_t nextBlock = int32_t(rc::ld32(thisPtr + 0x2cu)) + 1;
                callSplineRefill(app, cpu, thisPtr, nextBlock);
                idx = 0;
            }
        }
    }
    cpu.eax = (cpu.eax & 0xffffff00u) | 1u;
}

// 0x008b074c: clamp float buffer to [lo, hi] in place (5.52M PGO hits).
// cdecl void(float* buf, float lo, float hi, uint32_t count)
void clampFloatNative(win32::WinApplication*, x86::CPU& cpu)
{
    float* buf = reinterpret_cast<float*>(rc::host(arg(cpu, 0)));
    const float lo = argf(cpu, 1);
    const float hi = argf(cpu, 2);
    const uint32_t n = arg(cpu, 3);
    const float32x4_t vlo = vdupq_n_f32(lo);
    const float32x4_t vhi = vdupq_n_f32(hi);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        float32x4_t a = vld1q_f32(buf + i);
        float32x4_t b = vld1q_f32(buf + i + 4);
        a = vminq_f32(vmaxq_f32(a, vlo), vhi);
        b = vminq_f32(vmaxq_f32(b, vlo), vhi);
        vst1q_f32(buf + i, a);
        vst1q_f32(buf + i + 4, b);
    }
    for (; i + 4 <= n; i += 4)
    {
        float32x4_t a = vld1q_f32(buf + i);
        vst1q_f32(buf + i, vminq_f32(vmaxq_f32(a, vlo), vhi));
    }
    for (; i < n; ++i)
    {
        float v = buf[i];
        if (v < lo) v = lo;
        else if (v > hi) v = hi;
        buf[i] = v;
    }
}

// 0x0089f4f6: EA reverb all-pass filter (5.50M PGO hits).
// cdecl void(int32_t count, float coeff, float gain, const float* in, float* delayRd, float* delayWr, float* out, int32_t addMode)
void allpassReverbNative(win32::WinApplication*, x86::CPU& cpu)
{
    const int32_t n = int32_t(arg(cpu, 0));
    if (n <= 0)
        return;
    const float coeff = argf(cpu, 1);
    const float gain = argf(cpu, 2);
    const reg32 inA = arg(cpu, 3);
    const reg32 rdA = arg(cpu, 4);
    const reg32 wrA = arg(cpu, 5);
    const reg32 outA = arg(cpu, 6);
    const int32_t addMode = int32_t(arg(cpu, 7));

    const float* in = reinterpret_cast<const float*>(rc::host(inA));
    float* rd = reinterpret_cast<float*>(rc::host(rdA));
    float* wr = reinterpret_cast<float*>(rc::host(wrA));
    float* out = reinterpret_cast<float*>(rc::host(outA));

    // Exact anti-denormal constant at [0x00a03bb8] (0x219392ef ~= 1e-18f).
    const float k = rc::bitsF32(0x219392efu);
    const uint32_t bytes = uint32_t(n) * 4u;
    const bool safeSimd = !rangesOverlap(rdA, wrA, bytes)
                       && !rangesOverlap(rdA, inA, bytes)
                       && !rangesOverlap(rdA, outA, bytes)
                       && !rangesOverlap(wrA, inA, bytes)
                       && !rangesOverlap(wrA, outA, bytes)
                       && (inA == outA || !rangesOverlap(inA, outA, bytes));

    int32_t i = 0;
    if (safeSimd)
    {
        const float32x4_t vc = vdupq_n_f32(coeff);
        const float32x4_t vg = vdupq_n_f32(gain);
        const float32x4_t vk = vdupq_n_f32(k);
        if (!addMode)
        {
            for (; i + 4 <= n; i += 4)
            {
                const float32x4_t r = vsubq_f32(vaddq_f32(vld1q_f32(rd + i), vk), vk);
                vst1q_f32(rd + i, r);
                const float32x4_t rawW = vmlsq_f32(vld1q_f32(in + i), vc, r);
                const float32x4_t w = vsubq_f32(vaddq_f32(rawW, vk), vk);
                vst1q_f32(wr + i, w);
                const float32x4_t y = vmulq_f32(vmlaq_f32(r, w, vc), vg);
                vst1q_f32(out + i, y);
            }
        }
        else
        {
            for (; i + 4 <= n; i += 4)
            {
                const float32x4_t r = vsubq_f32(vaddq_f32(vld1q_f32(rd + i), vk), vk);
                vst1q_f32(rd + i, r);
                const float32x4_t rawW = vmlsq_f32(vld1q_f32(in + i), vc, r);
                const float32x4_t w = vsubq_f32(vaddq_f32(rawW, vk), vk);
                vst1q_f32(wr + i, w);
                const float32x4_t y = vmulq_f32(vmlaq_f32(r, w, vc), vg);
                vst1q_f32(out + i, vaddq_f32(vld1q_f32(out + i), y));
            }
        }
    }
    if (!addMode)
    {
        for (; i < n; ++i)
        {
            const float r = (rd[i] + k) - k;
            rd[i] = r;
            const float w = ((in[i] - coeff * r) + k) - k;
            wr[i] = w;
            out[i] = (w * coeff + r) * gain;
        }
    }
    else
    {
        for (; i < n; ++i)
        {
            const float r = (rd[i] + k) - k;
            rd[i] = r;
            const float w = ((in[i] - coeff * r) + k) - k;
            wr[i] = w;
            out[i] += (w * coeff + r) * gain;
        }
    }
}

// 0x008b6d00: 1-pole IIR low-pass filter (4.77M PGO hits).
// cdecl void(float* state, int32_t count, const float* in, float* out)
void onePoleLpNative(win32::WinApplication*, x86::CPU& cpu)
{
    float* state = reinterpret_cast<float*>(rc::host(arg(cpu, 0)));
    const int32_t n = int32_t(arg(cpu, 1));
    const float* in = reinterpret_cast<const float*>(rc::host(arg(cpu, 2)));
    float* out = reinterpret_cast<float*>(rc::host(arg(cpu, 3)));
    float y = state[0];
    const float a = state[1];
    const float b = state[2];
    int32_t i = 0;
    for (; i + 4 <= n; i += 4)
    {
        const float x0 = in[i], x1 = in[i + 1], x2 = in[i + 2], x3 = in[i + 3];
        y = y * a + x0 * b; out[i]     = y;
        y = y * a + x1 * b; out[i + 1] = y;
        y = y * a + x2 * b; out[i + 2] = y;
        y = y * a + x3 * b; out[i + 3] = y;
    }
    for (; i < n; ++i)
    {
        y = y * a + in[i] * b;
        out[i] = y;
    }
    state[0] = y;
}

// 0x008abbb2: 16.16 fixed-point linear audio resampler (3.77M PGO hits).
// __stdcall void(uint32_t count, const float* in, float* out, uint32_t* pIdx, uint32_t* pFrac, uint32_t step), ret 0x18.
void resampleLinear2Native(win32::WinApplication*, x86::CPU& cpu)
{
    const uint32_t count = arg(cpu, 0);
    const float* in = reinterpret_cast<const float*>(rc::host(arg(cpu, 1)));
    float* out = reinterpret_cast<float*>(rc::host(arg(cpu, 2)));
    const reg32 idxAddr = arg(cpu, 3);
    const reg32 fracAddr = arg(cpu, 4);
    const uint64_t step = uint64_t(arg(cpu, 5));

    const uint32_t initIdx = rc::ld32(idxAddr);
    const uint32_t initFrac16 = rc::ld16(fracAddr + 2u);
    uint64_t pos = (uint64_t(initIdx) << 16) | uint64_t(initFrac16);

    // Exact scale constant from [0x00a04388] (0x377ffc9c ~= 1.5258e-5f).
    const float scale = rc::bitsF32(0x377ffc9cu);
    uint32_t i = 0;
    const float32x4_t vscale = vdupq_n_f32(scale);
    for (; i + 4 <= count; i += 4)
    {
        const uint64_t p0 = pos;
        const uint64_t p1 = p0 + step;
        const uint64_t p2 = p1 + step;
        const uint64_t p3 = p2 + step;
        pos = p3 + step;

        const uint32_t i0 = uint32_t(p0 >> 16), i1 = uint32_t(p1 >> 16);
        const uint32_t i2 = uint32_t(p2 >> 16), i3 = uint32_t(p3 >> 16);
        const float s0a[4] = { in[i0],     in[i1],     in[i2],     in[i3]     };
        const float s1a[4] = { in[i0 + 1], in[i1 + 1], in[i2 + 1], in[i3 + 1] };
        const float fa[4]  = { float(uint32_t(p0 & 0xffffu)), float(uint32_t(p1 & 0xffffu)),
                               float(uint32_t(p2 & 0xffffu)), float(uint32_t(p3 & 0xffffu)) };
        const float32x4_t vs0 = vld1q_f32(s0a);
        const float32x4_t vs1 = vld1q_f32(s1a);
        const float32x4_t vf = vmulq_f32(vld1q_f32(fa), vscale);
        vst1q_f32(out + i, vmlaq_f32(vs0, vsubq_f32(vs1, vs0), vf));
    }
    for (; i < count; ++i)
    {
        const uint32_t idx = uint32_t(pos >> 16);
        const float frac = float(uint32_t(pos & 0xffffu)) * scale;
        out[i] = in[idx] + (in[idx + 1] - in[idx]) * frac;
        pos += step;
    }

    const uint32_t endIdx = uint32_t(pos >> 16);
    const uint32_t endFrac = uint32_t(pos & 0xffffu) << 16;
    rc::st32(fracAddr, endFrac);
    rc::st32(idxAddr, endIdx);
    cpu.edx = endIdx;
}

}

namespace native
{

void sub_8ad305(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const int32_t n = int32_t(arg(cpu, 3));
        checked(app, cpu, "mix 0x8ad305", { { arg(cpu, 0), reg32(std::max(n, 0)) * 4 } }, mixNative,
                sub_8ad305_guest, false);
        return;
    }
    mixNative(app, cpu);
    cpu.esp += 4;           // as the guest's ret (see native_math.cpp popReturn)
}

void sub_8ad12e(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const int32_t n = int32_t(arg(cpu, 3));
        checked(app, cpu, "scale 0x8ad12e", { { arg(cpu, 0), reg32(std::max(n, 0)) * 4 } }, scaleNative,
                sub_8ad12e_guest, false);
        return;
    }
    scaleNative(app, cpu);
    cpu.esp += 4;
}

void sub_89f363(win32::WinApplication* app, x86::CPU& cpu)
{
    if (checksLeft() > 0)
    {
        const reg32 bytes = reg32(std::max(int32_t(arg(cpu, 0)), 0)) * 4;
        checked(app, cpu, "filter 0x89f363", { { arg(cpu, 8), bytes }, { arg(cpu, 9), bytes } }, filterNative,
                sub_89f363_guest, true);
        return;
    }
    filterNative(app, cpu);
    cpu.esp += 4;
}

void sub_8ab884(win32::WinApplication* app, x86::CPU& cpu)
{
    xasDecodeNative(app, cpu);
    cpu.esp += 4;
}

void sub_537310(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra(), 0))
        return sub_537310_guest(app, cpu);
    splineToInt16Native(app, cpu);
    cpu.esp += 16;          // __thiscall ret 0xc
}

void sub_8b074c(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra(), 0))
        return sub_8b074c_guest(app, cpu);
    clampFloatNative(app, cpu);
    cpu.esp += 4;
}

void sub_89f4f6(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra(), 0))
        return sub_89f4f6_guest(app, cpu);
    allpassReverbNative(app, cpu);
    cpu.esp += 4;
}

void sub_8b6d00(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra() || int32_t(arg(cpu, 1)) <= 0, 0))
        return sub_8b6d00_guest(app, cpu);
    onePoleLpNative(app, cpu);
    cpu.esp += 4;
}

void sub_8abbb2(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra(), 0))
        return sub_8abbb2_guest(app, cpu);
    resampleLinear2Native(app, cpu);
    cpu.esp += 28;          // __stdcall ret 0x18
}

void sub_8a1090(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(!audioDspExtra(), 0))
        return sub_8a1090_guest(app, cpu);
    const int32_t bytes = int32_t(arg(cpu, 1));
    if (bytes > 0)
        memset(rc::host(arg(cpu, 0)), 0, size_t(bytes));
    cpu.esp += 4;
}

}

void installAudioKernels(win32::WinApplication& app)
{
    s_xasGuest = app.replaceMethod(0x008ab884u, &native::sub_8ab884);
    if (s_xasGuest)
        pf::logInfo("audio: native NEON XAS decoder installed at 0x008ab884");
    else
        pf::logError("audio: XAS decoder 0x008ab884 not registered");
    pf::logInfo("audio: extra NEON DSP kernels %s (audio_dsp_extra)", audioDspExtra() ? "active" : "disabled");
}

}
