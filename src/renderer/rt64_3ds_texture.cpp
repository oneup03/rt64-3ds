// Texture cache. Texels are read straight from RDRAM through the load
// parameters the interpreter recorded (no TMEM copy), decoded to a PICA
// format, tiled (8x8 Morton, rows flipped so v = 0 is the top texel row) and
// kept in linear memory keyed by their source and content.
#include "rt64_3ds_types.h"
#include "rt64_3ds_texture.h"
#include "rt64_3ds_texdecode.h"
#include "rt64_3ds.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace rt64_3ds {

namespace {

constexpr uint32_t kMaxLive = 320;
constexpr uint32_t kMaxBytes = 8u * 1024 * 1024;
// Linear memory the cache leaves the rest of the renderer: below it (or
// after a texture found no room at all) the textures not used for two
// frames go, whatever kMaxBytes allows. A game with a small linear heap
// (Dinosaur Planet's mods build had 5.4 MB left for textures) otherwise
// filled it and every new texture failed from then on.
constexpr uint32_t kLinearFloor = 512u * 1024;

}   // namespace

struct Entry {
    C3D_Tex tex{};
    uint32_t potw = 0, poth = 0, bytes = 0;
    uint32_t last_frame = 0, checked_frame = 0;
    uint32_t content = 0;
    // Every word of each eighth of the rows, hashed (TextureCache::get's
    // band_hash), and the eighth a recheck hashes next.
    uint32_t bands[8] = {};
    uint8_t next_band = 0;
    bool vram = false;          // tex.data is in VRAM
    bool vram_pending = false;  // a copy to VRAM waits for upload_pending
    uint32_t refused_window = 0;    // take_vram_refused's window it was last counted in
};

namespace {

// TextureCache::set_vram: how many copies go a frame.
constexpr size_t kMaxUploadsPerFrame = 8;
// make_vram_room's room, kept while nothing holds it for this many lists (a
// game that goes back to the target it was made for within that time finds
// it still there).
constexpr uint32_t kGrownFrames = 600;

inline uint8_t rb(const uint8_t* rdram, uint32_t a) { return rdram[(a & rt64_3ds::kRdramMask) ^ 3]; }
inline uint16_t rh(const uint8_t* rdram, uint32_t a) { return *(const uint16_t*)(rdram + ((a & 0xFFFFFE) ^ 2)); }
inline uint32_t rw(const uint8_t* rdram, uint32_t a) { return *(const uint32_t*)(rdram + (a & 0xFFFFFC)); }

uint32_t pot(uint32_t v) {
    uint32_t p = 8;
    while (p < v) p <<= 1;
    return p;
}

inline uint16_t ia_to_rgba5551(uint8_t i, uint8_t a) {
    uint16_t c = (uint16_t)(i >> 3);
    return (uint16_t)((c << 11) | (c << 6) | (c << 1) | (a ? 1 : 0));
}

// 8x8 Morton tiling of 16-bit texels, with the row flip.
void swizzle16(uint16_t* dst, const uint16_t* src, int w, int h) {
    int tilesX = w >> 3;
    for (int yd = 0; yd < h; yd++) {
        const uint16_t* row = src + (size_t)(h - 1 - yd) * w;
        uint16_t* tileRow = dst + (size_t)(yd >> 3) * tilesX * 64;
        unsigned my = ((yd & 1) << 1) | ((yd & 2) << 2) | ((yd & 4) << 3);
        for (int x = 0; x < w; x++) {
            tileRow[(x >> 3) * 64 + (my | (x & 1) | ((x & 2) << 1) | ((x & 4) << 2))] = row[x];
        }
    }
}

void swizzle32(uint32_t* dst, const uint32_t* src, int w, int h) {
    int tilesX = w >> 3;
    for (int yd = 0; yd < h; yd++) {
        const uint32_t* row = src + (size_t)(h - 1 - yd) * w;
        uint32_t* tileRow = dst + (size_t)(yd >> 3) * tilesX * 64;
        unsigned my = ((yd & 1) << 1) | ((yd & 2) << 2) | ((yd & 4) << 3);
        for (int x = 0; x < w; x++) {
            tileRow[(x >> 3) * 64 + (my | (x & 1) | ((x & 2) << 1) | ((x & 4) << 2))] = row[x];
        }
    }
}

// Two texels as one, for a texture made at half the size (decode_into, short
// of memory). RGBA5551: of an opaque and a clear one, the opaque one (no dark
// fringe round cut-outs); else the channels' mean. RGBA8 and LA8: each byte's.
inline uint16_t mean5551(uint16_t a, uint16_t b) {
    if ((a ^ b) & 1) return (a & 1) ? a : b;
    const uint16_t r = (uint16_t)((((a >> 11) & 31) + ((b >> 11) & 31)) >> 1);
    const uint16_t g = (uint16_t)((((a >> 6) & 31) + ((b >> 6) & 31)) >> 1);
    const uint16_t bl = (uint16_t)((((a >> 1) & 31) + ((b >> 1) & 31)) >> 1);
    return (uint16_t)((r << 11) | (g << 6) | (bl << 1) | (a & 1));
}
inline uint16_t mean88(uint16_t a, uint16_t b) {
    return (uint16_t)(((((a >> 8) + (b >> 8)) >> 1) << 8) | (((a & 0xFF) + (b & 0xFF)) >> 1));
}
inline uint32_t mean8888(uint32_t a, uint32_t b) {
    return ((a >> 1) & 0x7F7F7F7Fu) + ((b >> 1) & 0x7F7F7F7Fu) + (a & b & 0x01010101u);
}

// A w x h stage halved in place along its longer side; w and h become the
// new size. Each output texel sits at or before the two it is made from.
template <typename T, typename Mean>
void halve_stage(T* s, uint32_t& w, uint32_t& h, Mean mean) {
    if (w >= h) {
        const uint32_t nw = w / 2;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < nw; x++) s[y * nw + x] = mean(s[y * w + 2 * x], s[y * w + 2 * x + 1]);
        w = nw;
    }
    else {
        const uint32_t nh = h / 2;
        for (uint32_t y = 0; y < nh; y++)
            for (uint32_t x = 0; x < w; x++) s[y * w + x] = mean(s[2 * y * w + x], s[(2 * y + 1) * w + x]);
        h = nh;
    }
}

}   // namespace

