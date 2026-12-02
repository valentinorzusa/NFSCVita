// Native versions of hot x87 leaf functions of NFSC.exe (generate.py NATIVE_OVERRIDES), after NFSUG2_VITA's
// src/ug2/native.cpp (_ftol2) and its hot-function conversions. Run 151's game-thread profile: 0071b630 1.9 %,
// 0087eac0 1.4 %, 0046fcc0 0.7 %, 0070f0b0 0.7 %.
//
// The translated x87 code keeps the stack in double and rounds only at fst/fstp dword; these do the same in the same
// order, so the results are bit-identical to the translated bodies (setting native_check=N compares the first N calls
// of each against them and logs any difference).
//
// 0087eac0 _ftol2: st0 (popped) to edx:eax, truncated toward zero.
// 0070f0b0 box transform (cdecl; matrix, min*, max*): Arvo's method. Per axis the translation (row 3), then for
//   rows i = 0..2 and column j: a = min[i] * m[i][j] (double), b = float(max[i] * m[i][j]); if a < b the minimum
//   gets a and the maximum b, else the minimum b and the maximum a. min and max are written back as floats.
// 0071b630 box against the view's 6 planes (thiscall; min*, max*, matrix or 0): returns 0 outside, 1 crossing,
//   2 inside. The planes are 16 bytes each from [this] + 0x140 (x, y, z, w).
// 0046fcc0 square overlap (cdecl; p*, e*, q*, r float): 0 when p.x - r > q.x, r + e.x < q.x, p.y - r > q.y or
//   r + e.y < q.y, else 1 (NaN compares as the x87 test does: never rejects).

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace nfsc
{

void sub_87eac0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70f0b0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_71b630_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46fcc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79f9c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a910_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_406790_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6fa390_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_813d20(win32::WinApplication* app, x86::CPU& cpu);

static bool s_drivingActive = false;

void setDrivingActive(bool driving)
{
    s_drivingActive = driving;
}

namespace
{

using x86::reg32;

inline reg32 arg(const x86::CPU& cpu, int n)
{
    return rc::ld32(cpu.esp + 4 + 4 * n);
}

inline double ldf(reg32 address)
{
    return double(rc::ldf32(address));
}

// A native function leaves cpu.esp as the guest's ret would (return address plus the callee-popped bytes):
// address-taken guest functions write cpu.esp on return, and a caller that reached them through dynamic_call takes
// esp from it. Without this, _ftol2 reached indirectly returned with esp 4 bytes low; a caller further up popped
// the wrong saved edi and the stream library 0x8d14a0 crashed with edi = a heap pointer (runs 158-161, the same
// dump four times; native_math=off ran clean in run 162).
inline void popReturn(x86::CPU& cpu, reg32 popped)
{
    cpu.esp += 4 + popped;
}

// Each override has its own budget of native_check calls (a shared one went almost all to _ftol2).
// Setting native_math=off runs the translated bodies instead of the native versions (to rule them out).
bool nativeOff()
{
    static pf::LazyBool off_setting;
    const bool off = !off_setting.get("native_math", true);
    return off;
}

int checksLeft(int& left)
{
    if (left < 0)
        left = std::max(0, pf::Config::getInt("native_check", 0));
    return left;
}

struct Region
{
    reg32 address = 0;
    reg32 bytes = 0;        // up to 16
};

// Runs native, then the translated body on the same inputs, and compares eax/edx, the x87 depth and top, and the
// bytes of up to two memory regions; the native result stays.
template <typename Native, typename Guest>
void checked(win32::WinApplication* app, x86::CPU& cpu, int& left, reg32 popped, const char* name, Native native,
             Guest guest, Region r0 = Region(), Region r1 = Region())
{
    --left;
    const reg32 esp = cpu.esp;
    Region regions[2] = { r0, r1 };
    uint8_t before[2][16], mine[2][16];
    for (int k = 0; k < 2; ++k)
        if (regions[k].bytes)
            memcpy(before[k], rc::host(regions[k].address), regions[k].bytes);
    const reg32 count = cpu.fpu.count, ecx = cpu.ecx;
    double regs[8];
    memcpy(regs, cpu.fpu.regs, sizeof(regs));
    native(app, cpu);
    const reg32 eax = cpu.eax, edx = cpu.edx, nativeCount = cpu.fpu.count;
    double nativeRegs[8];
    memcpy(nativeRegs, cpu.fpu.regs, sizeof(nativeRegs));
    for (int k = 0; k < 2; ++k)
        if (regions[k].bytes)
            memcpy(mine[k], rc::host(regions[k].address), regions[k].bytes);
    for (int k = 1; k >= 0; --k)
        if (regions[k].bytes)
            memcpy(rc::host(regions[k].address), before[k], regions[k].bytes);
    cpu.fpu.count = count;
    memcpy(cpu.fpu.regs, regs, sizeof(regs));
    cpu.ecx = ecx;
    cpu.esp = esp;
    guest(app, cpu);
    // edx and esp are compared only for _ftol2: it returns a 64-bit result and is address-taken, so its body leaves
    // cpu.esp as its ret does. The others return in eax, every caller overwrites edx before reading it or returns
    // (work/edx_after.py over all call sites, run 158), and their bodies leave cpu.esp at an inner call's value.
    const bool edxResult = name[0] == '_';
    const bool espSame = !edxResult || cpu.esp == esp + 4 + popped;
    cpu.esp = esp;
    bool same = espSame && cpu.eax == eax && (!edxResult || cpu.edx == edx) && cpu.fpu.count == nativeCount
             && (nativeCount == 0 || memcmp(&nativeRegs[nativeCount & 7], &cpu.fpu.regs[nativeCount & 7], 8) == 0);
    for (int k = 0; k < 2; ++k)
        if (regions[k].bytes && memcmp(mine[k], rc::host(regions[k].address), regions[k].bytes) != 0)
            same = false;
    if (!same)
        pf::logError("native %s differs: eax 0x%08x/0x%08x edx 0x%08x/0x%08x depth %u/%u (native/guest)", name,
                     unsigned(eax), unsigned(cpu.eax), unsigned(edx), unsigned(cpu.edx), unsigned(nativeCount),
                     unsigned(cpu.fpu.count));
    else if (left == 0)
        pf::logInfo("native check: %s: last of %d checks identical", name, pf::Config::getInt("native_check", 0));
    cpu.eax = eax;
    cpu.edx = edx;
    cpu.fpu.count = nativeCount;
    memcpy(cpu.fpu.regs, nativeRegs, sizeof(nativeRegs));
    for (int k = 0; k < 2; ++k)
        if (regions[k].bytes)
            memcpy(rc::host(regions[k].address), mine[k], regions[k].bytes);
}

// 0079f9c0 scenery size (cdecl; info*, position*, radius float, distance* out): the on-screen size the scenery
// renderer 0079fa60 (its only caller, 0079fb30) uses to skip an instance (<= 1) or draw its low-detail model (< 32):
// 0 when the centre is more than radius behind the view (info+0x30 forward, info+0x20 eye); else *distance = |p - eye|
// and the size is trunc(info+0x40 when distance - radius <= radius, else radius / (distance - radius) * info+0x40)
// (info+0x40: the view's pixel scale). Setting scenery_scale (default 0.5; 1 = the game's sizes) multiplies the size
// before the truncation, so small scenery drops out and the low-detail models take over earlier (as NFSUG2_VITA's
// world_min_pixels / world_lod_pixels, here through Carbon's own thresholds). AI-drive benchmark: 1.0 18.6 fps (native
// identical to the guest in 300 checks), 0.5 19.9 (603 draws vs 681), 0.35 19.5 (runs 223-225); no visible gaps.
float sceneryScale()
{
    static float s_scale = 0.0f;   // 0: not read yet (a plain static: no guard check per call)
    if (s_scale == 0.0f)
    {
        const char* text = pf::Config::getString("scenery_scale", "0.5");
        const float v = float(atof(text));
        s_scale = v > 0.0f && v <= 4.0f ? v : 1.0f;
    }
    return s_scale;
}

void sizeNative(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 info = arg(cpu, 0), pos = arg(cpu, 1), out = arg(cpu, 3);
    const double r = ldf(cpu.esp + 12);
    const double dx = ldf(pos) - ldf(info + 0x20);
    const double dy = ldf(pos + 4) - ldf(info + 0x24);
    const double dz = ldf(pos + 8) - ldf(info + 0x28);
    const double dot = (dz * ldf(info + 0x38) + dy * ldf(info + 0x34)) + dx * ldf(info + 0x30);
    if (-r > dot)
    {
        cpu.edx_eax = 0;
        return;
    }
    const double dist = std::sqrt((dx * dx + dz * dz) + dy * dy);
    rc::stf32(out, float(dist));
    const float t = float(dist - r);
    const double scale = ldf(info + 0x40);
    double size = double(t) > r ? r / double(t) * scale : scale;
    const float baseScale = sceneryScale();
    if (baseScale != 1.0f)
    {
        // Radius-aware scaling: keep large structures (skyscrapers, cranes, bridges: r >= scenery_big_radius) at
        // full draw distance (1.0), while culling small distant street props (r <= scenery_small_radius) at baseScale.
        static pf::LazyFloat s_bigRadius_setting;
        static pf::LazyFloat s_smallRadius_setting;
        const float s_bigRadius = s_bigRadius_setting.get("scenery_big_radius", 14.0f, 0.0f, 1000.0f);
        const float s_smallRadius = s_smallRadius_setting.get("scenery_small_radius", 6.0f, 0.0f, 1000.0f);
        float extra = baseScale;
        if (s_bigRadius > s_smallRadius && r > double(s_smallRadius))
        {
            if (r >= double(s_bigRadius))
                extra = 1.0f;
            else
            {
                const float blend = float((r - double(s_smallRadius)) / double(s_bigRadius - s_smallRadius));
                extra = baseScale + (1.0f - baseScale) * blend;
            }
        }
        size *= extra;
    }
    cpu.edx_eax = x86::reg64(x86::truncInteger64(size));
}

void sizeNativeFast(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 info = arg(cpu, 0), pos = arg(cpu, 1), out = arg(cpu, 3);
    const float r = rc::ldf32(cpu.esp + 12u);
    const float* p = reinterpret_cast<const float*>(rc::host(pos));
    const float* eye = reinterpret_cast<const float*>(rc::host(info + 0x20u));
    const float* fwd = reinterpret_cast<const float*>(rc::host(info + 0x30u));
    const float dx = p[0] - eye[0];
    const float dy = p[1] - eye[1];
    const float dz = p[2] - eye[2];
    const float dot = dz * fwd[2] + dy * fwd[1] + dx * fwd[0];
    if (-r > dot)
    {
        cpu.edx_eax = 0;
        return;
    }
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    rc::stf32(out, dist);
    const float t = dist - r;
    const float scale = rc::ldf32(info + 0x40u);
    float size = (t > r) ? (r / t * scale) : scale;
    const float baseScale = sceneryScale();
    if (baseScale != 1.0f)
    {
        static pf::LazyFloat s_bigRadius_setting;
        static pf::LazyFloat s_smallRadius_setting;
        const float s_bigRadius = s_bigRadius_setting.get("scenery_big_radius", 14.0f, 0.0f, 1000.0f);
        const float s_smallRadius = s_smallRadius_setting.get("scenery_small_radius", 6.0f, 0.0f, 1000.0f);
        float extra = baseScale;
        if (s_bigRadius > s_smallRadius && r > s_smallRadius)
        {
            if (r >= s_bigRadius)
                extra = 1.0f;
            else
                extra = baseScale + (1.0f - baseScale) * ((r - s_smallRadius) / (s_bigRadius - s_smallRadius));
        }
        size *= extra;
    }
    cpu.edx_eax = x86::reg64(int64_t(size));
}

void ftolNative(win32::WinApplication*, x86::CPU& cpu)
{
    cpu.edx_eax = x86::reg64(x86::truncInteger64(cpu.fpu.pop()));
}

// Box (min, max as host floats, updated in place) by the guest matrix at m.
void transformBox(reg32 m, float* lo, float* hi)
{
    double minX = ldf(m + 0x30), minY = ldf(m + 0x34), minZ = ldf(m + 0x38);
    double maxX = minX, maxY = minY, maxZ = minZ;
    for (int i = 0; i < 3; ++i)
    {
        const reg32 row = m + 16 * i;
        const double l = lo[i], h = hi[i];
        double* mins[3] = { &minX, &minY, &minZ };
        double* maxs[3] = { &maxX, &maxY, &maxZ };
        for (int j = 0; j < 3; ++j)
        {
            const double e = ldf(row + 4 * j);
            const double a = l * e;
            const double b = double(float(h * e));
            if (a < b)
            {
                *mins[j] += a;
                *maxs[j] += b;
            }
            else
            {
                *mins[j] += b;
                *maxs[j] += a;
            }
        }
    }
    lo[0] = float(minX); lo[1] = float(minY); lo[2] = float(minZ);
    hi[0] = float(maxX); hi[1] = float(maxY); hi[2] = float(maxZ);
}

void transformNative(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 m = arg(cpu, 0), lo = arg(cpu, 1), hi = arg(cpu, 2);
    float l[3], h[3];
    memcpy(l, rc::host(lo), 12);
    memcpy(h, rc::host(hi), 12);
    transformBox(m, l, h);
    memcpy(rc::host(lo), l, 12);
    memcpy(rc::host(hi), h, 12);
}

void frustumNative(win32::WinApplication*, x86::CPU& cpu)
{
    float lo[3], hi[3];
    memcpy(lo, rc::host(arg(cpu, 0)), 12);
    memcpy(hi, rc::host(arg(cpu, 1)), 12);
    if (const reg32 m = arg(cpu, 2))
        transformBox(m, lo, hi);
    const double half = ldf(0x009c2888), zero = ldf(0x009c248c);
    float c[3], e[3];
    for (int k = 0; k < 3; ++k)
        c[k] = float((double(hi[k]) + double(lo[k])) * half);
    for (int k = 0; k < 3; ++k)
        e[k] = float(double(hi[k]) - double(c[k]));
    reg32 plane = rc::ld32(cpu.ecx) + 0x140;
    bool crossing = false;
    for (int k = 0; k < 6; ++k, plane += 16)
    {
        const double nx = ldf(plane), ny = ldf(plane + 4), nz = ldf(plane + 8), w = ldf(plane + 12);
        const double r = (std::fabs(ny) * double(e[1]) + std::fabs(nz) * double(e[2])) + std::fabs(nx) * double(e[0]);
        const double d = ((double(c[1]) * ny + double(c[2]) * nz) + double(c[0]) * nx) + w;
        if (d + r < zero)
        {
            cpu.eax = 0;
            return;
        }
        if (d - r < zero)
            crossing = true;
    }
    cpu.eax = crossing ? 1 : 2;
}

// Fast single-precision Arvo box transform (used when native_check == 0; eliminates 64-bit double & pointer-array loop).
void transformBoxFast(reg32 m, float* lo, float* hi)
{
    const float* mm = reinterpret_cast<const float*>(rc::host(m));
    float minX = mm[12], minY = mm[13], minZ = mm[14];
    float maxX = minX, maxY = minY, maxZ = minZ;
    for (int i = 0; i < 3; ++i)
    {
        const float* row = mm + 4 * i;
        const float l = lo[i], h = hi[i];
        const float a0 = l * row[0], b0 = h * row[0];
        if (a0 < b0) { minX += a0; maxX += b0; } else { minX += b0; maxX += a0; }
        const float a1 = l * row[1], b1 = h * row[1];
        if (a1 < b1) { minY += a1; maxY += b1; } else { minY += b1; maxY += a1; }
        const float a2 = l * row[2], b2 = h * row[2];
        if (a2 < b2) { minZ += a2; maxZ += b2; } else { minZ += b2; maxZ += a2; }
    }
    lo[0] = minX; lo[1] = minY; lo[2] = minZ;
    hi[0] = maxX; hi[1] = maxY; hi[2] = maxZ;
}

void transformNativeFast(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 m = arg(cpu, 0), lo = arg(cpu, 1), hi = arg(cpu, 2);
    float l[3], h[3];
    memcpy(l, rc::host(lo), 12);
    memcpy(h, rc::host(hi), 12);
    transformBoxFast(m, l, h);
    memcpy(rc::host(lo), l, 12);
    memcpy(rc::host(hi), h, 12);
}

void frustumNativeFast(win32::WinApplication*, x86::CPU& cpu)
{
    float lo[3], hi[3];
    memcpy(lo, rc::host(arg(cpu, 0)), 12);
    memcpy(hi, rc::host(arg(cpu, 1)), 12);
    if (const reg32 m = arg(cpu, 2))
        transformBoxFast(m, lo, hi);
    const float cx = 0.5f * (hi[0] + lo[0]);
    const float cy = 0.5f * (hi[1] + lo[1]);
    const float cz = 0.5f * (hi[2] + lo[2]);
    const float ex = hi[0] - cx;
    const float ey = hi[1] - cy;
    const float ez = hi[2] - cz;
    const float* p = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.ecx) + 0x140u));
    bool crossing = false;
    for (int k = 0; k < 6; ++k, p += 4)
    {
        const float nx = p[0], ny = p[1], nz = p[2], w = p[3];
        const float r = std::fabs(ny) * ey + std::fabs(nz) * ez + std::fabs(nx) * ex;
        const float d = cy * ny + cz * nz + cx * nx + w;
        if (d + r < 0.0f)
        {
            cpu.eax = 0;
            return;
        }
        if (d - r < 0.0f)
            crossing = true;
    }
    cpu.eax = crossing ? 1 : 2;
}

