#include <platform/texture.h>
#include <cstring>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace pf { namespace texture {

uint32_t levelBytes(Format format, uint32_t width, uint32_t height, uint32_t level)
{
    return levelUnits(format, width, level) * levelUnits(format, height, level) * unitBytes(format);
}

uint32_t levelOffset(Format format, uint32_t width, uint32_t height, uint32_t level)
{
    uint32_t offset = 0;
    for (uint32_t l = 0; l < level; ++l)
        offset += levelBytes(format, width, height, l);
    return offset;
}

uint32_t chainBytes(Format format, uint32_t width, uint32_t height, uint32_t levels)
{
    return levelOffset(format, width, height, levels);
}

// Measured on psp2gxt output: faces of mipmapped cubes larger than 512 bytes start on 2 KB boundaries, other
// faces follow each other directly.
uint32_t faceStride(Format format, uint32_t width, uint32_t height, uint32_t levels)
{
    const uint32_t bytes = chainBytes(format, width, height, levels);
    return (levels > 1 && bytes > 512) ? (bytes + 2047) & ~2047u : bytes;
}

uint32_t totalBytes(Format format, uint32_t width, uint32_t height, uint32_t levels, bool cube)
{
    return cube ? 5 * faceStride(format, width, height, levels) + chainBytes(format, width, height, levels)
                : chainBytes(format, width, height, levels);
}

uint32_t levelPitch(Format format, uint32_t width, uint32_t level)
{
    return levelUnits(format, width, level) * unitBytes(format);
}

namespace
{

// Spreads the low 16 bits of v to the even bits.
inline uint32_t spread(uint32_t v)
{
    v &= 0xffff;
    v = (v | (v << 8)) & 0x00ff00ff;
    v = (v | (v << 4)) & 0x0f0f0f0f;
    v = (v | (v << 2)) & 0x33333333;
    v = (v | (v << 1)) & 0x55555555;
    return v;
}

inline uint32_t log2(uint32_t v)
{
    uint32_t n = 0;
    while ((1u << n) < v)
        ++n;
    return n;
}

}

uint32_t swizzleIndex(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    const uint32_t minSize = w < h ? w : h;
    const uint32_t k = log2(minSize);
    const uint32_t mask = minSize - 1;
    const uint32_t tile = w > h ? x >> k : y >> k;
    return (tile << (2 * k)) | spread(y & mask) | (spread(x & mask) << 1);
}