struct TextureCache::Impl {
    std::unordered_map<uint64_t, Entry> map;
    std::vector<C3D_Tex> retired[3];
    uint32_t frame = 0;
    bool alloc_failed = false;      // a texture found no memory since the last end_frame
    uint32_t failures = 0;          // in all, for the log's first lines
    bool said_unfit = false;        // make_vram_room logged a target VRAM can't hold
    // set_vram: copies waiting for upload_pending (the entry's key, its
    // linear texels and the VRAM block for them), and the linear copies of
    // those queued at the last upload_pending.
    struct Upload { uint64_t key; void* src; void* dst; uint32_t bytes; };
    bool vram = false;
    uint32_t vram_reserve = 0;
    uint32_t vram_held = 0;         // set_vram_held
    uint32_t vram_grown = 0;        // make_vram_room's room (held and to come), 0 for none
    uint32_t grown_frame = 0;       // ... last asked for or wholly held
    uint32_t refuse_window = 1, refused_count = 0;   // take_vram_refused
    std::vector<Upload> pending;
    std::vector<void*> queued_src;
    uint32_t swept_frame = ~0u;
    std::vector<uint16_t> stage16;
    std::vector<uint32_t> stage32;
    // begin_list: the list's answers by key before the fingerprint, in an
    // open-addressed table (no allocation on the reading thread); a slot
    // whose gen is not memo_gen is free.
    static constexpr uint32_t kMemo = 512;
    struct Memo { uint64_t dkey = 0; uint32_t gen = 0; BoundTex b; };
    std::vector<Memo> memo;
    uint32_t memo_gen = 0;
    bool memo_on = false;
    // set_defer_decode: the textures waiting for decode_pending, their
    // descriptions moved onto `copies` (RDRAM's bytes, in its layout).
    struct Waiting {
        uint64_t key;
        uint32_t content, levels, rdram_addr;
        uint32_t bands[8];
        bool pal;
        TexDesc d;
        TexDesc mips[7];
        uint16_t tlut[256];
    };
    std::vector<Waiting> waiting;
    std::vector<uint8_t> copies;
};

TextureCache::TextureCache(const uint8_t* rdram) : impl_(new Impl()), rdram_(rdram) {}