void overlapNative(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 p = arg(cpu, 0), e = arg(cpu, 1), q = arg(cpu, 2);
    const double r = double(rc::ldf32(cpu.esp + 16));
    const bool apart = ldf(p) - r > ldf(q) || r + ldf(e) < ldf(q) || ldf(p + 4) - r > ldf(q + 4)
                    || r + ldf(e + 4) < ldf(q + 4);
    cpu.eax = apart ? 0 : 1;
}

}

namespace native
{

void sub_87eac0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_87eac0_guest(app, cpu);
    static int checks = -1;
    if (checksLeft(checks) > 0)
        checked(app, cpu, checks, 0, "_ftol2 0x87eac0", ftolNative, sub_87eac0_guest);
    else
        ftolNative(app, cpu);
    popReturn(cpu, 0);
}

void sub_70f0b0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_70f0b0_guest(app, cpu);
    static int checks = -1;
    if (checksLeft(checks) > 0)
    {
        Region lo, hi;
        lo.address = arg(cpu, 1);
        hi.address = arg(cpu, 2);
        lo.bytes = hi.bytes = 12;
        checked(app, cpu, checks, 0, "box transform 0x70f0b0", transformNative, sub_70f0b0_guest, lo, hi);
    }
    else
        transformNativeFast(app, cpu);
    popReturn(cpu, 0);
}