namespace
{

// Compacts even bits of v to the low 16 bits (inverse of spread).
inline uint32_t compact(uint32_t v)
{
    v &= 0x55555555u;
    v = (v | (v >> 1)) & 0x33333333u;
    v = (v | (v >> 2)) & 0x0f0f0f0fu;
    v = (v | (v >> 4)) & 0x00ff00ffu;
    v = (v | (v >> 8)) & 0x0000ffffu;
    return v;
}

template <uint32_t Unit>
inline void copyUnit(uint8_t* to, const uint8_t* from)
{
    memcpy(to, from, Unit);
}

// Contiguous 64/128/256-byte burst transfer for uncached CDRAM <-> L1 stack tile buffer.
template <uint32_t Bytes>
inline void copyTileBurst(uint8_t* dst, const uint8_t* src)
{
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    static_assert((Bytes & 15u) == 0, "tile size must be multiple of 16");
    for (uint32_t off = 0; off < Bytes; off += 16)
        vst1q_u8(dst + off, vld1q_u8(src + off));
#else
    memcpy(dst, src, Bytes);
#endif
}

// Sequential Morton-order 4x4 tiled swizzle/unswizzle for power-of-two levels with min(w, h) >= 4.
// Keeps EVERY access to uncached GPU/CDRAM memory strictly sequential in 64/128/256-byte NEON bursts while
// scattering/gathering 4x4 tiles inside L1/L2-cached guest RAM (eliminates uncached CDRAM read-back stalls).
template <uint32_t Unit, bool Swizzle>
void convertPow2Tiled4x4(uint32_t w, uint32_t h, uint8_t* linear, const uint8_t* linearIn, uint32_t pitch,
                         uint8_t* swizzled, const uint8_t* swizzledIn)
{
    const uint32_t minSize = w < h ? w : h;
    const uint32_t numMajor = w > h ? (w / minSize) : (h / minSize);
    const uint32_t subTiles = (minSize * minSize) >> 4;
    const bool wide = w > h;
    constexpr uint32_t TileBytes = 16u * Unit;
    alignas(16) uint8_t buf[TileBytes];

    // Exact Morton indices inside a 4x4 sub-tile: m = spread(ly) | (spread(lx) << 1).
    // Row 0: {0, 2, 8, 10}, Row 1: {1, 3, 9, 11}, Row 2: {4, 6, 12, 14}, Row 3: {5, 7, 13, 15}.
    size_t sOff = 0;
    for (uint32_t maj = 0; maj < numMajor; ++maj)
    {
        const uint32_t bx = wide ? (maj * minSize) : 0u;
        const uint32_t by = wide ? 0u : (maj * minSize);
        for (uint32_t st = 0; st < subTiles; ++st, sOff += TileBytes)
        {
            const uint32_t y0 = by + (compact(st) << 2);
            const uint32_t x0 = bx + (compact(st >> 1) << 2);
            const size_t base = size_t(y0) * pitch + size_t(x0) * Unit;
            if (Swizzle)
            {
                const uint8_t* r0 = linearIn + base;
                const uint8_t* r1 = r0 + pitch;
                const uint8_t* r2 = r1 + pitch;
                const uint8_t* r3 = r2 + pitch;
                copyUnit<Unit>(buf +  0 * Unit, r0 + 0 * Unit);
                copyUnit<Unit>(buf +  2 * Unit, r0 + 1 * Unit);
                copyUnit<Unit>(buf +  8 * Unit, r0 + 2 * Unit);
                copyUnit<Unit>(buf + 10 * Unit, r0 + 3 * Unit);
                copyUnit<Unit>(buf +  1 * Unit, r1 + 0 * Unit);
                copyUnit<Unit>(buf +  3 * Unit, r1 + 1 * Unit);
                copyUnit<Unit>(buf +  9 * Unit, r1 + 2 * Unit);
                copyUnit<Unit>(buf + 11 * Unit, r1 + 3 * Unit);
                copyUnit<Unit>(buf +  4 * Unit, r2 + 0 * Unit);
                copyUnit<Unit>(buf +  6 * Unit, r2 + 1 * Unit);
                copyUnit<Unit>(buf + 12 * Unit, r2 + 2 * Unit);
                copyUnit<Unit>(buf + 14 * Unit, r2 + 3 * Unit);
                copyUnit<Unit>(buf +  5 * Unit, r3 + 0 * Unit);
                copyUnit<Unit>(buf +  7 * Unit, r3 + 1 * Unit);
                copyUnit<Unit>(buf + 13 * Unit, r3 + 2 * Unit);
                copyUnit<Unit>(buf + 15 * Unit, r3 + 3 * Unit);
                copyTileBurst<TileBytes>(swizzled + sOff, buf);
            }
            else
            {
                copyTileBurst<TileBytes>(buf, swizzledIn + sOff);
                uint8_t* r0 = linear + base;
                uint8_t* r1 = r0 + pitch;
                uint8_t* r2 = r1 + pitch;
                uint8_t* r3 = r2 + pitch;
                copyUnit<Unit>(r0 + 0 * Unit, buf +  0 * Unit);
                copyUnit<Unit>(r0 + 1 * Unit, buf +  2 * Unit);
                copyUnit<Unit>(r0 + 2 * Unit, buf +  8 * Unit);
                copyUnit<Unit>(r0 + 3 * Unit, buf + 10 * Unit);
                copyUnit<Unit>(r1 + 0 * Unit, buf +  1 * Unit);
                copyUnit<Unit>(r1 + 1 * Unit, buf +  3 * Unit);
                copyUnit<Unit>(r1 + 2 * Unit, buf +  9 * Unit);
                copyUnit<Unit>(r1 + 3 * Unit, buf + 11 * Unit);
                copyUnit<Unit>(r2 + 0 * Unit, buf +  4 * Unit);
                copyUnit<Unit>(r2 + 1 * Unit, buf +  6 * Unit);
                copyUnit<Unit>(r2 + 2 * Unit, buf + 12 * Unit);
                copyUnit<Unit>(r2 + 3 * Unit, buf + 14 * Unit);
                copyUnit<Unit>(r3 + 0 * Unit, buf +  5 * Unit);
                copyUnit<Unit>(r3 + 1 * Unit, buf +  7 * Unit);
                copyUnit<Unit>(r3 + 2 * Unit, buf + 13 * Unit);
                copyUnit<Unit>(r3 + 3 * Unit, buf + 15 * Unit);
            }
        }
    }
}

// Power-of-two levels (tiny mips with min(w, h) < 4): per row the y bits and tile, per texel the x bits.
template <uint32_t Unit, bool Swizzle>
void convertPow2(uint32_t w, uint32_t h, uint8_t* linear, const uint8_t* linearIn, uint32_t pitch, uint8_t* swizzled,
                 const uint8_t* swizzledIn)
{
    if (w >= 4 && h >= 4)
    {
        convertPow2Tiled4x4<Unit, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn);
        return;
    }
    const uint32_t minSize = w < h ? w : h;
    const uint32_t k = log2(minSize);
    const uint32_t mask = minSize - 1;
    const uint32_t tileUnits = minSize * minSize;
    const uint32_t xBits = 0xAAAAAAAAu & (tileUnits - 1);
    for (uint32_t y = 0; y < h; ++y)
    {
        const size_t rowOffset = size_t(y) * pitch;
        const uint32_t yPart = spread(y & mask) | (w > h ? 0 : (y >> k) << (2 * k));
        for (uint32_t x0 = 0; x0 < w; x0 += minSize)
        {
            const uint32_t tile = yPart | (w > h ? (x0 >> k) << (2 * k) : 0);
            uint32_t xPart = 0;
            for (uint32_t x = x0; x < x0 + minSize; ++x)
            {
                const size_t s = size_t(tile | xPart) * Unit;
                const size_t l = rowOffset + size_t(x) * Unit;
                if (Swizzle)
                    copyUnit<Unit>(swizzled + s, linearIn + l);
                else
                    copyUnit<Unit>(linear + l, swizzledIn + s);
                xPart = ((xPart | ~xBits) + 1) & xBits;
            }
        }
    }
}