BoundTex TextureCache::get(const TexDesc& d, const uint16_t* tlut, const TexDesc* mips) {
    BoundTex b;
    if (!d.valid || d.width == 0 || d.height == 0) return b;
    const uint32_t levels = (mipmaps_ && mips != nullptr && d.levels > 1) ? d.levels : 1;

    uint32_t bpp_shift = d.siz;                          // bytes per row = width << siz >> 1
    uint32_t row_bytes = ((uint32_t)d.width << bpp_shift) >> 1;
    if (row_bytes == 0) row_bytes = 1;
    // Key on where and how the texels are read, plus a fingerprint of 16
    // words from the texture's interior: games load textures into heap
    // blocks they free and reuse (DK64's animated torch flames move between
    // 4 KB blocks every few frames), so one address and format can hold a
    // different texture from one frame to the next. The fuller content hash
    // below still catches in-place edits the fingerprint misses, every
    // fourth frame.
    auto mix = [](uint64_t h, uint64_t v) {
        h ^= v;
        h *= 0xFF51AFD7ED558CCDull;
        return h ^ (h >> 33);
    };
    // The rows really read from RDRAM (TMEM may wrap: TexDesc::wrap_rows).
    const uint32_t rows_read = (d.wrap_rows != 0 && d.wrap_rows < d.height) ? d.wrap_rows : d.height;
    uint64_t dkey = mix(0, d.addr);
    dkey = mix(dkey, (uint64_t)d.fmt | ((uint64_t)d.siz << 4) | ((uint64_t)d.width << 8) | ((uint64_t)d.height << 24) | ((uint64_t)d.pitch << 40));
    dkey = mix(dkey, (uint64_t)d.tlut_hash | ((uint64_t)d.palette << 32) | ((uint64_t)d.nibble << 40) | ((uint64_t)d.block << 48) | ((uint64_t)d.tlut_mode << 56));
    if (d.block) dkey = mix(dkey, (uint64_t)d.dxt | ((uint64_t)d.load_word << 32));
    if (d.wrap_rows != 0) dkey = mix(dkey, d.wrap_rows);
    if (d.smooth) dkey = mix(dkey, 0x5E77);              // decoded its own way (TexDesc::smooth)
    for (uint32_t k = 1; k < levels; k++) dkey = mix(dkey, (uint64_t)mips[k - 1].addr | ((uint64_t)mips[k - 1].load_word << 32) | ((uint64_t)k << 48));
    // Asked for already in this list (begin_list): the same answer. Else
    // the free slot it will go in (none after 8 taken ones: not kept).
    Impl::Memo* memo = nullptr;
    if (impl_->memo_on) {
        const uint32_t mask = Impl::kMemo - 1;
        for (uint32_t i = (uint32_t)(dkey ^ (dkey >> 32)) & mask, n = 0; n < 8; i = (i + 1) & mask, n++) {
            Impl::Memo& m = impl_->memo[i];
            if (m.gen != impl_->memo_gen) { memo = &m; break; }
            if (m.dkey == dkey) return m.b;
        }
    }
    auto keep = [&](const BoundTex& r) {
        if (memo == nullptr) return;
        memo->dkey = dkey;
        memo->gen = impl_->memo_gen;
        memo->b = r;
        memo->b.fresh = false;
    };
    uint32_t fp = 2166136261u;
    for (uint32_t j = 0; j < 4; j++) {
        const uint32_t row = d.addr + (2 * j + 1) * rows_read / 8 * d.pitch;
        for (uint32_t i = 0; i < 4; i++) {
            fp ^= rw(rdram_, row + (2 * i + 1) * row_bytes / 8);
            fp *= 16777619u;
        }
    }
    const uint64_t key = mix(dkey, fp);
    auto content_hash = [&]() {
        // A fixed sample: up to 8 rows spread over the texture, up to 8 words
        // spread over each, plus the row's last word. A texture reloaded into
        // reused memory or animated in place changes far more than that;
        // hashing every fourth word cost up to ~9 ms a frame on the console.
        uint32_t h = 2166136261u;
        const uint32_t rows = rows_read < 8 ? rows_read : 8;
        const uint32_t words = (row_bytes + 3) / 4;
        const uint32_t cols = words < 8 ? words : 8;
        for (uint32_t i = 0; i < rows; i++) {
            uint32_t y = rows > 1 ? i * (rows_read - 1) / (rows - 1) : 0;
            uint32_t a = (d.addr + y * d.pitch) & ~3u;
            for (uint32_t j = 0; j < cols; j++) {
                uint32_t w = cols > 1 ? j * (words - 1) / (cols - 1) : 0;
                h ^= rw(rdram_, a + w * 4); h *= 16777619u;
            }
            h ^= rw(rdram_, (d.addr + y * d.pitch + row_bytes - 4) & ~3u); h *= 16777619u;
        }
        return h;
    };
    // Every word of one eighth of the rows. A recheck hashes the sample and
    // one eighth, in turn: a change the sample misses is found within eight
    // rechecks (~0.5 s), at an eighth of the texture's bytes each. The sample
    // alone kept a stale texture for good where every word it reads is the
    // same before and after (an Impact battle's sky of black space, decoded
    // while its tiles' memory held something else).
    auto band_hash = [&](uint32_t k) {
        uint32_t h = 2166136261u;
        for (uint32_t y = k * rows_read / 8, end = (k + 1) * rows_read / 8; y < end; y++) {
            const uint32_t first = (d.addr + y * d.pitch) & ~3u;
            const uint32_t last = (d.addr + y * d.pitch + row_bytes - 1) & ~3u;
            for (uint32_t a = first; a <= last; a += 4) { h ^= rw(rdram_, a); h *= 16777619u; }
        }
        return h;
    };

    auto it = impl_->map.find(key);
    if (it != impl_->map.end()) {
        Entry& e = it->second;
        // Re-hash every fourth frame, staggered by key, so a texture the game
        // rewrites in place is noticed within ~130 ms at a quarter of the cost.
        if (e.checked_frame != impl_->frame && ((impl_->frame + (uint32_t)(key >> 12)) & 3) == 0) {
            e.checked_frame = impl_->frame;
            const uint32_t band = e.next_band;
            e.next_band = (uint8_t)((band + 1) & 7);
            if (content_hash() != e.content || band_hash(band) != e.bands[band]) {
                // Rewritten in place: retire the old texture and decode again.
                impl_->retired[impl_->frame % 3].push_back(e.tex);
                if (e.vram) vram_bytes_ -= e.bytes;
                bytes_ -= e.bytes;
                live_--;
                impl_->map.erase(it);
                it = impl_->map.end();
            }
        }
        if (it != impl_->map.end()) {
            e.last_frame = impl_->frame;
            if (impl_->vram && !e.vram && !e.vram_pending) to_vram(key, e);
            b.tex = &e.tex;
            b.uscale = 1.0f / (float)e.potw;
            b.vscale = 1.0f / (float)e.poth;
            keep(b);
            return b;
        }
    }
    const uint32_t h = content_hash();
    uint32_t bands[8];
    for (uint32_t k = 0; k < 8; k++) bands[k] = band_hash(k);
    if (!defer_) {
        b = decode_into(key, h, bands, rdram_, d, tlut, mips, levels, d.addr);
        keep(b);
        return b;
    }

    // Deferred: copy the bytes each level's decode reads (texel_span) and
    // the palette. Asked for already in this list but past the memo's reach:
    // the same pending decode (a second one would be decoded for nothing).
    for (size_t i = 0; i < impl_->waiting.size(); i++) {
        if (impl_->waiting[i].key == key) {
            b.pending = (int32_t)i;
            b.uscale = 1.0f / (float)pot(d.width);
            b.vscale = 1.0f / (float)pot(d.height);
            keep(b);
            return b;
        }
    }
    Impl::Waiting& w = impl_->waiting.emplace_back();
    auto copy = [&](TexDesc& ld) {
        uint32_t lo, hi;
        texel_span(ld, lo, hi);
        const uint32_t at = (uint32_t)impl_->copies.size();
        impl_->copies.resize(at + (hi - lo));
        memcpy(impl_->copies.data() + at, rdram_ + lo, hi - lo);
        ld.addr = at + ((ld.addr & rt64_3ds::kRdramMask) - lo);
    };
    w.key = key;
    w.content = h;
    memcpy(w.bands, bands, sizeof(w.bands));
    w.levels = levels;
    w.rdram_addr = d.addr;
    w.d = d;
    copy(w.d);
    for (uint32_t k = 1; k < levels; k++) { w.mips[k - 1] = mips[k - 1]; copy(w.mips[k - 1]); }
    w.pal = tlut != nullptr;
    if (w.pal) memcpy(w.tlut, tlut, sizeof(w.tlut));
    b.pending = (int32_t)(impl_->waiting.size() - 1);
    b.uscale = 1.0f / (float)pot(d.width);
    b.vscale = 1.0f / (float)pot(d.height);
    keep(b);
    return b;
}