void sub_71b630(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_71b630_guest(app, cpu);
    static int checks = -1;
    if (checksLeft(checks) > 0)
        checked(app, cpu, checks, 12, "frustum test 0x71b630", frustumNative, sub_71b630_guest);
    else
        frustumNativeFast(app, cpu);
    popReturn(cpu, 12);     // ret 0xc
}

void sub_79f9c0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_79f9c0_guest(app, cpu);
    static int checks = -1;
    if (checksLeft(checks) > 0 && sceneryScale() == 1.0f)
    {
        Region distance;
        distance.address = arg(cpu, 3);
        distance.bytes = 4;
        checked(app, cpu, checks, 0, "scenery size 0x79f9c0", sizeNative, sub_79f9c0_guest, distance);
    }
    else
        sizeNativeFast(app, cpu);
    popReturn(cpu, 0);
}

void sub_46fcc0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (nativeOff())
        return sub_46fcc0_guest(app, cpu);
    static int checks = -1;
    if (checksLeft(checks) > 0)
        checked(app, cpu, checks, 0, "overlap test 0x46fcc0", overlapNative, sub_46fcc0_guest);
    else
        overlapNative(app, cpu);
    popReturn(cpu, 0);
}

// 0079a910 is called exclusively from 0079fa60 (0079fbbe) right after model LOD selection into [esp_79fa60 + 0x14]
// and right before 0079fbd5 drops any instance whose chosen model is 0. With g_WorldLodLevel < 2, Carbon picks the
// low-detail slot [ebx + 0x30] for everything; cranes, towers and upper-skyscraper structures have [ebx + 0x30] == 0
// and disappear. Setting crane_fallback (default on) falls back to [ebx + 0x28] ONLY when [ebx + 0x30] is null and the
// object is visible in the main view, either as a crane (size >= 18 and bounding radius [info + 0x38] >=
// crane_fallback_min_radius, default 8.0 m) or as an object with no low LOD at all (size >= missing_lod_min_size, which
// may be below 18 px: gates, barriers and pursuit breakers would otherwise pop in at ~20 m).
void sub_79a910(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_craneFallback_setting;
    static pf::LazyFloat s_minRadius_setting;
    static pf::LazyInt s_missingLodMinSize_setting;
    const float s_minRadius = s_minRadius_setting.get("crane_fallback_min_radius", 8.0f, 0.0f, 1000.0f);
    const int32_t missingLodMinSize = int32_t(s_missingLodMinSize_setting.get("missing_lod_min_size", 24));
    if (s_craneFallback_setting.get("crane_fallback", true) && rc::ld32(0x00a65370u) < 2 && rc::ld32(0x00ab0b98u) == 0)
    {
        const reg32 chosen = rc::ld32(cpu.esp + 0x1cu);
        const int32_t size = int32_t(rc::ld32(cpu.esp + 0x20u));
        const bool craneSized = size >= 18;
        if (chosen == 0 && (craneSized || (missingLodMinSize >= 0 && size >= missingLodMinSize)))
        {
            const reg32 info = rc::ld32(cpu.esp + 4u);
            if (info && rc::ld32(info + 0x30u) == 0)
            {
                const float rawRadius = rc::ldf32(info + 0x38u);
                if ((craneSized && rawRadius >= s_minRadius)
                    || (missingLodMinSize >= 0 && size >= missingLodMinSize))
                {
                    const reg32 highLod = rc::ld32(info + 0x28u);
                    if (highLod)
                        rc::st32(cpu.esp + 0x1cu, highLod);
                }
            }
        }
    }
    sub_79a910_guest(app, cpu);
}

// 00406790 IInput::SetControlGas (thiscall, ret 4): writes gas float to [this + 0xc0].
// Setting digital_gas (default on): for the human player's InputPlayer (vtable 0x009c50d8; AI controllers use other
// vtables and keep smooth analog throttle), snap accelerator strictly to 0.0f or 1.0f with no intermediate pedal
// intervals, and honour the bound port-0 gas button directly while driving so holding Cross across countdown/start
// immediately gives 1.0f even if ActionQueue missed the edge.
void sub_406790(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_digitalGas_setting;
    if (s_digitalGas_setting.get("digital_gas", true) && cpu.ecx && rc::ld32(cpu.ecx) == 0x009c50d8u)
    {
        const float raw = rc::ldf32(cpu.esp + 4u);
        bool btnHeld = false;
        if (s_drivingActive)
        {
            const reg32 gasRow = rc::ld32(0x00a98704u);
            if (gasRow)
            {
                const reg32 at = gasRow + 2u * 12u; // port 0 primary binding for row 0 (GAME_ACTION_GAS)
                if (rc::ld32(at) == 2u && rc::ld32(at + 4u) == 0u)
                {
                    const reg32 ctrl = rc::ld32(at + 8u);
                    const reg32 joy = rc::ld32(0x00a986d0u);
                    if (joy && ctrl < 32u)
                        btnHeld = rc::ld32(joy + 0x240u + ctrl * 4u) != 0;
                }
            }
        }
        const float snapped = (raw > 0.01f || btnHeld) ? 1.0f : 0.0f;
        static int s_gasLogs = 0;
        if (s_gasLogs < 8 && s_drivingActive
            && ((raw > 0.01f && raw < 0.99f) || (btnHeld && raw <= 0.01f) || (s_gasLogs == 0 && btnHeld)))
        {
            ++s_gasLogs;
            pf::logInfo("input: player gas raw=%.4f btnHeld=%d -> snapped=%.1f (driving=%d)",
                        double(raw), btnHeld ? 1 : 0, double(snapped), s_drivingActive ? 1 : 0);
        }
        rc::stf32(cpu.esp + 4u, snapped);
    }
    sub_406790_guest(app, cpu);
}