template <bool Swizzle>
bool convertFast(uint32_t unit, uint32_t w, uint32_t h, uint8_t* linear, const uint8_t* linearIn, uint32_t pitch,
                 uint8_t* swizzled, const uint8_t* swizzledIn)
{
    if ((w & (w - 1)) || (h & (h - 1)))
        return false;
    switch (unit)
    {
    case 4: convertPow2<4, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    case 8: convertPow2<8, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    case 16: convertPow2<16, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    default: return false;
    }
}

}

void swizzleLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch,
                  void* dst)
{
    const uint32_t w = levelUnits(format, width, level), h = levelUnits(format, height, level);
    const uint32_t unit = unitBytes(format);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint8_t* out = static_cast<uint8_t*>(dst);
    if (convertFast<true>(unit, w, h, nullptr, in, pitch, out, nullptr))
        return;
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint8_t* row = in + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x)
            memcpy(out + size_t(swizzleIndex(x, y, w, h)) * unit, row + size_t(x) * unit, unit);
    }
}

void unswizzleLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, void* dst,
                    uint32_t pitch)
{
    const uint32_t w = levelUnits(format, width, level), h = levelUnits(format, height, level);
    const uint32_t unit = unitBytes(format);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint8_t* out = static_cast<uint8_t*>(dst);
    if (convertFast<false>(unit, w, h, out, nullptr, pitch, nullptr, in))
        return;
    for (uint32_t y = 0; y < h; ++y)
    {
        uint8_t* row = out + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x)
            memcpy(row + size_t(x) * unit, in + size_t(swizzleIndex(x, y, w, h)) * unit, unit);
    }
}