void TextureCache::begin_list() {
    if (impl_->memo.empty()) impl_->memo.resize(Impl::kMemo);
    if (++impl_->memo_gen == 0) {
        for (Impl::Memo& m : impl_->memo) m.gen = 0;
        impl_->memo_gen = 1;
    }
    impl_->memo_on = true;
}

void TextureCache::end_list() { impl_->memo_on = false; }

size_t TextureCache::decode_pending(std::vector<BoundTex>& out) {
    const size_t n = impl_->waiting.size();
    out.resize(n);
    for (size_t i = 0; i < n; i++) {
        const Impl::Waiting& w = impl_->waiting[i];
        out[i] = decode_into(w.key, w.content, w.bands, impl_->copies.data(), w.d, w.pal ? w.tlut : nullptr, w.levels > 1 ? w.mips : nullptr, w.levels, w.rdram_addr);
    }
    impl_->waiting.clear();
    impl_->copies.clear();
    return n;
}

BoundTex TextureCache::decode_into(uint64_t key, uint32_t h, const uint32_t* bands, const uint8_t* src, const TexDesc& d, const uint16_t* tlut,
                                   const TexDesc* mips, uint32_t levels, uint32_t rdram_addr) {
    BoundTex b;
    uint32_t potw = pot(d.width), poth = pot(d.height);
    bool wide = (d.fmt == 0 && d.siz == 3) || d.fmt == 3 || d.fmt == 4 || (d.fmt == 2 && d.tlut_mode == 3);
    // Intensity texels (r = g = b from the decoder) as LA8: L in the high
    // byte, A in the low one; the PICA samples (L, L, L, A), exactly what
    // RGBA8 held (set_compact_intensity).
    const bool la8 = compact_ && ((d.fmt == 3 && d.siz <= 2) || (d.fmt == 4 && d.siz <= 1) || (d.fmt == 2 && d.tlut_mode == 3 && d.siz <= 1));
    if (la8) wide = false;
    GPU_TEXCOLOR fmt = wide ? GPU_RGBA8 : la8 ? GPU_LA8 : GPU_RGBA5551;
    // Decodes a level into the stage, rows `stride` texels apart.
    auto decode_level = [&](const TexDesc& ld, uint32_t stride) {
        decode_texels(src, ld, tlut, [&](uint32_t xt, uint32_t y, bool have16, uint16_t p16, uint32_t r, uint32_t g, uint32_t bl, uint32_t a) {
            if (wide) impl_->stage32[y * stride + xt] = have16 ? rgba5551_to_rgba8(p16) : ((r << 24) | (g << 16) | (bl << 8) | a);
            else if (la8) impl_->stage16[y * stride + xt] = have16 ? (uint16_t)0xFFFF : (uint16_t)((r << 8) | a);
            else impl_->stage16[y * stride + xt] = have16 ? p16 : ia_to_rgba5551((uint8_t)r, (uint8_t)a);
        });
    };
    if (wide) impl_->stage32.assign(potw * poth, 0); else impl_->stage16.assign(potw * poth, 0);
    decode_level(d, potw);
    if (d.smooth && la8) {
        // The transparent texels at the letters' intensity (TexDesc::smooth).
        uint16_t top = 0;
        for (uint32_t y = 0; y < d.height; y++) for (uint32_t x = 0; x < d.width; x++) {
            const uint16_t t = impl_->stage16[y * potw + x];
            if ((t & 0xFF) != 0) top = std::max<uint16_t>(top, t & 0xFF00);
        }
        for (uint32_t y = 0; y < d.height; y++) for (uint32_t x = 0; x < d.width; x++) {
            uint16_t& t = impl_->stage16[y * potw + x];
            if ((t & 0xFF) == 0) t = top;
        }
    }
    for (uint32_t y = 0; y < d.height; y++) {
        // Pad the row to the POT width with the last texel (clamping looks right).
        for (uint32_t x = d.width; x < potw; x++) {
            if (wide) impl_->stage32[y * potw + x] = impl_->stage32[y * potw + d.width - 1];
            else impl_->stage16[y * potw + x] = impl_->stage16[y * potw + d.width - 1];
        }
    }
    for (uint32_t y = d.height; y < poth; y++) {
        if (wide) memcpy(&impl_->stage32[y * potw], &impl_->stage32[(d.height - 1) * potw], potw * 4);
        else memcpy(&impl_->stage16[y * potw], &impl_->stage16[(d.height - 1) * potw], potw * 2);
    }

    Entry e;
    // Short of linear memory (an Old 3DS late in a session), the texture at
    // half the size, then a quarter, before none: a draw without one samples
    // the white placeholder (Goemon's flat sky, a 640x240 image in 512 KB,
    // came out white). The coordinates stay in the full size's units
    // (uscale), so the smaller texture covers the same ground, coarser; its
    // mipmaps go.
    uint32_t tw = potw, th = poth, made_levels = levels;
    bool made = C3D_TexInitWithParams(&e.tex, nullptr, C3D_TexInitParams{ (u16)tw, (u16)th, (u8)(made_levels - 1), fmt, GPU_TEX_2D, false });
    for (int halving = 0; !made && halving < 2 && tw * th >= 128u * 128u; halving++) {
        if (wide) halve_stage(impl_->stage32.data(), tw, th, mean8888);
        else if (la8) halve_stage(impl_->stage16.data(), tw, th, mean88);
        else halve_stage(impl_->stage16.data(), tw, th, mean5551);
        made_levels = 1;
        made = C3D_TexInitWithParams(&e.tex, nullptr, C3D_TexInitParams{ (u16)tw, (u16)th, 0, fmt, GPU_TEX_2D, false });
    }
    if (!made || tw != potw || th != poth) {
        // The frame's end frees the unused ones (end_frame); the draw goes untextured meanwhile.
        impl_->alloc_failed = true;
        if (++impl_->failures <= 10 || (impl_->failures & 1023) == 0)
            fprintf(stderr, "rt64-3ds: C3D_TexInit %ux%u (%u levels) failed (%u so far; %u textures live, %u KB, linear free %lu KB)%s\n",
                    (unsigned)potw, (unsigned)poth, (unsigned)levels, (unsigned)impl_->failures, (unsigned)live_, (unsigned)(bytes_ >> 10),
                    (unsigned long)(linearSpaceFree() >> 10), !made ? "" : tw * th * 2 == potw * poth ? ", made at half the size" : ", made at a quarter of the size");
        if (!made) return b;
    }
    const uint32_t bytes = C3D_TexCalcTotalSize(e.tex.size, made_levels - 1);
    if (wide) swizzle32((uint32_t*)e.tex.data, impl_->stage32.data(), (int)tw, (int)th);
    else swizzle16((uint16_t*)e.tex.data, impl_->stage16.data(), (int)tw, (int)th);
    // Mipmaps: each level from the game's own (TexDesc::levels; the
    // interpreter checked each is exactly half the one before, so none
    // needs padding), after the base in the texture's memory.
    for (uint32_t k = 1; k < made_levels; k++) {
        const uint32_t lw = potw >> k, lh = poth >> k;
        decode_level(mips[k - 1], lw);
        void* dst = C3D_TexGetImagePtr(&e.tex, e.tex.data, (int)k, nullptr);
        if (wide) swizzle32((uint32_t*)dst, impl_->stage32.data(), (int)lw, (int)lh);
        else swizzle16((uint16_t*)dst, impl_->stage16.data(), (int)lw, (int)lh);
    }
    // The kernel's flush on this core (GSPGPU_FlushDataCache is a request to
    // the GSP module on core 1, which waits for that core).
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)e.tex.data, bytes);
    e.potw = potw; e.poth = poth; e.bytes = bytes; e.last_frame = impl_->frame; e.checked_frame = impl_->frame; e.content = h;
    memcpy(e.bands, bands, sizeof(e.bands));
    auto ins = impl_->map.emplace(key, e);
    if (ins.second) {
        uploads_++;
        live_++;
        bytes_ += bytes;
    }
    else {
        // Decoded twice (the same texture asked for again in one list past
        // the memo's reach, both decoded after the read): the first stays.
        C3D_TexDelete(&e.tex);
        static bool said = false;
        if (!said) { said = true; fprintf(stderr, "rt64-3ds: a texture was decoded twice in one list (the second copy freed)\n"); }
    }
    Entry& kept = ins.first->second;
    if (impl_->vram && !kept.vram && !kept.vram_pending) to_vram(key, kept);
    b.tex = &kept.tex;
    b.fresh = true;
    b.uscale = 1.0f / (float)potw;
    b.vscale = 1.0f / (float)poth;
    return b;
}