// 006fa390 SuspensionRacer::DoWheelForces (thiscall, ret 4): explicit-Euler suspension + swaybar force solver.
// At sim_hz < 60 (e.g. 30 Hz, dT = 1/30 s), lightweight stiff-suspension cars (notably the Koenigsegg CCX, Zonda,
// and upgraded M3 GTR) exceed the explicit-Euler stability limit c*dT/m_roll > 2 and k_roll*dT^2/m_roll > 1. Their
// vertical wheel load slams to 0 N on alternating ticks, losing rear tire traction and hopping wheels off the ground
// (which also blocks AutoShift 006ffbd0). Setting sim_stabilize (default on) applies implicit-Euler effective damping
// c_eff = c / (1 + c*(dT - 1/60)/m_eff) and clamps roll swaybar stiffness when k_roll*dT^2/m_eff > 1, leaving spring
// stiffness (ride height / sag) untouched and unconditionally restoring the shared VLT chassis struct afterwards.
void sub_6fa390(win32::WinApplication* app, x86::CPU& cpu)
{
    static pf::LazyBool s_simStabilize;
    const reg32 susp = cpu.ecx;
    const reg32 state = rc::ld32(cpu.esp + 4u);
    const bool validArgs = susp && state && win32::MemMap::isGuestRange(susp, 0xe4u)
                        && win32::MemMap::isGuestRange(state, 0xd0u);

    reg32 ch = 0;
    float origSeF = 0.0f, origSeR = 0.0f, origScF = 0.0f, origScR = 0.0f, origSwF = 0.0f, origSwR = 0.0f;
    float stabScF = 0.0f, stabScR = 0.0f, stabSwF = 0.0f, stabSwR = 0.0f;
    float dT = 0.0f, mass = 0.0f;
    bool patched = false;

    if (validArgs && s_simStabilize.get("sim_stabilize", true))
    {
        dT = rc::ldf32(state + 0xc0u);
        mass = rc::ldf32(state + 0xacu);
        ch = rc::ld32(susp + 0xb0u);
        if (dT > 0.02f && mass > 100.0f && mass < 10000.0f && ch && win32::MemMap::isGuestRange(ch, 0x50u))
        {
            origSeF = rc::ldf32(ch + 0x20u);
            origSeR = rc::ldf32(ch + 0x24u);
            origScF = rc::ldf32(ch + 0x28u);
            origScR = rc::ldf32(ch + 0x2cu);
            const float ksF = rc::ldf32(ch + 0x38u);
            const float ksR = rc::ldf32(ch + 0x3cu);
            origSwF = rc::ldf32(ch + 0x48u);
            origSwR = rc::ldf32(ch + 0x4cu);

            constexpr float kLbInToNm = 175.126835f;
            const float extraDt = dT - (1.0f / 60.0f);
            const float mEff = mass * 0.12f;
            const auto damp = [extraDt, mEff](float c) -> float
            {
                return c > 0.0f ? c / (1.0f + (c * kLbInToNm * extraDt) / mEff) : c;
            };
            const auto sway = [dT, mEff](float ks, float sw) -> float
            {
                const float kRoll = (ks + 2.0f * sw) * kLbInToNm;
                const float rollNum = (kRoll * dT * dT) / mEff;
                return rollNum > 1.0f ? (sw / rollNum) : sw;
            };

            const float stabSeF = damp(origSeF);
            const float stabSeR = damp(origSeR);
            stabScF = damp(origScF);
            stabScR = damp(origScR);
            stabSwF = sway(ksF, origSwF);
            stabSwR = sway(ksR, origSwR);

            rc::stf32(ch + 0x20u, stabSeF);
            rc::stf32(ch + 0x24u, stabSeR);
            rc::stf32(ch + 0x28u, stabScF);
            rc::stf32(ch + 0x2cu, stabScR);
            rc::stf32(ch + 0x48u, stabSwF);
            rc::stf32(ch + 0x4cu, stabSwR);
            patched = true;
        }
    }

    sub_6fa390_guest(app, cpu);

    if (patched)
    {
        rc::stf32(ch + 0x20u, origSeF);
        rc::stf32(ch + 0x24u, origSeR);
        rc::stf32(ch + 0x28u, origScF);
        rc::stf32(ch + 0x2cu, origScR);
        rc::stf32(ch + 0x48u, origSwF);
        rc::stf32(ch + 0x4cu, origSwR);
    }

    if (validArgs && !cpu.terminate)
    {
        const reg32 inp = rc::ld32(susp + 0x54u);
        const bool isPlayer = inp && win32::MemMap::isGuestRange(inp, 4u) && rc::ld32(inp) == 0x009c50d8u;
        if (isPlayer)
        {
            if (patched)
            {
                static reg32 s_lastCh = 0;
                static float s_lastMass = 0.0f;
                if (ch != s_lastCh || std::fabs(mass - s_lastMass) > 1.0f)
                {
                    s_lastCh = ch;
                    s_lastMass = mass;
                    pf::logInfo("susp_30hz: player mass=%.0f kg dT=%.4f shockF=%.1f->%.1f shockR=%.1f->%.1f sway=%.1f/%.1f->%.1f/%.1f",
                                double(mass), double(dT), double(origScF), double(stabScF), double(origScR), double(stabScR),
                                double(origSwF), double(origSwR), double(stabSwF), double(stabSwR));
                }
            }
            static int s_driveLogs = 0;
            static int s_driveTick = 0;
            if (s_drivingActive && s_driveLogs < 6)
            {
                const float gas = rc::ldf32(state + 0x4cu);
                const float speed = rc::ldf32(state + 0xbcu);
                if (gas > 0.5f && speed > 1.0f)
                {
                    if ((s_driveTick % 45) == 0)
                    {
                        ++s_driveLogs;
                        const uint32_t gear = rc::ld32(state + 0xccu) & 0xffffu;
                        const uint32_t onGnd = rc::ld32(susp + 0xe0u);
                        const float carMass = rc::ldf32(state + 0xacu);
                        pf::logInfo("drive: v=%.0f km/h g=%u gas=%.2f onGnd=%u mass=%.0f",
                                    double(speed * 3.6f), unsigned(gear), double(gas), unsigned(onGnd), double(carMass));
                    }
                    ++s_driveTick;
                }
            }
        }
    }
}

void sub_471050(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 addr = rc::ld32(cpu.esp + 4u);
    const uint8_t* p = rc::host(addr);
    uint32_t h = 0xffffffffu;
    for (uint8_t c = *p; c != 0; c = *++p)
        h = h * 33u + c;
    cpu.eax = h;
    cpu.esp += 4u;
}

namespace
{

inline void matMulNeon(float* out, const float* a, const float* b)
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
    float t[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            t[i * 4 + j] = a[i * 4 + 0] * b[0 + j] + a[i * 4 + 1] * b[4 + j]
                         + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(out, t, sizeof(t));
#endif
}

inline void matTransposeNeon(float* out, const float* m)
{
#ifdef __ARM_NEON
    const float32x4_t r0 = vld1q_f32(m + 0);
    const float32x4_t r1 = vld1q_f32(m + 4);
    const float32x4_t r2 = vld1q_f32(m + 8);
    const float32x4_t r3 = vld1q_f32(m + 12);
    const float32x4x2_t t0 = vtrnq_f32(r0, r1);
    const float32x4x2_t t1 = vtrnq_f32(r2, r3);
    vst1q_f32(out + 0,  vcombine_f32(vget_low_f32(t0.val[0]),  vget_low_f32(t1.val[0])));
    vst1q_f32(out + 4,  vcombine_f32(vget_low_f32(t0.val[1]),  vget_low_f32(t1.val[1])));
    vst1q_f32(out + 8,  vcombine_f32(vget_high_f32(t0.val[0]), vget_high_f32(t1.val[0])));
    vst1q_f32(out + 12, vcombine_f32(vget_high_f32(t0.val[1]), vget_high_f32(t1.val[1])));
#else
    float t[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            t[i * 4 + j] = m[j * 4 + i];
    memcpy(out, t, sizeof(t));
#endif
}

inline void vec4TransformNeon(float* out, const float* v, const float* m)
{
#ifdef __ARM_NEON
    const float32x4_t vv = vld1q_f32(v);
    float32x4_t r = vmulq_lane_f32(vld1q_f32(m + 0), vget_low_f32(vv), 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 4), vget_low_f32(vv), 1);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 8), vget_high_f32(vv), 0);
    r = vmlaq_lane_f32(r, vld1q_f32(m + 12), vget_high_f32(vv), 1);
    vst1q_f32(out, r);
#else
    const float x = v[0], y = v[1], z = v[2], w = v[3];
    out[0] = x * m[0] + y * m[4] + z * m[8]  + w * m[12];
    out[1] = x * m[1] + y * m[5] + z * m[9]  + w * m[13];
    out[2] = x * m[2] + y * m[6] + z * m[10] + w * m[14];
    out[3] = x * m[3] + y * m[7] + z * m[11] + w * m[15];
#endif
}

}

// 0x0070e040: cdecl out = a * b (skips guest re-push + sub_86b296 + dynamic_call + Packer::stdcall).
void sub_70e040(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 a   = rc::ld32(cpu.esp + 8u);
    const reg32 b   = rc::ld32(cpu.esp + 12u);
    matMulNeon(reinterpret_cast<float*>(rc::host(out)),
               reinterpret_cast<const float*>(rc::host(a)),
               reinterpret_cast<const float*>(rc::host(b)));
    cpu.eax = out;
    cpu.esp += 4u;
}

