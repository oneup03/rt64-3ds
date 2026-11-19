// RDP texel decoding straight from RDRAM, shared by the texture cache and
// the host reference renderer. RDRAM is stored as 32-bit little-endian words
// (byte address a lives at a ^ 3, halfwords at a ^ 2).
#ifndef RT64_3DS_TEXDECODE_H
#define RT64_3DS_TEXDECODE_H

#include <cstdint>

#include "rt64_3ds_types.h"
#include "rt64_3ds_record.h"

namespace rt64_3ds {

inline uint8_t tex_rb(const uint8_t* rdram, uint32_t a) { return rdram[(a & kRdramMask) ^ 3]; }
inline uint16_t tex_rh(const uint8_t* rdram, uint32_t a) { return *(const uint16_t*)(rdram + ((a & kRdramMask & ~1u) ^ 2)); }
inline uint32_t tex_rw(const uint8_t* rdram, uint32_t a) { return *(const uint32_t*)(rdram + (a & kRdramMask & ~3u)); }

// Odd-row interleave: the sampler swaps the 32-bit halves of each TMEM word
// on odd tile rows; a block load swapped the words its own dxt counter
// called odd. Whether the load did, for tile row ty: sampled at the middle
// of the words the row's texels occupy, which is less than the tile's line
// when the texels do not fill it (Rare's mipmaps: the smaller levels share
// the base's line, side by side, and an 8x8 CI4 level's row is the first
// half of one word of its two).
inline uint32_t block_row_odd(const TexDesc& d, uint32_t ty) {
    const uint32_t row_words = d.pitch / 8;
    const uint32_t texel_bytes = (((uint32_t)d.nibble + d.width) * (4u << d.siz) + 7) / 8;
    const uint32_t texel_words = (texel_bytes + 7) / 8;
    const uint32_t mid = (texel_words < row_words ? texel_words : row_words) / 2;
    return (((uint32_t)d.load_word + ty * row_words + mid) * d.dxt >> 11) & 1;
}

// Calls sink(x, y, have16, p16, r, g, b, a) for every texel of the tile:
// have16 = the texel is an exact RGBA5551 value (RGBA16, CI with an RGBA16
// palette) in p16; otherwise r, g, b, a hold 8-bit channels.
template <class Sink>
void decode_texels(const uint8_t* rdram, const TexDesc& d, const uint16_t* pal, Sink&& sink) {
    const uint32_t swap_bytes = (d.siz == 3) ? 8 : 4;     // 32-bit texels sit in two TMEM halves
    for (uint32_t y = 0; y < d.height; y++) {
        // Rows past the end of TMEM read its start again (TexDesc::wrap_rows).
        const uint32_t ty = d.wrap_rows != 0 ? y % d.wrap_rows : y;
        const uint32_t row = d.addr + ty * d.pitch;
        // Rows where the load and the sampler disagree read swapped (dxt 0:
        // pre-interleaved data).
        uint32_t sw = 0;
        if (d.block && block_row_odd(d, ty) != (y & 1)) sw = swap_bytes;
        auto at = [&](uint32_t off) { return row + (off ^ sw); };
        for (uint32_t xt = 0; xt < d.width; xt++) {
            uint32_t x = xt + d.nibble;   // 4-bit formats may start mid-byte
            uint32_t r = 0, g = 0, bl = 0, a = 255;
            uint16_t p16 = 0;
            bool have16 = false;
            switch ((d.fmt << 2) | d.siz) {
                case (0 << 2) | 2: p16 = tex_rh(rdram, at(x * 2)); have16 = true; break;                 // RGBA16
                case (0 << 2) | 3: { uint32_t v = tex_rw(rdram, at(x * 4)); r = v >> 24; g = (v >> 16) & 0xFF; bl = (v >> 8) & 0xFF; a = v & 0xFF; break; }  // RGBA32
                case (2 << 2) | 0: {                                                                     // CI4
                    uint8_t byte = tex_rb(rdram, at(x / 2));
                    uint8_t idx = (x & 1) ? (byte & 0xF) : (byte >> 4);
                    idx |= (d.palette & 0xF) << 4;
                    p16 = pal ? pal[idx] : 0; have16 = true;
                    if (d.tlut_mode == 3) { have16 = false; r = g = bl = p16 >> 8; a = p16 & 0xFF; }
                    break;
                }
                case (2 << 2) | 1: {                                                                     // CI8
                    uint8_t idx = tex_rb(rdram, at(x));
                    p16 = pal ? pal[idx] : 0; have16 = true;
                    if (d.tlut_mode == 3) { have16 = false; r = g = bl = p16 >> 8; a = p16 & 0xFF; }
                    break;
                }
                case (3 << 2) | 0: {                                                                     // IA4
                    uint8_t byte = tex_rb(rdram, at(x / 2));
                    uint8_t v = (x & 1) ? (byte & 0xF) : (byte >> 4);
                    uint8_t i = (v >> 1) * 255 / 7;
                    r = g = bl = i; a = (v & 1) ? 255 : 0;
                    break;
                }
                case (3 << 2) | 1: {                                                                     // IA8
                    uint8_t v = tex_rb(rdram, at(x));
                    r = g = bl = (v >> 4) * 17; a = (v & 0xF) * 17;
                    break;
                }
                case (3 << 2) | 2: {                                                                     // IA16
                    uint16_t v = tex_rh(rdram, at(x * 2));
                    r = g = bl = v >> 8; a = v & 0xFF;
                    break;
                }
                case (4 << 2) | 0: {                                                                     // I4
                    uint8_t byte = tex_rb(rdram, at(x / 2));
                    uint8_t v = (x & 1) ? (byte & 0xF) : (byte >> 4);
                    r = g = bl = a = v * 17;
                    break;
                }
                case (4 << 2) | 1: {                                                                     // I8
                    uint8_t v = tex_rb(rdram, at(x));
                    r = g = bl = a = v;
                    break;
                }
                default:
                    p16 = 0xFFFF; have16 = true;
                    break;
            }
            sink(xt, y, have16, p16, r, g, bl, a);
        }
    }
}

inline uint32_t rgba5551_to_rgba8(uint16_t p) {   // 0xRRGGBBAA
    uint32_t r = ((p >> 11) & 31) * 255 / 31, g = ((p >> 6) & 31) * 255 / 31, b = ((p >> 1) & 31) * 255 / 31, a = (p & 1) ? 255 : 0;
    return (r << 24) | (g << 16) | (b << 8) | a;
}

// The RDRAM bytes decode_texels reads for d, as [lo, hi), both 4-aligned
// (a copy of them keeps RDRAM's word layout): its rows from d.addr, each up
// to its texels' bytes (and a 4-bit texture's first nibble) plus the odd-row
// swap.
inline void texel_span(const TexDesc& d, uint32_t& lo, uint32_t& hi) {
    const uint32_t addr = d.addr & kRdramMask;
    const uint32_t rows = (d.wrap_rows != 0 && d.wrap_rows < d.height) ? d.wrap_rows : d.height;
    const uint32_t bytes = ((((uint32_t)d.width + d.nibble) << d.siz) + 1) / 2;
    lo = addr & ~3u;
    hi = (addr + (rows > 0 ? rows - 1 : 0) * d.pitch + bytes + 8 + 3) & ~3u;
    if (hi > kRdramBytes) hi = kRdramBytes;
}

// Whole tile to 0xRRGGBBAA texels (width * height).
inline void decode_rgba8(const uint8_t* rdram, const TexDesc& d, const uint16_t* pal, uint32_t* out) {
    decode_texels(rdram, d, pal, [&](uint32_t x, uint32_t y, bool have16, uint16_t p16, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
        out[y * d.width + x] = have16 ? rgba5551_to_rgba8(p16) : ((r << 24) | (g << 16) | (b << 8) | a);
    });
}

}   // namespace rt64_3ds

#endif