void TextureCache::end_frame() {
    uploads_ = 0;
    impl_->frame++;
    // Free textures retired three frames ago (the GPU is done with them).
    int slot = impl_->frame % 3;
    for (C3D_Tex& t : impl_->retired[slot]) C3D_TexDelete(&t);
    impl_->retired[slot].clear();
    const bool short_of_memory = impl_->alloc_failed || linearSpaceFree() < kLinearFloor;
    impl_->alloc_failed = false;
    if (live_ > kMaxLive || bytes_ > kMaxBytes || short_of_memory) {
        // Retire everything not used in the last 2 frames.
        for (auto it = impl_->map.begin(); it != impl_->map.end();) {
            if (it->second.last_frame + 2 < impl_->frame) {
                impl_->retired[slot].push_back(it->second.tex);
                if (it->second.vram) vram_bytes_ -= it->second.bytes;
                bytes_ -= it->second.bytes;
                live_--;
                it = impl_->map.erase(it);
            }
            else ++it;
        }
    }
    // make_vram_room's room goes once nothing has held it for a while: a
    // target that needed it replaced by a smaller one (Dinosaur Planet's
    // 640x480 front end, then 320x240 play) would otherwise keep the
    // difference from the textures for good. A game that swaps between two
    // sizes holds it all in the frame of each swap (the old target is freed
    // at the next frame start), so it stays.
    if (impl_->vram_grown <= impl_->vram_reserve) impl_->vram_grown = 0;   // nothing beyond the reserve
    else if (impl_->vram_held + kVramFloor >= impl_->vram_grown) impl_->grown_frame = impl_->frame;
    else if (impl_->frame - impl_->grown_frame > kGrownFrames) {
        const uint32_t was = vram_reserve();
        impl_->vram_grown = 0;
        fprintf(stderr, "rt64-3ds: VRAM kept for a render target, not all held for %u lists, goes back: textures keep %u KB free, not %u\n",
                (unsigned)kGrownFrames, (unsigned)(vram_reserve() / 1024), (unsigned)(was / 1024));
    }
}