// 0x0070e060: cdecl out = v * m (NOTE: arg order is [esp+4]=out, [esp+8]=m, [esp+12]=v!).
void sub_70e060(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 m   = rc::ld32(cpu.esp + 8u);
    const reg32 v   = rc::ld32(cpu.esp + 12u);
    vec4TransformNeon(reinterpret_cast<float*>(rc::host(out)),
                      reinterpret_cast<const float*>(rc::host(v)),
                      reinterpret_cast<const float*>(rc::host(m)));
    cpu.eax = out;
    cpu.esp += 4u;
}

// 0x0070e880: cdecl 3x3 transpose of in -> out with col 3 and row 3 zeroed.
void sub_70e880(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 in  = rc::ld32(cpu.esp + 8u);
    const float* s = reinterpret_cast<const float*>(rc::host(in));
    float* d = reinterpret_cast<float*>(rc::host(out));
    const float r00 = s[0], r01 = s[1], r02 = s[2];
    const float r10 = s[4], r11 = s[5], r12 = s[6];
    const float r20 = s[8], r21 = s[9], r22 = s[10];
    d[0] = r00; d[1] = r10; d[2]  = r20; d[3]  = 0.0f;
    d[4] = r01; d[5] = r11; d[6]  = r21; d[7]  = 0.0f;
    d[8] = r02; d[9] = r12; d[10] = r22; d[11] = 0.0f;
    d[12] = 0.0f; d[13] = 0.0f; d[14] = 0.0f; d[15] = 0.0f;
    cpu.eax = out;
    cpu.esp += 4u;
}

// 0x0086b290: stdcall D3DXMatrixTranspose(out, m) import thunk (ret 8 -> esp += 12).
void sub_86b290(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 m   = rc::ld32(cpu.esp + 8u);
    matTransposeNeon(reinterpret_cast<float*>(rc::host(out)),
                     reinterpret_cast<const float*>(rc::host(m)));
    cpu.eax = out;
    cpu.esp += 12u;
}

// 0x0086b296: stdcall D3DXMatrixMultiply(out, a, b) import thunk (ret 12 -> esp += 16).
void sub_86b296(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 a   = rc::ld32(cpu.esp + 8u);
    const reg32 b   = rc::ld32(cpu.esp + 12u);
    matMulNeon(reinterpret_cast<float*>(rc::host(out)),
               reinterpret_cast<const float*>(rc::host(a)),
               reinterpret_cast<const float*>(rc::host(b)));
    cpu.eax = out;
    cpu.esp += 16u;
}

// 0x0086b29c: stdcall D3DXVec4Transform(out, v, m) import thunk (ret 12 -> esp += 16).
void sub_86b29c(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4u);
    const reg32 v   = rc::ld32(cpu.esp + 8u);
    const reg32 m   = rc::ld32(cpu.esp + 12u);
    vec4TransformNeon(reinterpret_cast<float*>(rc::host(out)),
                      reinterpret_cast<const float*>(rc::host(v)),
                      reinterpret_cast<const float*>(rc::host(m)));
    cpu.eax = out;
    cpu.esp += 16u;
}

// ============================================================================
// Wave 2 Max-FPS Native Kernels (profiled from slow pursuit frames on Vita)
// ============================================================================

// 0x0069c5d0: cdecl JDLZDecompress(src, dst) -> decompressed bytes (or 0 on bad header).
// Profiled at 0.889 ms/frame (18x jump in slow pursuit streaming frames).
void sub_69c5d0(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 srcAddr = rc::ld32(cpu.esp + 4u);
    const reg32 dstAddr = rc::ld32(cpu.esp + 8u);
    const uint8_t* const src = reinterpret_cast<const uint8_t*>(rc::host(srcAddr));
    uint32_t magic;
    memcpy(&magic, src, 4);
    if (__builtin_expect(magic != 0x5a4c444au || src[4] != 2u, 0))
    {
        cpu.eax = 0;
        cpu.esp += 4u;
        return;
    }
    uint32_t outLen, inLen;
    memcpy(&outLen, src + 8, 4);
    memcpy(&inLen, src + 12, 4);
    uint8_t* out = reinterpret_cast<uint8_t*>(rc::host(dstAddr));
    uint8_t* const outEnd = out + outLen;
    uint32_t inRem = inLen - 0x12u;
    const uint8_t* p = src + 18;
    uint16_t flags1 = uint16_t(src[16]) | 0x100u;
    uint16_t flags2 = uint16_t(src[17]) | 0x100u;
    while (inRem != 0 && inRem <= 0x10000000u)
    {
        if (flags1 & 1u)
        {
            const uint32_t b0 = p[0];
            const uint32_t b1 = p[1];
            uint32_t dist, len;
            if (flags2 & 1u)
            {
                len = (((b0 & 0xf0u) << 4) | b1) + 3u;
                dist = (b0 & 0x0fu) + 1u;
            }
            else
            {
                dist = (((b0 & 0xe0u) << 3) | b1) + 0x11u;
                len = (b0 & 0x1fu) + 3u;
            }
            const uint8_t* ref = out - dist;
            if (dist >= len)
            {
                memcpy(out, ref, len);
            }
            else
            {
                for (uint32_t i = 0; i < len; ++i)
                    out[i] = ref[i];
            }
            out += len;
            p += 2;
            inRem -= 2u;
            flags2 >>= 1;
        }
        else
        {
            if (out < outEnd)
                *out++ = *p++;
            --inRem;
        }
        flags1 >>= 1;
        if (flags1 == 1u)
        {
            flags1 = uint16_t(*p++) | 0x100u;
            --inRem;
        }
        if (flags2 == 1u)
        {
            flags2 = uint16_t(*p++) | 0x100u;
            --inRem;
        }
    }
    cpu.eax = outLen;
    cpu.esp += 4u;
}

// Helper for 0x00558360: bBinarySearch(key, arr, count, keyOff, stride) -> first matching element or 0.
static reg32 binarySearchCore(uint32_t key, reg32 arr, int32_t count, uint32_t keyOff, uint32_t stride)
{
    if (!arr || count <= 0 || keyOff + 4u > stride)
        return 0;
    const uint8_t* const base = reinterpret_cast<const uint8_t*>(rc::host(arr));
    int32_t lo = 0, hi = count - 1;
    while (lo <= hi)
    {
        const int32_t mid = (lo + hi) >> 1;
        uint32_t val;
        memcpy(&val, base + uint32_t(mid) * stride + keyOff, 4);
        if (key < val)
            hi = mid - 1;
        else if (key > val)
            lo = mid + 1;
        else
        {
            int32_t first = mid;
            while (first > 0)
            {
                uint32_t prev;
                memcpy(&prev, base + uint32_t(first - 1) * stride + keyOff, 4);
                if (prev != key)
                    break;
                --first;
            }
            return arr + uint32_t(first) * stride;
        }
    }
    return 0;
}

void sub_558360(win32::WinApplication*, x86::CPU& cpu)
{
    const uint32_t key    = rc::ld32(cpu.esp + 4u);
    const reg32    arr    = rc::ld32(cpu.esp + 8u);
    const int32_t  count  = int32_t(rc::ld32(cpu.esp + 12u));
    const uint32_t keyOff = rc::ld32(cpu.esp + 16u);
    const uint32_t stride = rc::ld32(cpu.esp + 20u);
    cpu.eax = binarySearchCore(key, arr, count, keyOff, stride);
    cpu.esp += 4u;
}

// Helper for 0x0055c830: GetTextureInfo(key, packOrNull) -> TextureInfo* or 0.
static reg32 textureLookupCore(uint32_t key, reg32 pack)
{
    if (rc::ld8(0x00a901acu + (key & 0x1fffu)) == 0)
        return 0;
    if (pack)
    {
        const reg32 found = binarySearchCore(key, rc::ld32(pack + 0x74u), int32_t(rc::ld32(pack + 0xcu)), 0u, 8u);
        return found ? rc::ld32(found + 4u) : 0u;
    }
    reg32 node = rc::ld32(0x00a9017cu);
    while (node != 0x00a9017cu)
    {
        if (node)
        {
            const reg32 found = binarySearchCore(key, rc::ld32(node + 0x74u), int32_t(rc::ld32(node + 0xcu)), 0u, 8u);
            if (found)
            {
                const reg32 tex = rc::ld32(found + 4u);
                if (tex)
                {
                    if (rc::ld32(0x00a9017cu) != node)
                    {
                        const reg32 nxt = rc::ld32(node);
                        const reg32 prv = rc::ld32(node + 4u);
                        rc::st32(prv, nxt);
                        rc::st32(nxt + 4u, prv);
                        const reg32 head = rc::ld32(0x00a9017cu);
                        rc::st32(0x00a9017cu, node);
                        rc::st32(head + 4u, node);
                        rc::st32(node + 4u, 0x00a9017cu);
                        rc::st32(node, head);
                    }
                    return tex;
                }
            }
        }
        node = rc::ld32(node);
    }
    return 0;
}

