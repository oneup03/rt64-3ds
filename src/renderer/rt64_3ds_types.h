// Small value types shared by the renderer, its interpreter and the host
// tools (no runtime headers).
#ifndef RT64_3DS_TYPES_H
#define RT64_3DS_TYPES_H

#include <cstdint>

namespace rt64_3ds {

// The game's display-list encoding: F3DEX2 (DK64) or F3DEX 1.x, the GBI1
// family (Banjo-Kazooie). The RDP commands are the same in both.
enum class Gbi : uint8_t { F3DEX2, F3DEX };

// A texture's shape as its tile describes it: texels across and down, the
// G_IM_FMT_ format and G_IM_SIZ_ size (RenderDesc::aim_texture_shapes).
struct TexShape { uint16_t width, height; uint8_t fmt, siz; };

// The room for a list's deferred work when another core reads the list
// (RenderDesc::read_room): the most of each part one list may use, made
// once (the reader writes on while the gfx thread reads it, so nothing may
// move). A full part loses: vertices loaded (a load not loaded), triangles
// and their runs (dropped), vertices output (dropped as a full vertex
// buffer drops them); full transforms or lights only move a load's
// transform into the read. These defaults take about 8.5 MB.
struct ReadRoom {
    uint32_t verts = 65536;         // vertices loaded, 48 bytes each
    uint32_t tris = 32768;          // triangles, 12
    uint32_t out = 65536;           // vertices output, 28
    uint32_t runs = 16384;          // runs of triangles under one draw and state, 40
    uint32_t transforms = 16384;    // the loads' transforms, 88
    uint32_t lights = 4096;         // their lighting, 244
};

// The RDRAM model's size (librecomp/addresses.hpp, RECOMP_MEM_SIZE_MB: 16 MB
// by default on the 3DS; a game with mods baked in above the 16 MB mark sets
// more, Dinosaur Planet 64): every RDRAM address the renderer takes from a
// display list or a tile load is masked to it. The host tools keep 16.
#ifndef RECOMP_MEM_SIZE_MB
#define RECOMP_MEM_SIZE_MB 16
#endif
constexpr uint32_t kRdramBytes = (uint32_t)RECOMP_MEM_SIZE_MB << 20;
// The mask that turns an N64 address into an offset: the power of two at or
// above the model (24 MB masked by 24 MB - 1 would clear bit 23 and alias
// everything above 8 MB onto the first 8 MB). A model that is not a power
// of two (80 MB: Dinosaur Planet with its mod) is bounded by kRdramBytes
// where a size is checked, and an address between the model and the mask's
// reach reads past the buffer, which no valid address does.
constexpr uint32_t rdram_pot(uint32_t v) { uint32_t p = 1u << 20; while (p < v) p <<= 1; return p; }
constexpr uint32_t kRdramMask = rdram_pot(kRdramBytes) - 1;

// Where the game's frame sits on the 400x240 top screen, as RT64 lays it out
// for any window: scaled uniformly to the screen's height, centred, and the
// widescreen margins beside it in the same N64 units (the game's patches
// widen their projection to the screen's 5:3 through
// recomp_get_target_aspect_ratio, and anchor HUD to the edges with gEX
// origins). DK64's 320x240 gives scale 1 and 40-pixel margins; Banjo's
// 292x216 scale 10/9 and 34-unit margins. A display aspect (RenderDesc::
// display_aspect) shows the frame that wide whatever its pixels: a 320x480
// frame at 4:3 has scale 1/2 down and 1 across.
struct ScreenGeometry {
    int w = 320, h = 240;          // the N64 frame, N64 pixels
    float scale = 1.0f;            // screen pixels per N64 pixel (down; across too with square pixels)
    float scale_x = 1.0f;          // ... across
    float x0 = 40.0f;              // N64 units from the screen's left edge to N64 x = 0
    float wide_w = 400.0f;         // N64 units across the whole screen: w + 2 * x0
    static ScreenGeometry make(int w, int h, float aspect = 0.0f) {
        ScreenGeometry g;
        g.w = w > 0 ? w : 320;
        g.h = h > 0 ? h : 240;
        g.scale = 240.0f / (float)g.h;
        const float shown_w = aspect * 240.0f < 400.0f ? aspect * 240.0f : 400.0f;
        g.scale_x = aspect > 0.0f ? shown_w / (float)g.w : g.scale;
        g.wide_w = 400.0f / g.scale_x;
        g.x0 = (g.wide_w - (float)g.w) * 0.5f;
        return g;
    }
    float screen_x(float n64_x) const { return (n64_x + x0) * scale_x; }
    float screen_y(float n64_y) const { return n64_y * scale; }
};

}   // namespace rt64_3ds

#endif