namespace
{

inline uint32_t rgb565(uint16_t c)
{
    const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return ((r << 3) | (r >> 2)) | ((g << 2) | (g >> 4)) << 8 | ((b << 3) | (b >> 2)) << 16;
}

inline uint32_t mix(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb, uint32_t d)
{
    uint32_t out = 0;
    for (uint32_t shift = 0; shift < 24; shift += 8)
        out |= ((((a >> shift) & 255) * wa + ((b >> shift) & 255) * wb) / d) << shift;
    return out;
}

// Colours of a BC1 colour block (alpha set); 3-colour mode with transparent black only when allowed.
void blockColors(const uint8_t* block, bool threeColor, uint32_t colors[4])
{
    const uint16_t c0 = uint16_t(block[0] | block[1] << 8), c1 = uint16_t(block[2] | block[3] << 8);
    const uint32_t a = rgb565(c0), b = rgb565(c1);
    colors[0] = a | 0xff000000u;
    colors[1] = b | 0xff000000u;
    if (c0 > c1 || !threeColor)
    {
        colors[2] = mix(a, b, 2, 1, 3) | 0xff000000u;
        colors[3] = mix(a, b, 1, 2, 3) | 0xff000000u;
    }
    else
    {
        colors[2] = mix(a, b, 1, 1, 2) | 0xff000000u;
        colors[3] = 0;
    }
}

// Alpha of pixel i (0..15) of a BC3 alpha block: two endpoints and 3-bit indices.
uint32_t bc3Alpha(const uint8_t* block, uint32_t i)
{
    const uint32_t a0 = block[0], a1 = block[1];
    const uint64_t bits = uint64_t(block[2]) | uint64_t(block[3]) << 8 | uint64_t(block[4]) << 16
                        | uint64_t(block[5]) << 24 | uint64_t(block[6]) << 32 | uint64_t(block[7]) << 40;
    const uint32_t index = uint32_t(bits >> (3 * i)) & 7;
    if (index == 0)
        return a0;
    if (index == 1)
        return a1;
    if (a0 > a1)
        return ((8 - index) * a0 + (index - 1) * a1) / 7;
    if (index == 6)
        return 0;
    if (index == 7)
        return 255;
    return ((6 - index) * a0 + (index - 1) * a1) / 5;
}

}

void decodeLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch,
                 uint32_t* rgba)
{
    const uint32_t w = levelDim(width, level), h = levelDim(height, level);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    if (format == FormatARGB8888)
    {
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint8_t* row = in + size_t(y) * pitch;
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint8_t* p = row + x * 4;
                rgba[size_t(y) * w + x] = uint32_t(p[2]) | uint32_t(p[1]) << 8 | uint32_t(p[0]) << 16 | uint32_t(p[3]) << 24;
            }
        }
        return;
    }
    if (!isBlock(format))
        return;
    const uint32_t bw = levelUnits(format, width, level), bh = levelUnits(format, height, level);
    for (uint32_t by = 0; by < bh; ++by)
    {
        for (uint32_t bx = 0; bx < bw; ++bx)
        {
            const uint8_t* block = in + size_t(by) * pitch + size_t(bx) * unitBytes(format);
            const uint8_t* color = format == FormatBC1 ? block : block + 8;
            uint32_t colors[4];
            blockColors(color, format == FormatBC1, colors);
            const uint32_t bits = uint32_t(color[4]) | uint32_t(color[5]) << 8 | uint32_t(color[6]) << 16
                                | uint32_t(color[7]) << 24;
            for (uint32_t py = 0; py < 4; ++py)
            {
                for (uint32_t px = 0; px < 4; ++px)
                {
                    const uint32_t x = bx * 4 + px, y = by * 4 + py;
                    if (x >= w || y >= h)
                        continue;
                    const uint32_t i = py * 4 + px;
                    uint32_t c = colors[(bits >> (2 * i)) & 3];
                    if (format == FormatBC2)
                    {
                        const uint32_t a4 = (block[i / 2] >> ((i & 1) * 4)) & 15;
                        c = (c & 0x00ffffffu) | (a4 * 17) << 24;
                    }
                    else if (format == FormatBC3)
                        c = (c & 0x00ffffffu) | bc3Alpha(block, i) << 24;
                    rgba[size_t(y) * w + x] = c;
                }
            }
        }
    }
}