void sub_55c830(win32::WinApplication*, x86::CPU& cpu)
{
    const uint32_t key  = rc::ld32(cpu.esp + 4u);
    const reg32    pack = rc::ld32(cpu.esp + 8u);
    cpu.eax = textureLookupCore(key, pack);
    cpu.esp += 4u;
}

// 0x0055dc20: cdecl FixupTextureLinks(packOrNull).
// Profiled at 1.375 ms/frame (38x jump in slow pursuit streaming frames).
void sub_55dc20(win32::WinApplication*, x86::CPU& cpu)
{
    if (rc::ld32(0x00a995e8u) != 0)
    {
        reg32 node = rc::ld32(0x00a90130u);
        while (node != 0x00a90130u)
        {
            const reg32 nxt = rc::ld32(node);
            const reg32 prv = rc::ld32(node + 4u);
            rc::st32(prv, nxt);
            rc::st32(nxt + 4u, prv);
            const reg32 tex = rc::ld32(node + 0xcu);
            const reg32 tail = rc::ld32(tex + 0x8cu);
            const reg32 head = tex + 0x88u;
            rc::st32(tail, node);
            rc::st32(head + 4u, node);
            rc::st32(node + 4u, tail);
            rc::st32(node, head);
            node = rc::ld32(0x00a90130u);
        }
        cpu.esp += 4u;
        return;
    }
    const reg32 pack = rc::ld32(cpu.esp + 4u);
    reg32 node = rc::ld32(0x00a901a0u);
    while (node != 0x00a901a0u)
    {
        const reg32 nextNode = rc::ld32(node);
        const uint32_t key = rc::ld32(node + 8u);
        if (key != 0)
        {
            const reg32 tex = textureLookupCore(key, pack);
            if (rc::ld32(node + 8u) != 0 && tex != rc::ld32(node + 0xcu))
            {
                const reg32 nxt = rc::ld32(node);
                const reg32 prv = rc::ld32(node + 4u);
                rc::st32(prv, nxt);
                rc::st32(nxt + 4u, prv);
                if (tex != 0)
                {
                    const reg32 tail = rc::ld32(tex + 0x8cu);
                    const reg32 head = tex + 0x88u;
                    rc::st32(tail, node);
                    rc::st32(head + 4u, node);
                    rc::st32(node + 4u, tail);
                    rc::st32(node, head);
                }
                else
                {
                    const reg32 tail = rc::ld32(0x00a901a4u);
                    rc::st32(tail, node);
                    rc::st32(0x00a901a4u, node);
                    rc::st32(node + 4u, tail);
                    rc::st32(node, 0x00a901a0u);
                }
                rc::st32(node + 0xcu, tex);
            }
        }
        node = nextNode;
    }
    rc::st32(0x00a8ff88u, rc::ld32(0x00a8ff88u) + 1u);
    cpu.esp += 4u;
}

// 0x004702d0: cdecl 2D point-to-segment distance (pt, a, b) -> float on x87 FPU stack.
static inline float distPointToSeg2D(float px, float py, float ax, float ay, float bx, float by)
{
    const float dx = px - ax;
    const float dy = py - ay;
    const float sx = bx - ax;
    const float sy = by - ay;
    const float segLen = std::sqrt(sx * sx + sy * sy);
    float nx, ny;
    if (segLen != 0.0f)
    {
        const float inv = 1.0f / segLen;
        nx = sx * inv;
        ny = sy * inv;
    }
    else
    {
        nx = 1.0f;
        ny = 0.0f;
    }
    const float proj = dx * nx + dy * ny;
    const float perp = dy * nx - dx * ny;
    if (proj < 0.0f)
        return std::sqrt(proj * proj + perp * perp);
    if (proj > segLen)
    {
        const float ex = proj - segLen;
        return std::sqrt(ex * ex + perp * perp);
    }
    return std::fabs(perp);
}

void sub_4702d0(win32::WinApplication*, x86::CPU& cpu)
{
    const float* pt = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    const float* a  = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 8u)));
    const float* b  = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 12u)));
    cpu.fpu.push(double(distPointToSeg2D(pt[0], pt[1], a[0], a[1], b[0], b[1])));
    cpu.esp += 4u;
}

// 0x0079b620: custom regcall (eax=pt2d*, ecx=nVerts, [esp+4]=poly float[nVerts*2]) -> al (0/1).
static inline bool pointInPoly2D(float px, float py, int32_t nVerts, const float* poly)
{
    bool inside = false;
    int32_t j = nVerts - 1;
    for (int32_t i = 0; i < nVerts; j = i++)
    {
        const float yi = poly[i * 2 + 1];
        const float yj = poly[j * 2 + 1];
        if ((yi <= py && py < yj) || (yj <= py && py < yi))
        {
            const float xi = poly[i * 2];
            const float xj = poly[j * 2];
            const float xCross = (py - yi) * (xj - xi) / (yj - yi) + xi;
            if (xCross > px)
                inside = !inside;
        }
    }
    return inside;
}

void sub_79b620(win32::WinApplication*, x86::CPU& cpu)
{
    const float* pt = reinterpret_cast<const float*>(rc::host(cpu.eax));
    const int32_t nVerts = int32_t(cpu.ecx);
    const float* poly = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    const bool inside = (nVerts > 0) ? pointInPoly2D(pt[0], pt[1], nVerts, poly) : false;
    cpu.eax = (cpu.eax & ~0xffu) | (inside ? 1u : 0u);
    cpu.esp += 4u;
}

static inline bool overlap2D(const float* pmin, const float* pmax, float qx, float qy, float r)
{
    return !(pmin[0] - r > qx || r + pmax[0] < qx || pmin[1] - r > qy || r + pmax[1] < qy);
}

// Helper for 0x0079b970: distance from pt2d to section hull (clamped by bestDist).
static float sectionDist2D(reg32 section, float px, float py, float bestDist)
{
    const float* pmin = reinterpret_cast<const float*>(rc::host(section + 0x18u));
    const float* pmax = reinterpret_cast<const float*>(rc::host(section + 0x20u));
    if (!overlap2D(pmin, pmax, px, py, bestDist))
        return bestDist;
    const int32_t nVerts = int32_t(int8_t(rc::ld8(section + 0xau)));
    const float* poly = reinterpret_cast<const float*>(rc::host(section + 0x30u));
    if (overlap2D(pmin, pmax, px, py, 0.0f) && nVerts > 0 && pointInPoly2D(px, py, nVerts, poly))
        return 0.0f;
    for (int32_t i = 0; i < nVerts; ++i)
    {
        const int32_t next = (i + 1 == nVerts) ? 0 : (i + 1);
        const float d = distPointToSeg2D(px, py, poly[i * 2], poly[i * 2 + 1], poly[next * 2], poly[next * 2 + 1]);
        if (d < bestDist)
            bestDist = d;
    }
    return bestDist;
}

void sub_79b970(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 section = cpu.ecx;
    const float* pt = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    const float bestDist = rc::ldf32(cpu.esp + 8u);
    cpu.fpu.push(double(sectionDist2D(section, pt[0], pt[1], bestDist)));
    cpu.esp += 12u;
}

// 0x007a03e0: thiscall FindNearestSection(pt2d, outDistOrNull) -> section* (ret 8).
// Profiled at 0.543 ms/frame in slow pursuit frames.
void sub_7a03e0(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 listHead = cpu.ecx;
    const float* pt = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    const reg32 outDistPtr = rc::ld32(cpu.esp + 8u);
    const float px = pt[0], py = pt[1];
    float bestDist = 9999999.0f; // 0x4b18967f
    reg32 bestNode = 0;
    reg32 node = rc::ld32(listHead);
    while (node != listHead)
    {
        const float* pmin = reinterpret_cast<const float*>(rc::host(node + 0x18u));
        const float* pmax = reinterpret_cast<const float*>(rc::host(node + 0x20u));
        const int32_t nVerts = int32_t(int8_t(rc::ld8(node + 0xau)));
        const float* poly = reinterpret_cast<const float*>(rc::host(node + 0x30u));
        if (overlap2D(pmin, pmax, px, py, 0.0f) && nVerts > 0 && pointInPoly2D(px, py, nVerts, poly))
        {
            if (rc::ld32(listHead) != node)
            {
                const reg32 nxt = rc::ld32(node);
                const reg32 prv = rc::ld32(node + 4u);
                rc::st32(prv, nxt);
                rc::st32(nxt + 4u, prv);
                const reg32 first = rc::ld32(listHead);
                rc::st32(listHead, node);
                rc::st32(first + 4u, node);
                rc::st32(node + 4u, listHead);
                rc::st32(node, first);
            }
            bestDist = 0.0f;
            bestNode = node;
            break;
        }
        const float d = sectionDist2D(node, px, py, bestDist);
        if (!bestNode || d < bestDist)
        {
            bestDist = d;
            bestNode = node;
        }
        node = rc::ld32(node);
    }
    if (outDistPtr)
        rc::stf32(outDistPtr, bestDist);
    cpu.eax = bestNode;
    cpu.esp += 12u;
}