uint32_t TextureCache::mipmapped() const {
    uint32_t n = 0;
    for (const auto& [key, e] : impl_->map) if (e.tex.maxLevel > 0) n++;
    return n;
}

void TextureCache::set_vram(bool on, uint32_t reserve) { impl_->vram = on; impl_->vram_reserve = reserve; }

void TextureCache::set_vram_held(uint32_t bytes) { impl_->vram_held = bytes; }

// The reserve (or make_vram_room's room, if larger) is for VRAM taken on
// demand, held or still to come: what is held comes off it. Tooie kept
// its 1.5 MB free on top of its 1 MB render target, and the textures had
// 147 KB of VRAM, then none once two more targets came.
uint32_t TextureCache::vram_reserve() const {
    const uint32_t room = std::max(impl_->vram_reserve, impl_->vram_grown);
    return room > impl_->vram_held + kVramFloor ? room - impl_->vram_held : kVramFloor;
}

uint32_t TextureCache::take_vram_refused() {
    const uint32_t n = impl_->refused_count;
    impl_->refused_count = 0;
    if (++impl_->refuse_window == 0) impl_->refuse_window = 1;
    return n;
}

void TextureCache::refused(Entry& e) {
    if (e.refused_window == impl_->refuse_window) return;
    e.refused_window = impl_->refuse_window;
    impl_->refused_count++;
}