uint8_t minAlpha(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch)
{
    const uint32_t w = levelDim(width, level), h = levelDim(height, level);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint32_t lowest = 255;
    if (format == FormatARGB8888)
    {
        for (uint32_t y = 0; y < h && lowest; ++y)
        {
            const uint8_t* row = in + size_t(y) * pitch;
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint32_t a = row[x * 4 + 3];
                if (a < lowest)
                {
                    lowest = a;
                    if (!lowest)
                        return 0;
                }
            }
        }
        return uint8_t(lowest);
    }
    if (!isBlock(format))
        return 0;
    const uint32_t bw = levelUnits(format, width, level), bh = levelUnits(format, height, level);
    if (format == FormatBC1)
    {
        for (uint32_t by = 0; by < bh; ++by)
        {
            const uint8_t* row = in + size_t(by) * pitch;
            const bool fullRow = by * 4 + 4 <= h;
            for (uint32_t bx = 0; bx < bw; ++bx)
            {
                const uint8_t* block = row + size_t(bx) * 8;
                const uint16_t c0 = uint16_t(block[0] | (block[1] << 8));
                const uint16_t c1 = uint16_t(block[2] | (block[3] << 8));
                if (c0 > c1)
                    continue; // 4-color opaque BC1 block: all 16 pixels have alpha 255
                const uint32_t bits = uint32_t(block[4]) | (uint32_t(block[5]) << 8)
                                    | (uint32_t(block[6]) << 16) | (uint32_t(block[7]) << 24);
                const uint32_t mask3 = bits & (bits >> 1) & 0x55555555u;
                if (!mask3)
                    continue;
                if (fullRow && bx * 4 + 4 <= w)
                    return 0;
                for (uint32_t i = 0; i < 16; ++i)
                {
                    if ((mask3 & (1u << (2 * i))) && bx * 4 + (i & 3) < w && by * 4 + (i >> 2) < h)
                        return 0;
                }
            }
        }
        return 255;
    }
    if (format == FormatBC2)
    {
        for (uint32_t by = 0; by < bh && lowest; ++by)
        {
            const uint8_t* row = in + size_t(by) * pitch;
            const bool fullRow = by * 4 + 4 <= h;
            for (uint32_t bx = 0; bx < bw && lowest; ++bx)
            {
                const uint8_t* block = row + size_t(bx) * 16;
                uint64_t a64;
                memcpy(&a64, block, 8);
                if (a64 == 0xffffffffffffffffULL)
                    continue;
                const bool fullBlock = fullRow && bx * 4 + 4 <= w;
                for (uint32_t i = 0; i < 16; ++i)
                {
                    if (!fullBlock && (bx * 4 + (i & 3) >= w || by * 4 + (i >> 2) >= h))
                        continue;
                    const uint32_t a = uint32_t((a64 >> (i * 4)) & 15u) * 17u;
                    if (a < lowest)
                    {
                        lowest = a;
                        if (!lowest)
                            return 0;
                    }
                }
            }
        }
        return uint8_t(lowest);
    }
    // FormatBC3: precompute 8-entry LUT once per block (and skip opaque blocks immediately when a0 > a1 && a1 >= lowest).
    for (uint32_t by = 0; by < bh && lowest; ++by)
    {
        const uint8_t* row = in + size_t(by) * pitch;
        const bool fullRow = by * 4 + 4 <= h;
        for (uint32_t bx = 0; bx < bw && lowest; ++bx)
        {
            const uint8_t* block = row + size_t(bx) * 16;
            const uint32_t a0 = block[0], a1 = block[1];
            if (a0 > a1 && a1 >= lowest)
                continue;
            uint8_t lut[8];
            lut[0] = uint8_t(a0);
            lut[1] = uint8_t(a1);
            if (a0 > a1)
            {
                lut[2] = uint8_t((6 * a0 + 1 * a1) / 7);
                lut[3] = uint8_t((5 * a0 + 2 * a1) / 7);
                lut[4] = uint8_t((4 * a0 + 3 * a1) / 7);
                lut[5] = uint8_t((3 * a0 + 4 * a1) / 7);
                lut[6] = uint8_t((2 * a0 + 5 * a1) / 7);
                lut[7] = uint8_t((1 * a0 + 6 * a1) / 7);
            }
            else
            {
                lut[2] = uint8_t((4 * a0 + 1 * a1) / 5);
                lut[3] = uint8_t((3 * a0 + 2 * a1) / 5);
                lut[4] = uint8_t((2 * a0 + 3 * a1) / 5);
                lut[5] = uint8_t((1 * a0 + 4 * a1) / 5);
                lut[6] = 0;
                lut[7] = 255;
            }
            uint64_t bits = uint64_t(block[2]) | (uint64_t(block[3]) << 8) | (uint64_t(block[4]) << 16)
                          | (uint64_t(block[5]) << 24) | (uint64_t(block[6]) << 32) | (uint64_t(block[7]) << 40);
            const bool fullBlock = fullRow && bx * 4 + 4 <= w;
            for (uint32_t i = 0; i < 16; ++i, bits >>= 3)
            {
                if (!fullBlock && (bx * 4 + (i & 3) >= w || by * 4 + (i >> 2) >= h))
                    continue;
                const uint32_t a = lut[bits & 7u];
                if (a < lowest)
                {
                    lowest = a;
                    if (!lowest)
                        return 0;
                }
            }
        }
    }
    return uint8_t(lowest);
}

}}