// Exact 32-bit unsigned n % d for 1 <= d <= 65535 using a 64-entry cached 32-bit floor(2^32/d) reciprocal.
// Proof: 2^32 = M*d + r (0 <= r < d). q = floor(n*M / 2^32) gives 0 <= n - q*d < 2*d, so one conditional
// subtract yields the exact remainder in ~4 ARM cycles with zero calls to __udivsi3.
static inline uint32_t fastMod16(uint32_t n, uint32_t d)
{
    if (__builtin_expect((d & (d - 1u)) == 0, 0))
        return n & (d - 1u);
    struct RecipEntry { uint16_t d; uint32_t m; };
    static RecipEntry s_cache[64] = {};
    RecipEntry& e = s_cache[d & 63u];
    uint32_t m;
    if (__builtin_expect(e.d == uint16_t(d), 1))
        m = e.m;
    else
    {
        m = uint32_t(0x100000000ULL / d);
        e.d = uint16_t(d);
        e.m = m;
    }
    const uint32_t q = uint32_t((uint64_t(n) * uint64_t(m)) >> 32);
    uint32_t rem = n - q * d;
    if (rem >= d)
        rem -= d;
    return rem;
}

// 0x00462dc0: thiscall Attrib::HashMap::FindIndex(key) -> index or tableSize (ret 4).
// Eliminates software __udivsi3 (both initial modulo and per-probe modulo).
static uint32_t attribFindIndexCore(reg32 map, uint32_t key)
{
    const uint32_t tableSize = rc::ld16(map + 4u);
    if (rc::ld16(map + 6u) == 0 || key == 0 || tableSize == 0)
        return tableSize;
    const uint32_t shift = rc::ld8(map + 0xbu) & 31u;
    const uint32_t rot = shift ? ((key >> (32u - shift)) | (key << shift)) : key;
    uint32_t idx = fastMod16(rot, tableSize);
    const reg32 entries = rc::ld32(map);
    const uint8_t* const base = reinterpret_cast<const uint8_t*>(rc::host(entries));
    const uint32_t maxProbes = base[idx * 12u + 0xau];
    for (uint32_t probe = 0; probe < maxProbes; ++probe)
    {
        const uint32_t off = idx * 12u;
        const uint8_t flags = base[off + 0xbu];
        uint32_t nodeKey;
        if ((flags & 0x30u) != 0)
            memcpy(&nodeKey, base + off, 4);
        else
        {
            uint32_t ptr;
            memcpy(&ptr, base + off + 4u, 4);
            if (ptr == entries + off)
                nodeKey = 0;
            else
                memcpy(&nodeKey, base + off, 4);
        }
        if (nodeKey == key)
            break;
        if (++idx == tableSize)
            idx = 0;
    }
    const uint32_t off = idx * 12u;
    const uint8_t flags = base[off + 0xbu];
    uint32_t finalKey;
    if ((flags & 0x30u) != 0)
        memcpy(&finalKey, base + off, 4);
    else
    {
        uint32_t ptr;
        memcpy(&ptr, base + off + 4u, 4);
        if (ptr == entries + off)
            finalKey = 0;
        else
            memcpy(&finalKey, base + off, 4);
    }
    return (finalKey == key) ? idx : tableSize;
}

void sub_462dc0(win32::WinApplication*, x86::CPU& cpu)
{
    cpu.eax = attribFindIndexCore(cpu.ecx, rc::ld32(cpu.esp + 4u));
    cpu.esp += 8u;
}

static reg32 attribLookupNodeCore(reg32 coll, uint32_t key, reg32* outOwner)
{
    reg32 cur = coll;
    while (cur != 0)
    {
        if (key != 0)
        {
            const uint32_t idx = attribFindIndexCore(cur, key);
            const uint32_t tableSize = rc::ld16(cur + 4u);
            if (idx < tableSize)
            {
                const reg32 node = rc::ld32(cur) + idx * 12u;
                if ((rc::ld8(node + 0xbu) & 0x30u) != 0 || rc::ld32(node + 4u) != node)
                {
                    *outOwner = cur;
                    return node;
                }
            }
        }
        cur = rc::ld32(cur + 0xcu);
    }
    if (coll != 0 && rc::ld32(coll + 0x18u) != 0)
    {
        const reg32 parentTable = rc::ld32(rc::ld32(coll + 0x14u) + 4u) + 8u;
        if (key != 0)
        {
            const uint32_t idx = attribFindIndexCore(parentTable, key);
            const uint32_t tableSize = rc::ld16(parentTable + 4u);
            if (idx < tableSize)
            {
                const reg32 node = rc::ld32(parentTable) + idx * 12u;
                if ((rc::ld8(node + 0xbu) & 0x30u) != 0 || rc::ld32(node + 4u) != node)
                {
                    *outOwner = coll;
                    return node;
                }
            }
        }
    }
    *outOwner = 0;
    return 0;
}

void sub_4633d0(win32::WinApplication*, x86::CPU& cpu)
{
    const uint32_t key = rc::ld32(cpu.esp + 4u);
    const reg32 outPtr = rc::ld32(cpu.esp + 8u);
    reg32 owner = 0;
    const reg32 node = attribLookupNodeCore(cpu.ecx, key, &owner);
    rc::st32(outPtr, owner);
    cpu.eax = node;
    cpu.esp += 12u;
}

static inline reg32 attribArrayElemCore(reg32 arr, uint32_t idx)
{
    const uint32_t count = rc::ld16(arr + 2u);
    if (idx >= count)
        return 0;
    const uint32_t elemSize = rc::ld16(arr + 4u);
    const reg32 base = arr + ((uint32_t(rc::ld16(arr + 6u)) >> 12) & 8u) + 8u;
    if (elemSize == 0)
        return rc::ld32(base + idx * 4u);
    return base + elemSize * idx;
}

static reg32 attribGetValueCore(reg32 coll, uint32_t key, uint32_t arrIdx)
{
    reg32 owner = 0;
    const reg32 node = attribLookupNodeCore(coll, key, &owner);
    if (!node)
        return 0;
    const uint8_t flags = rc::ld8(node + 0xbu);
    if (flags & 2u)
    {
        reg32 arrPtr;
        if (flags & 0x10u)
            arrPtr = rc::ld32(owner + 0x18u) + rc::ld32(node + 4u);
        else if (flags & 0x20u)
            arrPtr = rc::ld32(rc::ld32(rc::ld32(owner + 0x14u) + 4u) + 0x2cu) + rc::ld32(node + 4u);
        else
            arrPtr = rc::ld32(node + 4u);
        return attribArrayElemCore(arrPtr, arrIdx);
    }
    if (flags & 0x40u)
        return node + 4u;
    if (flags & 0x10u)
        return rc::ld32(owner + 0x18u) + rc::ld32(node + 4u);
    if (flags & 0x20u)
        return rc::ld32(rc::ld32(rc::ld32(owner + 0x14u) + 4u) + 0x2cu) + rc::ld32(node + 4u);
    return rc::ld32(node + 4u);
}

void sub_463480(win32::WinApplication*, x86::CPU& cpu)
{
    cpu.eax = attribGetValueCore(cpu.ecx, rc::ld32(cpu.esp + 4u), rc::ld32(cpu.esp + 8u));
    cpu.esp += 12u;
}

void sub_463a80(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 coll = rc::ld32(cpu.ecx);
    cpu.eax = coll ? attribGetValueCore(coll, rc::ld32(cpu.esp + 4u), rc::ld32(cpu.esp + 8u)) : 0u;
    cpu.esp += 12u;
}

// ============================================================================
// World Ground Collision Queries (0x007e83e0, 0x00403f10, 0x007fc550, 0x00817090)
// Profiled at 1.0+ ms/frame combined in slow pursuit frames (every wheel per sim step).
// ============================================================================