// A texture's copy to VRAM, for the next upload_pending (texels stay where
// they are until it is queued). Short of room: textures in VRAM unused for
// a second make way (retired: freed three frames on), for a later turn.
void TextureCache::to_vram(uint64_t key, Entry& e) {
    if (vramSpaceFree() < vram_reserve() + e.bytes) { refused(e); sweep_vram(); return; }
    void* dst = vramAlloc(e.bytes);
    if (dst == nullptr) { refused(e); return; }
    impl_->pending.push_back(Impl::Upload{ key, e.tex.data, dst, e.bytes });
    e.vram_pending = true;
}

void TextureCache::sweep_vram() {
    if (impl_->swept_frame == impl_->frame) return;
    impl_->swept_frame = impl_->frame;
    const int slot = impl_->frame % 3;
    for (auto it = impl_->map.begin(); it != impl_->map.end();) {
        Entry& e = it->second;
        if (e.vram && e.last_frame + 30 < impl_->frame) {
            impl_->retired[slot].push_back(e.tex);
            vram_bytes_ -= e.bytes;
            bytes_ -= e.bytes;
            live_--;
            it = impl_->map.erase(it);
        }
        else ++it;
    }
}

void TextureCache::make_vram_room(uint32_t bytes) {
    // A target bigger than VRAM's free space and every texture there
    // together never fits: keeping that much free would only shut textures
    // out of VRAM for good (Dinosaur Planet's 640x480 front end asks for a
    // 1024x512 target, 4 MB with its depth, then plays at 320x240).
    if ((uint64_t)bytes > (uint64_t)vramSpaceFree() + vram_bytes_) {
        if (!impl_->said_unfit) {
            impl_->said_unfit = true;
            fprintf(stderr, "rt64-3ds: a render target of %u KB can't fit VRAM even without textures (%u KB free, %u KB of textures): textures stay\n",
                    (unsigned)(bytes / 1024), (unsigned)(vramSpaceFree() / 1024), (unsigned)(vram_bytes_ / 1024));
        }
        return;
    }
    // Room for it on top of what is held now, a replaced target included
    // (it is freed at the next frame start, but a game swapping between two
    // sizes needs both at each swap). Made, it holds that room and textures
    // are back to the floor (vram_reserve); end_frame lets go of room
    // nothing holds for kGrownFrames lists.
    const uint32_t want = impl_->vram_held + bytes + kVramFloor;
    if (impl_->vram_grown < want) impl_->vram_grown = want;
    impl_->grown_frame = impl_->frame;
    std::vector<std::pair<uint32_t, uint64_t>> old;     // last use, key
    for (const auto& [key, e] : impl_->map) {
        if (e.vram) old.push_back({ e.last_frame, key });    // retired textures live 3 frames on
    }
    std::sort(old.begin(), old.end());
    const int slot = impl_->frame % 3;
    uint32_t freed = 0;
    for (const auto& [last, key] : old) {
        if (freed >= bytes) break;
        auto it = impl_->map.find(key);
        Entry& e = it->second;
        impl_->retired[slot].push_back(e.tex);
        freed += e.bytes;
        vram_bytes_ -= e.bytes;
        bytes_ -= e.bytes;
        live_--;
        impl_->map.erase(it);
    }
    fprintf(stderr, "rt64-3ds: VRAM for a render target: %u KB of textures leave VRAM, %u KB kept free until it is made (%u KB held, %u KB of room in all)\n",
            (unsigned)(freed / 1024), (unsigned)(vram_reserve() / 1024), (unsigned)(impl_->vram_held / 1024),
            (unsigned)(std::max(impl_->vram_reserve, impl_->vram_grown) / 1024));
}

void TextureCache::upload_pending() {
    for (void* p : impl_->queued_src) linearFree(p);
    impl_->queued_src.clear();
    size_t n = 0;
    for (; n < impl_->pending.size() && n < kMaxUploadsPerFrame; n++) {
        const Impl::Upload& u = impl_->pending[n];
        auto it = impl_->map.find(u.key);
        if (it == impl_->map.end() || it->second.tex.data != u.src) {
            // Retired meanwhile (its retired copy frees the linear texels).
            vramFree(u.dst);
            continue;
        }
        // Raw copy (texture-copy mode, flags 8), as C3D_TexLoadImage does.
        C3D_SyncTextureCopy((u32*)u.src, 0, (u32*)u.dst, 0, u.bytes, 8);
        Entry& e = it->second;
        e.tex.data = u.dst;
        e.vram = true;
        e.vram_pending = false;
        vram_bytes_ += e.bytes;
        impl_->queued_src.push_back(u.src);
    }
    impl_->pending.erase(impl_->pending.begin(), impl_->pending.begin() + (ptrdiff_t)n);
}

}   // namespace rt64_3ds
