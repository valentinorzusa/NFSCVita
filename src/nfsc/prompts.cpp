// PlayStation Vita button prompt icons and mouse-cursor hiding for Need for Speed Carbon.
//
// Hooks 0x00725c80 (TextureInfo upload into Direct3D 9): before the guest body locks and uploads the texture's raw
// pixels at [TextureInfo + 0x50], known PC keyboard / mouse prompt textures from GLOBALB.BUN are rewritten in place
// with 4x-supersampled PlayStation Vita icons (supporting both D3DFMT_A8R8G8B8 and D3DFMT_DXT3 across all mip levels),
// and PC_CURSOR (0x6b6a294f) is cleared to transparent when hide_cursor=on.
//
// Settings:
//   button_prompts = vita | pc  (default: vita)
//   hide_cursor    = on | off   (default: on)

#include "prompts.h"

#include <lib/memmap.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <recomp.h>
#include <x86.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nfsc
{

void sub_725c80_guest(win32::WinApplication* app, x86::CPU& cpu);
uint32_t drainDeferredTextures(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg32;

bool s_vitaPrompts = true;
bool s_hideCursor = true;
bool s_ps2Layout = false;
uint32_t s_replacedCount = 0;
bool s_cursorLogged = false;

enum IconKind
{
    IconNone = 0,
    IconCross,
    IconCircle,
    IconSquare,
    IconTriangle,
    IconL1,
    IconR1,
    IconL2,
    IconR2,
    IconStart,
    IconSelect,
    IconDpadAll,
    IconDpadUD,
    IconDpadLeft,
    IconL1R1,
    IconRStick
};

struct Color
{
    float r, g, b, a;
};

inline uint8_t toU8(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return uint8_t(v * 255.0f + 0.5f);
}

inline Color blendOver(Color dst, Color src)
{
    const float a = src.a + dst.a * (1.0f - src.a);
    if (a <= 1e-5f)
        return { 0.0f, 0.0f, 0.0f, 0.0f };
    return {
        (src.r * src.a + dst.r * dst.a * (1.0f - src.a)) / a,
        (src.g * src.a + dst.g * dst.a * (1.0f - src.a)) / a,
        (src.b * src.a + dst.b * dst.a * (1.0f - src.a)) / a,
        a
    };
}

inline float smoothstep(float e0, float e1, float x)
{
    if (e1 <= e0) return x >= e1 ? 1.0f : 0.0f;
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

inline float distSegment(float px, float py, float ax, float ay, float bx, float by)
{
    const float vx = bx - ax, vy = by - ay;
    const float wx = px - ax, wy = py - ay;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 1e-6f ? (wx * vx + wy * vy) / len2 : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const float dx = px - (ax + t * vx), dy = py - (ay + t * vy);
    return std::sqrt(dx * dx + dy * dy);
}

// Signed distance to rounded box centred at (0, 0) with half-extents (hx, hy) and corner radius r.
inline float sdRoundedBox(float px, float py, float hx, float hy, float r)
{
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    const float ox = qx > 0.0f ? qx : 0.0f;
    const float oy = qy > 0.0f ? qy : 0.0f;
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return std::sqrt(ox * ox + oy * oy) + inside - r;
}

// Crisp 5x7 uppercase bitmap glyphs for shoulder / Start / Select / R-stick pills.
const uint8_t* glyph5x7(char c)
{
    static const uint8_t G_L[7] = { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F };
    static const uint8_t G_R[7] = { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 };
    static const uint8_t G_1[7] = { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E };
    static const uint8_t G_2[7] = { 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F };
    static const uint8_t G_S[7] = { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E };
    static const uint8_t G_T[7] = { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 };
    static const uint8_t G_A[7] = { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 };
    static const uint8_t G_E[7] = { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F };
    static const uint8_t G_C[7] = { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E };
    switch (c)
    {
    case 'L': return G_L;
    case 'R': return G_R;
    case '1': return G_1;
    case '2': return G_2;
    case 'S': return G_S;
    case 'T': return G_T;
    case 'A': return G_A;
    case 'E': return G_E;
    case 'C': return G_C;
    default:  return nullptr;
    }
}

// Samples a centred uppercase string in local coordinates (x, y) with cell scale (px per glyph pixel).
float sampleText(float x, float y, const char* text, float cell)
{
    const int len = int(strlen(text));
    const float totalW = float(len * 6 - 1) * cell;
    const float totalH = 7.0f * cell;
    const float gx = (x + totalW * 0.5f) / cell;
    const float gy = (y + totalH * 0.5f) / cell;
    if (gy < 0.0f || gy >= 7.0f || gx < 0.0f)
        return 0.0f;
    const int ci = int(gx) / 6;
    const int px = int(gx) % 6;
    const int py = int(gy);
    if (ci < 0 || ci >= len || px >= 5 || py < 0 || py >= 7)
        return 0.0f;
    const uint8_t* g = glyph5x7(text[ci]);
    if (!g)
        return 0.0f;
    return (g[py] & (1u << (4 - px))) ? 1.0f : 0.0f;
}

// Samples one PlayStation face button at normalised coords nx, ny in [-1, 1] (radius ~0.88).
Color sampleFaceButton(float nx, float ny, IconKind kind)
{
    const float r = std::sqrt(nx * nx + ny * ny);
    Color out = { 0.0f, 0.0f, 0.0f, 0.0f };

    // Soft outer drop shadow / outline
    const float outer = 1.0f - smoothstep(0.86f, 0.96f, r);
    if (outer <= 0.0f)
        return out;

    // Dark glossy Vita button base with subtle vertical highlight
    const float grad = 0.5f - 0.5f * ny;
    Color base = {
        0.11f + 0.11f * grad,
        0.12f + 0.12f * grad,
        0.15f + 0.14f * grad,
        outer
    };
    // Subtle metallic bevel ring near outer edge
    const float rim = smoothstep(0.70f, 0.79f, r) * (1.0f - smoothstep(0.84f, 0.92f, r));
    base.r += 0.28f * rim;
    base.g += 0.30f * rim;
    base.b += 0.35f * rim;
    out = base;

    // Crisp authentic PlayStation coloured symbol
    float d = 10.0f;
    Color sym = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float stroke = 0.105f;
    if (kind == IconCross)
    {
        sym = { 0.42f, 0.72f, 1.0f, 1.0f };    // PlayStation Blue
        const float s = 0.40f;
        d = std::min(distSegment(nx, ny, -s, -s, s, s), distSegment(nx, ny, -s, s, s, -s)) - stroke;
    }
    else if (kind == IconCircle)
    {
        sym = { 1.0f, 0.36f, 0.36f, 1.0f };    // PlayStation Red
        d = std::fabs(r - 0.43f) - stroke;
    }
    else if (kind == IconSquare)
    {
        sym = { 0.96f, 0.48f, 0.85f, 1.0f };   // PlayStation Pink
        const float s = 0.38f;
        const float dTop = distSegment(nx, ny, -s, -s, s, -s);
        const float dBot = distSegment(nx, ny, -s, s, s, s);
        const float dLft = distSegment(nx, ny, -s, -s, -s, s);
        const float dRgt = distSegment(nx, ny, s, -s, s, s);
        d = std::min(std::min(dTop, dBot), std::min(dLft, dRgt)) - stroke;
    }
    else if (kind == IconTriangle)
    {
        sym = { 0.30f, 0.92f, 0.56f, 1.0f };   // PlayStation Green
        const float tx = 0.0f, ty = -0.45f;
        const float lx = -0.44f, ly = 0.34f;
        const float rx = 0.44f, ry = 0.34f;
        const float d0 = distSegment(nx, ny, tx, ty, rx, ry);
        const float d1 = distSegment(nx, ny, rx, ry, lx, ly);
        const float d2 = distSegment(nx, ny, lx, ly, tx, ty);
        d = std::min(d0, std::min(d1, d2)) - stroke;
    }
    const float symAlpha = 1.0f - smoothstep(-0.04f, 0.06f, d);
    if (symAlpha > 0.0f)
    {
        sym.a = symAlpha;
        out = blendOver(out, sym);
    }
    return out;
}

// Samples a pill badge (L1, R1, L2, R2, START, SEL) in local pixel coordinates centred at (0, 0).
Color samplePill(float x, float y, float halfW, float halfH, float cornerR, const char* label, float cell,
                 bool accentBlue)
{
    const float d = sdRoundedBox(x, y, halfW, halfH, cornerR);
    const float alpha = 1.0f - smoothstep(-0.6f, 0.8f, d);
    if (alpha <= 0.0f)
        return { 0.0f, 0.0f, 0.0f, 0.0f };

    const float grad = 0.5f - 0.5f * (y / std::max(halfH, 1.0f));
    Color bg = accentBlue
        ? Color{ 0.14f + 0.08f * grad, 0.19f + 0.10f * grad, 0.28f + 0.14f * grad, alpha }
        : Color{ 0.13f + 0.10f * grad, 0.14f + 0.10f * grad, 0.17f + 0.12f * grad, alpha };

    const float rim = smoothstep(-2.4f, -1.2f, d) * (1.0f - smoothstep(-0.4f, 0.5f, d));
    bg.r += 0.32f * rim;
    bg.g += 0.34f * rim;
    bg.b += 0.40f * rim;

    const float textA = sampleText(x, y, label, cell);
    if (textA > 0.0f)
        bg = blendOver(bg, Color{ 0.96f, 0.97f, 1.0f, textA });
    return bg;
}

// Samples a PlayStation D-Pad in normalised square coords nx, ny in [-1, 1].
// highlightMask: bit 0=Up, 1=Down, 2=Left, 3=Right.
Color sampleDpad(float nx, float ny, uint32_t highlightMask)
{
    const float dH = sdRoundedBox(nx, ny, 0.84f, 0.29f, 0.11f);
    const float dV = sdRoundedBox(nx, ny, 0.29f, 0.84f, 0.11f);
    const float d = std::min(dH, dV);
    const float alpha = 1.0f - smoothstep(-0.04f, 0.06f, d);
    if (alpha <= 0.0f)
        return { 0.0f, 0.0f, 0.0f, 0.0f };

    const float grad = 0.5f - 0.5f * ny;
    Color out = { 0.13f + 0.10f * grad, 0.14f + 0.10f * grad, 0.17f + 0.12f * grad, alpha };
    const float rim = smoothstep(-0.14f, -0.07f, d) * (1.0f - smoothstep(-0.02f, 0.04f, d));
    out.r += 0.28f * rim;
    out.g += 0.30f * rim;
    out.b += 0.36f * rim;

    // Highlight active arm(s)
    auto drawTri = [&](bool active, float ax, float ay, float bx, float by, float cx, float cy) {
        // Point-in-triangle signed test via barycentric cross products
        auto edge = [](float px, float py, float x0, float y0, float x1, float y1) {
            return (px - x0) * (y1 - y0) - (py - y0) * (x1 - x0);
        };
        const float e0 = edge(nx, ny, ax, ay, bx, by);
        const float e1 = edge(nx, ny, bx, by, cx, cy);
        const float e2 = edge(nx, ny, cx, cy, ax, ay);
        const bool inside = (e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0);
        if (inside)
        {
            Color c = active ? Color{ 0.45f, 0.82f, 1.0f, 1.0f } : Color{ 0.50f, 0.53f, 0.58f, 0.85f };
            out = blendOver(out, c);
        }
    };
    // Up, Down, Left, Right directional arrows
    drawTri((highlightMask & 1u) != 0,  0.00f, -0.70f,  0.15f, -0.44f, -0.15f, -0.44f);
    drawTri((highlightMask & 2u) != 0,  0.00f,  0.70f, -0.15f,  0.44f,  0.15f,  0.44f);
    drawTri((highlightMask & 4u) != 0, -0.70f,  0.00f, -0.44f, -0.15f, -0.44f,  0.15f);
    drawTri((highlightMask & 8u) != 0,  0.70f,  0.00f,  0.44f,  0.15f,  0.44f, -0.15f);
    return out;
}

Color sampleRStick(float x, float y, float halfSize)
{
    const float nx = x / halfSize;
    const float ny = y / halfSize;
    const float r = std::sqrt(nx * nx + ny * ny);
    const float outer = 1.0f - smoothstep(0.84f, 0.94f, r);
    if (outer <= 0.0f)
        return { 0.0f, 0.0f, 0.0f, 0.0f };
    const float grad = 0.5f - 0.5f * ny;
    Color out = { 0.15f + 0.10f * grad, 0.16f + 0.10f * grad, 0.20f + 0.12f * grad, outer };
    // Concentric thumbstick cap ring
    const float ring = smoothstep(0.56f, 0.64f, r) * (1.0f - smoothstep(0.72f, 0.80f, r));
    out.r += 0.26f * ring;
    out.g += 0.28f * ring;
    out.b += 0.34f * ring;
    const float textA = sampleText(x, y, "R", halfSize * 0.135f);
    if (textA > 0.0f)
        out = blendOver(out, Color{ 0.96f, 0.98f, 1.0f, textA });
    return out;
}

Color sampleIcon(IconKind kind, float px, float py, uint32_t w, uint32_t h)
{
    const float cx = px - float(w) * 0.5f;
    const float cy = py - float(h) * 0.5f;
    const float s = float(std::min(w, h)) * 0.5f;
    const float nx = cx / s;
    const float ny = cy / s;

    switch (kind)
    {
    case IconCross:
    case IconCircle:
    case IconSquare:
    case IconTriangle:
        return sampleFaceButton(nx, ny, kind);
    case IconL1:
        return samplePill(cx, cy, float(w) * 0.44f, float(h) * 0.34f, float(h) * 0.16f, "L1", float(h) * 0.062f, false);
    case IconR1:
        return samplePill(cx, cy, float(w) * 0.44f, float(h) * 0.34f, float(h) * 0.16f, "R1", float(h) * 0.062f, false);
    case IconL2:
        return samplePill(cx, cy, float(w) * 0.44f, float(h) * 0.34f, float(h) * 0.16f, "L2", float(h) * 0.062f, true);
    case IconR2:
        return samplePill(cx, cy, float(w) * 0.44f, float(h) * 0.34f, float(h) * 0.16f, "R2", float(h) * 0.062f, true);
    case IconStart:
        return samplePill(cx, cy, float(w) * 0.46f, float(h) * 0.31f, float(h) * 0.24f, "START", float(w) * 0.026f, false);
    case IconSelect:
        return samplePill(cx, cy, float(w) * 0.46f, float(h) * 0.31f, float(h) * 0.24f, "SEL", float(w) * 0.036f, false);
    case IconDpadAll:
        return sampleDpad(nx, ny, 0xFu);
    case IconDpadUD:
        return sampleDpad(nx, ny, 0x3u);
    case IconDpadLeft:
        return sampleDpad(nx, ny, 0x4u);
    case IconL1R1:
        if (cx < 0.0f)
            return samplePill(cx + float(w) * 0.24f, cy, float(w) * 0.21f, float(h) * 0.34f, float(h) * 0.16f,
                              "L1", float(h) * 0.060f, false);
        return samplePill(cx - float(w) * 0.24f, cy, float(w) * 0.21f, float(h) * 0.34f, float(h) * 0.16f,
                          "R1", float(h) * 0.060f, false);
    case IconRStick:
        return sampleRStick(cx, cy, s);
    default:
        return { 0.0f, 0.0f, 0.0f, 0.0f };
    }
}

// Renders mip 0 into RGBA8888 (4 bytes/pixel: R, G, B, A) using 4x4 supersampling for crisp edges.
void renderRgba(IconKind kind, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
{
    out.resize(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            float ar = 0.0f, ag = 0.0f, ab = 0.0f, aa = 0.0f;
            for (int sy = 0; sy < 4; ++sy)
            {
                for (int sx = 0; sx < 4; ++sx)
                {
                    const Color c = sampleIcon(kind, float(x) + (float(sx) + 0.5f) * 0.25f,
                                               float(y) + (float(sy) + 0.5f) * 0.25f, w, h);
                    ar += c.r * c.a;
                    ag += c.g * c.a;
                    ab += c.b * c.a;
                    aa += c.a;
                }
            }
            const float a = aa * (1.0f / 16.0f);
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (aa > 1e-5f)
            {
                r = ar / aa;
                g = ag / aa;
                b = ab / aa;
            }
            uint8_t* p = &out[(size_t(y) * w + x) * 4];
            p[0] = toU8(r);
            p[1] = toU8(g);
            p[2] = toU8(b);
            p[3] = toU8(a);
        }
    }
}

// 2x2 premultiplied-alpha box filter downsample for mipmaps.
void downsampleRgba(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh,
                    std::vector<uint8_t>& dst, uint32_t dw, uint32_t dh)
{
    dst.resize(size_t(dw) * dh * 4);
    for (uint32_t y = 0; y < dh; ++y)
    {
        for (uint32_t x = 0; x < dw; ++x)
        {
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (uint32_t dy = 0; dy < 2; ++dy)
            {
                const uint32_t sy = std::min(y * 2 + dy, sh - 1);
                for (uint32_t dx = 0; dx < 2; ++dx)
                {
                    const uint32_t sx = std::min(x * 2 + dx, sw - 1);
                    const uint8_t* p = &src[(size_t(sy) * sw + sx) * 4];
                    r += uint32_t(p[0]) * p[3];
                    g += uint32_t(p[1]) * p[3];
                    b += uint32_t(p[2]) * p[3];
                    a += p[3];
                }
            }
            uint8_t* o = &dst[(size_t(y) * dw + x) * 4];
            o[3] = uint8_t((a + 2) / 4);
            if (a > 0)
            {
                o[0] = uint8_t((r + a / 2) / a);
                o[1] = uint8_t((g + a / 2) / a);
                o[2] = uint8_t((b + a / 2) / a);
            }
            else
            {
                o[0] = o[1] = o[2] = 0;
            }
        }
    }
}

void writeArgbLevel(uint8_t* dst, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h)
{
    const size_t n = size_t(w) * h;
    for (size_t i = 0; i < n; ++i)
    {
        // D3DFMT_A8R8G8B8 little-endian byte order: B, G, R, A.
        dst[i * 4 + 0] = rgba[i * 4 + 2];
        dst[i * 4 + 1] = rgba[i * 4 + 1];
        dst[i * 4 + 2] = rgba[i * 4 + 0];
        dst[i * 4 + 3] = rgba[i * 4 + 3];
    }
}

inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b)
{
    return uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

inline void unpack565(uint16_t c, int& r, int& g, int& b)
{
    r = ((c >> 11) & 31); r = (r << 3) | (r >> 2);
    g = ((c >> 5) & 63);  g = (g << 2) | (g >> 4);
    b = (c & 31);         b = (b << 3) | (b >> 2);
}

void encodeDxt3Block(uint8_t* out, const uint8_t block[16][4])
{
    // Bytes 0..7: 16 explicit 4-bit alpha values (little-endian nibbles).
    for (int i = 0; i < 8; ++i)
    {
        const uint8_t a0 = uint8_t((uint32_t(block[i * 2 + 0][3]) * 15u + 127u) / 255u);
        const uint8_t a1 = uint8_t((uint32_t(block[i * 2 + 1][3]) * 15u + 127u) / 255u);
        out[i] = uint8_t((a1 << 4) | a0);
    }

    // Bytes 8..15: BC1 RGB565 endpoints + 16 2-bit indices over visible pixels.
    int minR = 255, minG = 255, minB = 255;
    int maxR = 0, maxG = 0, maxB = 0;
    int sumR = 0, sumG = 0, sumB = 0, vis = 0;
    for (int i = 0; i < 16; ++i)
    {
        if (block[i][3] >= 16)
        {
            const int r = block[i][0], g = block[i][1], b = block[i][2];
            minR = std::min(minR, r); maxR = std::max(maxR, r);
            minG = std::min(minG, g); maxG = std::max(maxG, g);
            minB = std::min(minB, b); maxB = std::max(maxB, b);
            sumR += r; sumG += g; sumB += b;
            ++vis;
        }
    }
    if (vis == 0)
    {
        memset(out + 8, 0, 8);
        return;
    }

    // Pick actual furthest visible pixels along the colour bounding box diagonal (better for coloured symbols).
    const int dr = maxR - minR, dg = maxG - minG, db = maxB - minB;
    int loProj = 0x7fffffff, hiProj = -0x7fffffff;
    int loIdx = 0, hiIdx = 0;
    for (int i = 0; i < 16; ++i)
    {
        if (block[i][3] < 16) continue;
        const int proj = block[i][0] * dr + block[i][1] * dg + block[i][2] * db;
        if (proj < loProj) { loProj = proj; loIdx = i; }
        if (proj > hiProj) { hiProj = proj; hiIdx = i; }
    }
    uint16_t c0 = pack565(block[hiIdx][0], block[hiIdx][1], block[hiIdx][2]);
    uint16_t c1 = pack565(block[loIdx][0], block[loIdx][1], block[loIdx][2]);
    if (c0 < c1)
        std::swap(c0, c1);

    out[8] = uint8_t(c0 & 0xff);
    out[9] = uint8_t(c0 >> 8);
    out[10] = uint8_t(c1 & 0xff);
    out[11] = uint8_t(c1 >> 8);

    if (c0 == c1)
    {
        out[12] = out[13] = out[14] = out[15] = 0;
        return;
    }

    int pal[4][3];
    unpack565(c0, pal[0][0], pal[0][1], pal[0][2]);
    unpack565(c1, pal[1][0], pal[1][1], pal[1][2]);
    for (int ch = 0; ch < 3; ++ch)
    {
        pal[2][ch] = (2 * pal[0][ch] + pal[1][ch] + 1) / 3;
        pal[3][ch] = (pal[0][ch] + 2 * pal[1][ch] + 1) / 3;
    }
    const int avgR = sumR / vis, avgG = sumG / vis, avgB = sumB / vis;
    uint32_t indices = 0;
    for (int i = 0; i < 16; ++i)
    {
        const int r = block[i][3] >= 16 ? block[i][0] : avgR;
        const int g = block[i][3] >= 16 ? block[i][1] : avgG;
        const int b = block[i][3] >= 16 ? block[i][2] : avgB;
        int best = 0;
        int bestErr = 0x7fffffff;
        for (int p = 0; p < 4; ++p)
        {
            const int er = r - pal[p][0];
            const int eg = g - pal[p][1];
            const int eb = b - pal[p][2];
            const int err = er * er * 3 + eg * eg * 4 + eb * eb * 2;
            if (err < bestErr)
            {
                bestErr = err;
                best = p;
            }
        }
        indices |= uint32_t(best) << (2 * i);
    }
    memcpy(out + 12, &indices, 4);
}

void writeDxt3Level(uint8_t* dst, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h)
{
    const uint32_t bxCount = std::max<uint32_t>(1, (w + 3) / 4);
    const uint32_t byCount = std::max<uint32_t>(1, (h + 3) / 4);
    uint8_t block[16][4];
    for (uint32_t by = 0; by < byCount; ++by)
    {
        for (uint32_t bx = 0; bx < bxCount; ++bx)
        {
            for (uint32_t py = 0; py < 4; ++py)
            {
                const uint32_t sy = std::min(by * 4 + py, h - 1);
                for (uint32_t px = 0; px < 4; ++px)
                {
                    const uint32_t sx = std::min(bx * 4 + px, w - 1);
                    const uint8_t* s = &rgba[(size_t(sy) * w + sx) * 4];
                    uint8_t* d = block[py * 4 + px];
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
                }
            }
            encodeDxt3Block(dst + (size_t(by) * bxCount + bx) * 16, block);
        }
    }
}

uint32_t chainSize(uint32_t w, uint32_t h, uint32_t mips, bool dxt3)
{
    uint32_t total = 0;
    for (uint32_t m = 0; m < mips; ++m)
    {
        total += dxt3 ? std::max<uint32_t>(1, (w + 3) / 4) * std::max<uint32_t>(1, (h + 3) / 4) * 16u
                      : w * h * 4u;
        w = std::max<uint32_t>(1, w >> 1);
        h = std::max<uint32_t>(1, h >> 1);
    }
    return total;
}

IconKind iconForHash(uint32_t hash)
{
    switch (hash)
    {
    // Accept / Confirm
    case 0xd7b6edb7u: // PC_KEY_ENTER
    case 0x001aef69u: // PC_X
        return IconCross;

    // Back / Cancel / Quit (Triangle in PS2 Custom layout, Circle in UG2 layout)
    case 0x1bb3c514u: // PC_KEY_ESC
    case 0xec617269u: // PC_KEY_ESC_FRENCH
    case 0xc5172fe2u: // PC_BACK
    case 0xc51fbf74u: // PC_QUIT
        return s_ps2Layout ? IconTriangle : IconCircle;

    // Start (FE_ACTION_START = Spacebar)
    case 0x1bb4003fu: // PC_KEY_SPC
    case 0xe6d1f98bu: // PC_KEY_SPC_CZECH
    case 0xc1a6f995u: // PC_KEY_SPC_DANISH
    case 0xe6e193f6u: // PC_KEY_SPC_DUTCH
    case 0xc7800f34u: // PC_KEY_SPC_FRENCH
    case 0xc8f115b8u: // PC_KEY_SPC_GERMAN
    case 0xa2d19b60u: // PC_KEY_SPC_ITALIAN
    case 0x9b447374u: // PC_KEY_SPC_SPANISH
        return IconStart;

    // L1 / R1 menu tabs
    case 0x68a29a92u: // PC_KEY_9 (FE_ACTION_LTRIG)
    case 0x68a29aaau: // PC_KEY_Q
        return IconL1;
    case 0x68a29a89u: // PC_KEY_0 (FE_ACTION_RTRIG)
    case 0x68a29a9eu: // PC_KEY_E
        return IconR1;
    case 0x7058eae2u: // PC_GREATERTHAN_LESSTHAN_KEYS (64x32)
        return IconL1R1;

    // Extra FE action keys (mapped to pad.cpp rows 42..46)
    case 0x68a29a8au: // PC_KEY_1 (FE_ACTION_B5: Circle in PS2, Triangle in UG2)
        return s_ps2Layout ? IconCircle : IconTriangle;
    case 0x68a29a8bu: // PC_KEY_2 (FE_ACTION_B4: Square)
    case 0x6b6ab9ecu: // PC_CUSTOM
    case 0x6c9a44a4u: // PC_DELETE
    case 0x04bdfda3u: // PC_PERFORMANCE
    case 0x8cf52b6bu: // PC_RACEOP
    case 0xa35c52c5u: // PC_TUTORIAL
    case 0x4073af02u: // PC_CREATEROOM
    case 0xcbdf98c9u: // PC_AGREEMENT
        return IconSquare;
    case 0x68a29a8cu: // PC_KEY_3 (FE_ACTION_B1: Rear L2 in PS2, L1 in UG2)
        return s_ps2Layout ? IconL2 : IconL1;
    case 0x68a29a8du: // PC_KEY_4 (FE_ACTION_B0: Rear R2 in PS2, R1 in UG2)
    case 0x68a29a8eu: // PC_KEY_5
        return s_ps2Layout ? IconR2 : IconR1;

    // World Map / EA Trax / Help / Navigation / Camera drag
    case 0x68a29aa6u: // PC_KEY_M
    case 0x253a0fbbu: // PC_KEY_M_FRENCH
        return IconDpadLeft;
    case 0x68a29aadu: // PC_KEY_T
    case 0xc51a8c5au: // PC_HELP
        return IconSelect;
    case 0x7637a5d7u: // PC_ARROW_KEYS (64x32)
        return IconDpadAll;
    case 0xc38e27f2u: // PC_ARROW_KEYS_UP_DOWN (64x32)
        return IconDpadUD;
    case 0xb35ecc7du: // PC_CLICKDRAG_ICON
        return IconRStick;

    default:
        return IconNone;
    }
}

void patchTextureInfo(reg32 info)
{
    if (!info || !win32::MemMap::isGuestRange(info, 0x60))
        return;
    const uint32_t hash = rc::ld32(info + 0x0cu);
    const uint32_t dataSize = rc::ld32(info + 0x1cu);
    const uint32_t pixels = rc::ld32(info + 0x50u);
    if (!pixels || !dataSize || !win32::MemMap::isGuestRange(pixels, dataSize))
        return;

    // Bug 4: make the Windows PC mouse arrow (PC_CURSOR 0x6b6a294f, 16x16 DXT3) completely invisible.
    if (s_hideCursor && hash == 0x6b6a294fu)
    {
        memset(rc::host(pixels), 0, dataSize);
        if (!s_cursorLogged)
        {
            s_cursorLogged = true;
            pf::logInfo("prompts: PC_CURSOR (0x6b6a294f, %u B) cleared (hide_cursor=on)", unsigned(dataSize));
        }
        return;
    }

    if (!s_vitaPrompts)
        return;

    const IconKind icon = iconForHash(hash);
    if (icon == IconNone)
        return;

    const uint32_t width = rc::ld16(info + 0x28u);
    const uint32_t height = rc::ld16(info + 0x2au);
    uint32_t mips = rc::ld8(info + 0x32u);
    if (mips == 0)
        mips = 1;
    if (width < 8 || height < 8 || width > 256 || height > 256)
        return;

    const reg32 plat = rc::ld32(info);
    const uint32_t d3dFmt = (plat && win32::MemMap::isGuestRange(plat, 0x10)) ? rc::ld32(plat + 0x0cu) : 0u;
    const uint32_t argbBytes = chainSize(width, height, mips, false);
    const uint32_t dxt3Bytes = chainSize(width, height, mips, true);

    bool isArgb = false;
    bool isDxt3 = false;
    if (d3dFmt == 21u || d3dFmt == 22u || dataSize == argbBytes)
        isArgb = (dataSize >= argbBytes);
    else if (d3dFmt == 0x33545844u || dataSize == dxt3Bytes)
        isDxt3 = (dataSize >= dxt3Bytes);

    if (!isArgb && !isDxt3)
        return;

    std::vector<uint8_t> cur, next;
    renderRgba(icon, width, height, cur);
    uint8_t* dst = rc::host(pixels);
    uint32_t offset = 0;
    uint32_t mw = width, mh = height;
    for (uint32_t m = 0; m < mips; ++m)
    {
        const uint32_t levelBytes = isDxt3
            ? std::max<uint32_t>(1, (mw + 3) / 4) * std::max<uint32_t>(1, (mh + 3) / 4) * 16u
            : mw * mh * 4u;
        if (offset + levelBytes > dataSize)
            break;
        if (isArgb)
            writeArgbLevel(dst + offset, cur, mw, mh);
        else
            writeDxt3Level(dst + offset, cur, mw, mh);
        offset += levelBytes;
        if (m + 1 < mips)
        {
            const uint32_t nw = std::max<uint32_t>(1, mw >> 1);
            const uint32_t nh = std::max<uint32_t>(1, mh >> 1);
            downsampleRgba(cur, mw, mh, next, nw, nh);
            cur.swap(next);
            mw = nw;
            mh = nh;
        }
    }

    ++s_replacedCount;
    if (s_replacedCount <= 8 || s_replacedCount == 38)
        pf::logInfo("prompts: replaced 0x%08x (%ux%u, %u mips, %s) with Vita icon #%d (%u total)",
                    unsigned(hash), unsigned(width), unsigned(height), unsigned(mips),
                    isArgb ? "ARGB" : "DXT3", int(icon), unsigned(s_replacedCount));
}

} // namespace

namespace prompts
{

void configure()
{
    static const char* const Modes[] = { "vita", "pc" };
    s_vitaPrompts = pf::Config::getChoice("button_prompts", Modes, 2, 0) == 0;
    s_hideCursor = pf::Config::getBool("hide_cursor", true);
    s_ps2Layout = pf::Config::getBool("ps2_layout", false);
    pf::logInfo("prompts: button_prompts=%s, hide_cursor=%s (ps2_layout=%s)",
                s_vitaPrompts ? "vita" : "pc", s_hideCursor ? "on" : "off", s_ps2Layout ? "on" : "off");
}

} // namespace prompts

namespace native
{

// 0x00725c80 (thiscall, ecx = TextureInfo*): uploads a texture pack entry into D3D9.
void sub_725c80(win32::WinApplication* app, x86::CPU& cpu)
{
    drainDeferredTextures(app, cpu);
    patchTextureInfo(cpu.ecx);
    sub_725c80_guest(app, cpu);
}

} // namespace native

} // namespace nfsc