static inline bool pointInTriXZ(float px, float pz, const float* tri)
{
    // Vertices at tri[0..2] (v0), tri[4..6] (v1), tri[8..10] (v2).
    const float v0x = tri[0], v0z = tri[2];
    const float v1x = tri[4], v1z = tri[6];
    const float v2x = tri[8], v2z = tri[10];
    const float e0 = (pz - v1z) * (v0x - v1x) - (px - v1x) * (v0z - v1z);
    if (e0 <= 0.0f)
    {
        const float e1 = (pz - v2z) * (v1x - v2x) - (px - v2x) * (v1z - v2z);
        if (e1 > 0.0f)
            return false;
        const float e2 = (pz - v0z) * (v2x - v0x) - (px - v0x) * (v2z - v0z);
        return e2 <= 0.0f;
    }
    const float e1 = (pz - v2z) * (v1x - v2x) - (px - v2x) * (v1z - v2z);
    if (e1 < 0.0f)
        return false;
    const float e2 = (pz - v0z) * (v2x - v0x) - (px - v0x) * (v2z - v0z);
    return e2 >= 0.0f;
}

void sub_7e83e0(win32::WinApplication*, x86::CPU& cpu)
{
    const float* pt  = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    const float* tri = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 8u)));
    const bool hit = pointInTriXZ(pt[0], pt[2], tri);
    cpu.eax = (cpu.eax & ~0xffu) | (hit ? 1u : 0u);
    cpu.esp += 4u;
}

static inline void triNormalCore(const float* tri, float out[3])
{
    const float ax = tri[4] - tri[0], ay = tri[5] - tri[1], az = tri[6] - tri[2];
    const float bx = tri[0] - tri[8], by = tri[1] - tri[9], bz = tri[2] - tri[10];
    float nx = bz * ay - by * az;
    float ny = bx * az - bz * ax;
    float nz = by * ax - bx * ay;
    if (nx == 0.0f && ny == 0.0f && nz == 0.0f)
    {
        nx = 0.0f;
        ny = 1.0f;
        nz = 0.0f;
    }
    else
    {
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 0.0f)
        {
            const float inv = 1.0f / len;
            nx *= inv;
            ny *= inv;
            nz *= inv;
        }
    }
    if (ny < 0.0f)
    {
        nx = -nx;
        ny = -ny;
        nz = -nz;
    }
    if (ny >= 0.9998999834060669f)
        ny = 0.9998999834060669f; // 0x3f7ff972
    out[0] = nx;
    out[1] = ny;
    out[2] = nz;
}

void sub_403f10(win32::WinApplication*, x86::CPU& cpu)
{
    const float* tri = reinterpret_cast<const float*>(rc::host(cpu.ecx));
    float* out = reinterpret_cast<float*>(rc::host(rc::ld32(cpu.esp + 4u)));
    triNormalCore(tri, out);
    cpu.esp += 8u;
}

// 0x007fc550: thiscall GroundSurfaceQuery(cellList, pt3d, earlyOut) -> 0 if cached hit, 1 else (ret 0xc).
static uint32_t groundSurfaceQueryCore(reg32 surfCache, reg32 cellList, const float pt[3], uint8_t earlyOut)
{
    rc::st16(surfCache + 0x32u, uint16_t(rc::ld16(surfCache + 0x32u) + 1u));
    const float px = pt[0];
    float py = pt[1];
    const float pz = pt[2];
    uint32_t flags = rc::ld32(surfCache + 0x30u);
    bool cachedHit = false;
    if (flags & 1u)
        cachedHit = pointInTriXZ(px, pz, reinterpret_cast<const float*>(rc::host(surfCache)));
    if (cachedHit && earlyOut != 0)
        return 0u;
    py += rc::ldf32(surfCache + 0x34u);
    flags &= ~1u;
    rc::st32(surfCache + 0x30u, flags);
    reg32 cellIter = rc::ld32(cellList);
    const reg32 cellEnd = rc::ld32(cellList + 4u);
    float bestDeltaY = 1e38f; // 0x7e967699
    bool foundAny = false;
    while (cellIter != cellEnd)
    {
        if (foundAny && (rc::ld8(surfCache + 0x2du) & 4u) == 0)
            break;
        const reg32 cell = rc::ld32(cellIter);
        reg32 triAddr = rc::ld32(cell);
        const reg32 triEnd = rc::ld32(cell + 4u);
        while (triAddr != triEnd)
        {
            const float* tri = reinterpret_cast<const float*>(rc::host(triAddr));
            if (pointInTriXZ(px, pz, tri))
            {
                float n[3];
                triNormalCore(tri, n);
                const float surfY = (n[1] == 0.0f)
                    ? tri[1]
                    : (tri[1] - ((pz - tri[2]) * n[2] + (px - tri[0]) * n[0]) / n[1]);
                const float deltaY = py - surfY;
                if (deltaY < bestDeltaY && deltaY > -1.0f)
                {
                    bestDeltaY = deltaY;
                    rc::st32(surfCache + 0x30u, rc::ld32(surfCache + 0x30u) | 1u);
                    memcpy(rc::host(surfCache), tri, 48);
                    rc::st32(surfCache + 0x38u, rc::ld32(triAddr + 0xcu));
                    foundAny = true;
                    if ((rc::ld8(surfCache + 0x2du) & 4u) == 0)
                        break;
                }
            }
            triAddr += 0x30u;
        }
        cellIter += 4u;
    }
    return cachedHit ? 0u : 1u;
}

void sub_7fc550(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 cellList = rc::ld32(cpu.esp + 4u);
    const float* pt      = reinterpret_cast<const float*>(rc::host(rc::ld32(cpu.esp + 8u)));
    const uint8_t early  = rc::ld8(cpu.esp + 12u);
    cpu.eax = groundSurfaceQueryCore(cpu.ecx, cellList, pt, early);
    cpu.esp += 16u;
}

// 0x00817090: thiscall GetWorldHeightAtPoint(pt3d, outPlane4f, flag1, cellObjOrNull, fallbackFlag) -> al (ret 0x14).
void sub_817090(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 surfCache    = cpu.ecx;
    const reg32 sp           = cpu.esp;
    const reg32 ptAddr       = rc::ld32(sp + 4u);
    const reg32 outPlaneAddr = rc::ld32(sp + 8u);
    const uint32_t flag1     = rc::ld32(sp + 12u);
    const reg32 cellObj      = rc::ld32(sp + 16u);
    const uint8_t fallback   = rc::ld8(sp + 20u);
    const uint8_t prevValid  = rc::ld8(surfCache + 0x30u) & 1u;
    const float* pt = reinterpret_cast<const float*>(rc::host(ptAddr));
    uint8_t queryRes;
    if (cellObj != 0)
    {
        queryRes = uint8_t(groundSurfaceQueryCore(surfCache, cellObj + 0x5cu, pt, uint8_t(flag1)));
    }
    else
    {
        const reg32 savedEcx = cpu.ecx, savedEdx = cpu.edx, savedEbx = cpu.ebx;
        const reg32 savedEbp = cpu.ebp, savedEsi = cpu.esi, savedEdi = cpu.edi;
        cpu.esp = sp - 16u;
        rc::st32(cpu.esp + 0u, 0u);
        rc::st32(cpu.esp + 4u, 0u);
        rc::st32(cpu.esp + 8u, ptAddr);
        rc::st32(cpu.esp + 12u, flag1);
        cpu.ecx = surfCache;
        sub_813d20(app, cpu);
        if (cpu.terminate)
            return;
        queryRes = uint8_t(cpu.eax);
        cpu.ecx = savedEcx; cpu.edx = savedEdx; cpu.ebx = savedEbx;
        cpu.ebp = savedEbp; cpu.esi = savedEsi; cpu.edi = savedEdi;
        cpu.esp = sp;
    }
    if ((rc::ld8(surfCache + 0x30u) & 1u) == 0)
    {
        rc::st32(surfCache + 0x38u, rc::ld32(0x00b4d920u));
        if (fallback == 0 || prevValid == 0)
        {
            rc::st32(outPlaneAddr + 0xcu, 0xbf800000u); // -1.0f
            cpu.eax = cpu.eax & ~0xffu;
            cpu.esp = sp + 24u;
            return;
        }
        rc::st32(surfCache + 0x30u, rc::ld32(surfCache + 0x30u) | 1u);
    }
    float* out = reinterpret_cast<float*>(rc::host(outPlaneAddr));
    const float* surf = reinterpret_cast<const float*>(rc::host(surfCache));
    if (queryRes != 0)
    {
        if (rc::ld8(surfCache + 0x30u) & 1u)
        {
            triNormalCore(surf, out);
        }
        else
        {
            out[0] = 0.0f;
            out[1] = 1.0f;
            out[2] = 0.0f;
        }
        out[3] = 0.0f;
    }
    out[3] = (surf[2] - pt[2]) * out[2] + (surf[1] - pt[1]) * out[1] + (surf[0] - pt[0]) * out[0];
    cpu.eax = (cpu.eax & ~0xffu) | 1u;
    cpu.esp = sp + 24u;
}

}

}
