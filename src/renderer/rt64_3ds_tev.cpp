// Combiner planner. Each RDP cycle computes (A - B) * C + D per channel; the
// PICA offers REPLACE, MODULATE, ADD, SUBTRACT, INTERPOLATE and
// MULTIPLY_ADD per stage with one constant colour per stage, plus one more
// the whole plan shares: the combiner buffer's colour, read as
// PREVIOUS_BUFFER while no stage updates the buffer. (PRIM - ENV) * TEXEL0
// + ENV, a common text and HUD combiner, needs both in one stage. Common
// forms map to one stage; the general form takes two (SUBTRACT then
// MULTIPLY_ADD on PREVIOUS). Sources the PICA lacks (noise, LOD fractions,
// key/convert constants) become constants. The buffer only reads as its
// colour from the second stage on (the first stage's PREVIOUS_BUFFER is
// zero), so a plan whose first stage needs it starts one stage later.
#include "rt64_3ds_tev.h"

#include <cstring>

namespace rt64_3ds {

namespace {

enum Src : uint8_t { S_COMBINED, S_TEX0, S_TEX1, S_PRIM, S_SHADE, S_ENV, S_ONE, S_ZERO,
                     S_COMBINED_A, S_TEX0_A, S_TEX1_A, S_PRIM_A, S_SHADE_A, S_ENV_A,
                     S_LODFRAC, S_PRIMLODFRAC, S_HALF };

Src map_rgb_a(uint32_t v) {   // A input
    switch (v) { case 0: return S_COMBINED; case 1: return S_TEX0; case 2: return S_TEX1; case 3: return S_PRIM; case 4: return S_SHADE;
                 case 5: return S_ENV; case 6: return S_ONE; case 7: return S_HALF; default: return S_ZERO; }
}
Src map_rgb_b(uint32_t v) {
    switch (v) { case 0: return S_COMBINED; case 1: return S_TEX0; case 2: return S_TEX1; case 3: return S_PRIM; case 4: return S_SHADE;
                 case 5: return S_ENV; case 6: return S_HALF; case 7: return S_HALF; default: return S_ZERO; }
}
Src map_rgb_c(uint32_t v) {
    switch (v) { case 0: return S_COMBINED; case 1: return S_TEX0; case 2: return S_TEX1; case 3: return S_PRIM; case 4: return S_SHADE;
                 case 5: return S_ENV; case 6: return S_HALF; case 7: return S_COMBINED_A; case 8: return S_TEX0_A; case 9: return S_TEX1_A;
                 case 10: return S_PRIM_A; case 11: return S_SHADE_A; case 12: return S_ENV_A; case 13: return S_LODFRAC;
                 case 14: return S_PRIMLODFRAC; case 15: return S_HALF; default: return S_ZERO; }
}
Src map_rgb_d(uint32_t v) {
    switch (v) { case 0: return S_COMBINED; case 1: return S_TEX0; case 2: return S_TEX1; case 3: return S_PRIM; case 4: return S_SHADE;
                 case 5: return S_ENV; case 6: return S_ONE; default: return S_ZERO; }
}
Src map_a_abd(uint32_t v) {
    switch (v) { case 0: return S_COMBINED_A; case 1: return S_TEX0_A; case 2: return S_TEX1_A; case 3: return S_PRIM_A; case 4: return S_SHADE_A;
                 case 5: return S_ENV_A; case 6: return S_ONE; default: return S_ZERO; }
}
Src map_a_c(uint32_t v) {
    switch (v) { case 0: return S_LODFRAC; case 1: return S_TEX0_A; case 2: return S_TEX1_A; case 3: return S_PRIM_A; case 4: return S_SHADE_A;
                 case 5: return S_ENV_A; case 6: return S_PRIMLODFRAC; default: return S_ZERO; }
}

bool is_const(Src s) { return s == S_PRIM || s == S_ENV || s == S_ONE || s == S_ZERO || s == S_PRIM_A || s == S_ENV_A || s == S_LODFRAC || s == S_PRIMLODFRAC || s == S_HALF; }

// Which constant colour a source needs (0 none, 1 prim, 2 env, 3 white, 4 black, 5 lod, 6 primlod, 7 half).
int const_id(Src s) {
    switch (s) { case S_PRIM: case S_PRIM_A: return 1; case S_ENV: case S_ENV_A: return 2; case S_ONE: return 3; case S_ZERO: return 4;
                 case S_LODFRAC: return 5; case S_PRIMLODFRAC: return 6; case S_HALF: return 7; default: return 0; }
}

struct Op {                       // one channel's operation on up to 3 sources
    GPU_COMBINEFUNC func;
    Src s[3];
    int n;
};

// Plans one channel of one cycle into 1 or 2 ops.
int plan_channel(Src a, Src b, Src c, Src d, Op* ops) {
    if (c == S_ZERO || a == b) {                     // result = d
        ops[0] = { GPU_REPLACE, { d, d, d }, 1 };
        return 1;
    }
    if (b == S_ZERO) {
        if (c == S_ONE && d == S_ZERO) { ops[0] = { GPU_REPLACE, { a, a, a }, 1 }; return 1; }
        if (d == S_ZERO) { ops[0] = { GPU_MODULATE, { a, c, c }, 2 }; return 1; }
        if (c == S_ONE) { ops[0] = { GPU_ADD, { a, d, d }, 2 }; return 1; }
        ops[0] = { GPU_MULTIPLY_ADD, { a, c, d }, 3 };
        return 1;
    }
    if (d == b) {                                    // (a - b) * c + b = lerp(b, a, c)
        ops[0] = { GPU_INTERPOLATE, { a, b, c }, 3 };
        return 1;
    }
    ops[0] = { GPU_SUBTRACT, { a, b, b }, 2 };
    if (d == S_ZERO) { ops[1] = { GPU_MODULATE, { S_COMBINED, c, c }, 2 }; }
    else { ops[1] = { GPU_MULTIPLY_ADD, { S_COMBINED, c, d }, 3 }; }
    return 2;
}

struct Consts { uint32_t prim, env, lod, primlod; };

uint32_t const_value(int id, const Consts& k) {
    switch (id) { case 1: return k.prim; case 2: return k.env; case 3: return 0xFFFFFFFFu; case 4: return 0x00000000u;
                  case 5: return k.lod; case 6: return k.primlod; case 7: return 0x80808080u; default: return 0; }
}

// A primitive or environment input whose value is all zero or all one in
// the channels it is read as becomes the plain ZERO or ONE: fewer constants
// per stage (often none), and simpler ops.
Src fold_const(Src s, bool alpha_channel, const Consts& k) {
    uint32_t v;
    bool alpha_part;
    switch (s) {
        case S_PRIM: v = k.prim; alpha_part = alpha_channel; break;
        case S_ENV: v = k.env; alpha_part = alpha_channel; break;
        case S_PRIM_A: v = k.prim; alpha_part = true; break;
        case S_ENV_A: v = k.env; alpha_part = true; break;
        default: return s;
    }
    const uint32_t part = alpha_part ? (v >> 24) : (v & 0x00FFFFFFu);
    if (part == 0) return S_ZERO;
    if (part == (alpha_part ? 0xFFu : 0x00FFFFFFu)) return S_ONE;
    return s;
}

GPU_TEVSRC tev_src(Src s, bool& alpha_operand) {
    alpha_operand = false;
    switch (s) {
        case S_COMBINED: return GPU_PREVIOUS;
        case S_COMBINED_A: alpha_operand = true; return GPU_PREVIOUS;
        case S_TEX0: return GPU_TEXTURE0;
        case S_TEX0_A: alpha_operand = true; return GPU_TEXTURE0;
        case S_TEX1: return GPU_TEXTURE1;
        case S_TEX1_A: alpha_operand = true; return GPU_TEXTURE1;
        case S_SHADE: return GPU_PRIMARY_COLOR;
        case S_SHADE_A: alpha_operand = true; return GPU_PRIMARY_COLOR;
        case S_PRIM_A: case S_ENV_A: alpha_operand = true; return GPU_CONSTANT;
        default: return GPU_CONSTANT;
    }
}

// A constant colour as the stages read it: the RGB part (an RGB operand
// reading colour) and the alpha part (an alpha operand, or an RGB operand
// reading alpha) can hold different colours' parts.
struct ConstSlot {
    bool has_rgb = false, has_a = false;
    uint32_t rgb = 0;
    uint8_t a = 0;
    bool fits(bool alpha, uint32_t v) const { return alpha ? (!has_a || a == (uint8_t)(v >> 24)) : (!has_rgb || rgb == (v & 0x00FFFFFFu)); }
    void take(bool alpha, uint32_t v) { if (alpha) { has_a = true; a = (uint8_t)(v >> 24); } else { has_rgb = true; rgb = v & 0x00FFFFFFu; } }
    uint32_t value() const { return rgb | ((uint32_t)a << 24); }
};

// Fills a stage from an rgb op and an alpha op (either may be null = pass
// PREVIOUS through). Each constant goes to the stage's constant, else to
// the plan's buffer colour; only when both hold other colours is it
// counted as a fallback (and reads the stage constant).
void build_stage(TevStage& st, const Op* rgb, const Op* alpha, const Consts& k, ConstSlot& buf, int& fallbacks) {
    ConstSlot own;
    auto place = [&](Src s, bool alpha_part) -> GPU_TEVSRC {
        uint32_t v = const_value(const_id(s), k);
        if (own.fits(alpha_part, v)) { own.take(alpha_part, v); return GPU_CONSTANT; }
        if (buf.fits(alpha_part, v)) { buf.take(alpha_part, v); return GPU_PREVIOUS_BUFFER; }
        fallbacks++;
        return GPU_CONSTANT;
    };

    for (int i = 0; i < 3; i++) {
        st.src_rgb[i] = GPU_PREVIOUS; st.op_rgb[i] = GPU_TEVOP_RGB_SRC_COLOR;
        st.src_a[i] = GPU_PREVIOUS; st.op_a[i] = GPU_TEVOP_A_SRC_ALPHA;
    }
    if (rgb) {
        st.func_rgb = rgb->func;
        for (int i = 0; i < rgb->n; i++) {
            bool ao;
            st.src_rgb[i] = tev_src(rgb->s[i], ao);
            st.op_rgb[i] = ao ? GPU_TEVOP_RGB_SRC_ALPHA : GPU_TEVOP_RGB_SRC_COLOR;
            if (st.src_rgb[i] == GPU_CONSTANT) st.src_rgb[i] = place(rgb->s[i], ao);
        }
    }
    else st.func_rgb = GPU_REPLACE;
    if (alpha) {
        st.func_a = alpha->func;
        for (int i = 0; i < alpha->n; i++) {
            bool ao;
            st.src_a[i] = tev_src(alpha->s[i], ao);
            st.op_a[i] = GPU_TEVOP_A_SRC_ALPHA;
            if (st.src_a[i] == GPU_CONSTANT) st.src_a[i] = place(alpha->s[i], true);
        }
    }
    else st.func_a = GPU_REPLACE;
    st.constant = own.value();
}

}   // namespace

void plan_tev(const DrawRecord& d, TevPlan& plan) {
    plan.stages = 0;
    plan.combiner_stages = 0;
    plan.buffer_color = 0;
    plan.fallbacks = 0;
    ConstSlot buf;
    Consts k;
    k.prim = (uint32_t)d.prim[0] | ((uint32_t)d.prim[1] << 8) | ((uint32_t)d.prim[2] << 16) | ((uint32_t)d.prim[3] << 24);
    k.env = (uint32_t)d.env[0] | ((uint32_t)d.env[1] << 8) | ((uint32_t)d.env[2] << 16) | ((uint32_t)d.env[3] << 24);
    k.lod = 0x00000000u;
    uint32_t pl = d.prim_lod_frac;
    k.primlod = pl | (pl << 8) | (pl << 16) | (pl << 24);

    uint32_t cyc = (d.othermode_h >> 20) & 3;
    if (cyc == 3) {
        // Fill mode: the fill colour (parked in prim). Rectangles in 1- and
        // 2-cycle mode go through the combiner like triangles.
        TevStage& st = plan.stage[plan.stages++];
        Op rgb = { GPU_REPLACE, { S_PRIM, S_PRIM, S_PRIM }, 1 }, a = { GPU_REPLACE, { S_PRIM_A, S_PRIM_A, S_PRIM_A }, 1 };
        build_stage(st, &rgb, &a, k, buf, plan.fallbacks);
        plan.combiner_stages = plan.stages;
        return;
    }
    if (cyc == 2) {   // copy: texel straight through
        TevStage& st = plan.stage[plan.stages++];
        Op rgb = { GPU_REPLACE, { S_TEX0, S_TEX0, S_TEX0 }, 1 }, a = { GPU_REPLACE, { S_TEX0_A, S_TEX0_A, S_TEX0_A }, 1 };
        build_stage(st, &rgb, &a, k, buf, plan.fallbacks);
        plan.combiner_stages = plan.stages;
        return;
    }

    uint32_t w0 = d.cc_w0, w1 = d.cc_w1;
    Src a0 = map_rgb_a((w0 >> 20) & 0xF), c0 = map_rgb_c((w0 >> 15) & 0x1F), Aa0 = map_a_abd((w0 >> 12) & 7), Ac0 = map_a_c((w0 >> 9) & 7);
    Src a1 = map_rgb_a((w0 >> 5) & 0xF), c1 = map_rgb_c(w0 & 0x1F);
    Src b0 = map_rgb_b((w1 >> 28) & 0xF), b1 = map_rgb_b((w1 >> 24) & 0xF);
    Src Aa1 = map_a_abd((w1 >> 21) & 7), Ac1 = map_a_c((w1 >> 18) & 7);
    Src d0 = map_rgb_d((w1 >> 15) & 7), Ab0 = map_a_abd((w1 >> 12) & 7), Ad0 = map_a_abd((w1 >> 9) & 7);
    Src d1 = map_rgb_d((w1 >> 6) & 7), Ab1 = map_a_abd((w1 >> 3) & 7), Ad1 = map_a_abd(w1 & 7);
    if (lod_trilerp(w0, w1, d.othermode_h)) {
        // The PICA blends the mip levels: TEXEL1 reads as TEXEL0, and the
        // lerp between them leaves TEXEL0.
        for (Src* s : { &a0, &b0, &c0, &d0, &Aa0, &Ab0, &Ac0, &Ad0 }) {
            if (*s == S_TEX1) *s = S_TEX0;
            else if (*s == S_TEX1_A) *s = S_TEX0_A;
        }
    }

    int cycles = (cyc == 1) ? 2 : 1;
    for (int cy = 0; cy < cycles; cy++) {
        Op rgb[2], alpha[2];
        auto fr = [&](Src s) { return fold_const(s, false, k); };
        auto fa = [&](Src s) { return fold_const(s, true, k); };
        int nr = plan_channel(fr(cy ? a1 : a0), fr(cy ? b1 : b0), fr(cy ? c1 : c0), fr(cy ? d1 : d0), rgb);
        int na = plan_channel(fa(cy ? Aa1 : Aa0), fa(cy ? Ab1 : Ab0), fa(cy ? Ac1 : Ac0), fa(cy ? Ad1 : Ad0), alpha);
        // In cycle 0 there is no PREVIOUS: a COMBINED input reads as zero on
        // real hardware; the PICA's stage-0 PREVIOUS is undefined, so map it
        // to the constant black.
        if (cy == 0) {
            for (int i = 0; i < nr; i++) for (int j = 0; j < rgb[i].n; j++) if (rgb[i].s[j] == S_COMBINED && i == 0) rgb[i].s[j] = S_ZERO;
            for (int i = 0; i < na; i++) for (int j = 0; j < alpha[i].n; j++) if (alpha[i].s[j] == S_COMBINED_A && i == 0) alpha[i].s[j] = S_ZERO;
        }
        int n = nr > na ? nr : na;
        for (int i = 0; i < n && plan.stages < 6; i++) {
            TevStage& st = plan.stage[plan.stages++];
            const Op* r = i < nr ? &rgb[i] : nullptr;
            const Op* a = i < na ? &alpha[i] : nullptr;
            // When one channel finishes early its later stages pass PREVIOUS.
            build_stage(st, r, a, k, buf, plan.fallbacks);
        }
    }

    // The first stage's PREVIOUS_BUFFER reads zero, not the buffer colour
    // (the buffer takes the colour one stage late): move the plan down a
    // stage behind one that does nothing the plan reads.
    auto reads_buffer = [](const TevStage& st) {
        for (int i = 0; i < 3; i++) if (st.src_rgb[i] == GPU_PREVIOUS_BUFFER || st.src_a[i] == GPU_PREVIOUS_BUFFER) return true;
        return false;
    };
    if (plan.stages > 0 && reads_buffer(plan.stage[0])) {
        if (plan.stages < 6) {
            for (int i = plan.stages; i > 0; i--) plan.stage[i] = plan.stage[i - 1];
            plan.stages++;
            TevStage& st = plan.stage[0];
            Op pass = { GPU_REPLACE, { S_SHADE, S_SHADE, S_SHADE }, 1 };
            Op pass_a = { GPU_REPLACE, { S_SHADE_A, S_SHADE_A, S_SHADE_A }, 1 };
            ConstSlot none;
            build_stage(st, &pass, &pass_a, k, none, plan.fallbacks);
        }
        else plan.fallbacks++;
    }

    plan.combiner_stages = plan.stages;

    // Fog: the blender mixes the fog colour by the shade alpha (fog factor).
    if ((d.geometry_mode & 0x00010000) && cycles == 2 && ((d.othermode_l >> 30) & 3) == 3 && ((d.othermode_l >> 26) & 3) == 2 && plan.stages < 6) {
        TevStage& st = plan.stage[plan.stages++];
        Op rgb = { GPU_INTERPOLATE, { S_PRIM, S_COMBINED, S_SHADE_A }, 3 };   // src0 * src2 + src1 * (1 - src2)
        Consts kf = k;
        kf.prim = (uint32_t)d.fog[0] | ((uint32_t)d.fog[1] << 8) | ((uint32_t)d.fog[2] << 16) | ((uint32_t)d.fog[3] << 24);
        build_stage(st, &rgb, nullptr, kf, buf, plan.fallbacks);
    }
    if (plan.stages == 0) {
        TevStage& st = plan.stage[plan.stages++];
        Op rgb = { GPU_REPLACE, { S_SHADE, S_SHADE, S_SHADE }, 1 }, a = { GPU_REPLACE, { S_SHADE_A, S_SHADE_A, S_SHADE_A }, 1 };
        build_stage(st, &rgb, &a, k, buf, plan.fallbacks);
    }

    // Blend factor: the PICA blends by the fragment's alpha, the blender
    // may use the fog colour's alpha (DK64's water and glass) or the shade
    // alpha instead. Put that factor in the output alpha when nothing
    // compares the combiner's alpha.
    const uint32_t l = d.othermode_l;
    const bool alpha_compared = (l & 3) != 0 || (l & 0x2000) != 0;
    if ((l & 0x4000) && !alpha_compared && plan.stages < 6) {
        auto sel = [&](int cy, int shift) { return (l >> (cy == 0 ? shift + 2 : shift)) & 3; };   // cycle 0 fields sit 2 bits higher
        auto is_blend_in_mem = [&](int cy) { return sel(cy, 28) == 0 && sel(cy, 20) == 1 && sel(cy, 16) == 0; };   // IN*A + MEM*(1-A)
        auto is_pass = [&](int cy) { return sel(cy, 28) == 0 && sel(cy, 24) == 3 && sel(cy, 20) == 0 && sel(cy, 16) == 2; };  // IN*0 + IN*1
        int src = -1;              // 0 fog alpha, 1 combiner alpha * fog alpha, 2 shade alpha
        int last = (cyc == 1) ? 1 : 0;
        if (is_blend_in_mem(last)) {
            uint32_t a = sel(last, 24);
            bool first_pass = (cyc != 1) || is_pass(0);
            bool first_in_a = (cyc == 1) && is_blend_in_mem(0) && sel(0, 24) == 0;
            if (a == 1 && first_pass) src = 0;
            else if (a == 1 && first_in_a) src = 1;
            else if (a == 2 && first_pass) src = 2;
        }
        // A constant blended over memory: P the fog or blend colour, M MEM,
        // B 1-A (Dinosaur Planet's fog haze, FOG * SHADE_A + MEM * (1 -
        // SHADE_A), drawn with a combiner that puts out white). The fragment
        // becomes that colour with the blender's A as its alpha; blended by
        // source alpha, the PICA gives the RDP's result. Without this the
        // combiner's white went on whole: white strips on the ground.
        auto is_const_in_mem = [&](int cy) { const uint32_t p = sel(cy, 28); return (p == 2 || p == 3) && sel(cy, 20) == 1 && sel(cy, 16) == 0; };
        const bool first_pass = (cyc != 1) || is_pass(0);
        if (src < 0 && is_const_in_mem(last) && first_pass && !(sel(last, 28) == 2 && sel(last, 24) == 1)) {
            const uint32_t p = sel(last, 28), a = sel(last, 24);
            TevStage& st = plan.stage[plan.stages++];
            Op rgb = { GPU_REPLACE, { S_PRIM, S_PRIM, S_PRIM }, 1 };
            Op op_a;
            if (a == 0) op_a = { GPU_REPLACE, { S_COMBINED_A, S_COMBINED_A, S_COMBINED_A }, 1 };      // the combiner's alpha
            else if (a == 1) op_a = { GPU_REPLACE, { S_PRIM_A, S_PRIM_A, S_PRIM_A }, 1 };        // the fog colour's
            else if (a == 2) op_a = { GPU_REPLACE, { S_SHADE_A, S_SHADE_A, S_SHADE_A }, 1 };     // shade (the fog factor under G_FOG)
            else op_a = { GPU_REPLACE, { S_ZERO, S_ZERO, S_ZERO }, 1 };
            Consts kf = k;   // the colour rides in the stage constant
            const uint8_t* c = p == 3 ? d.fog : d.blend;
            kf.prim = (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24);
            build_stage(st, &rgb, &op_a, kf, buf, plan.fallbacks);
        }
        else if (src >= 0) {
            TevStage& st = plan.stage[plan.stages++];
            Op rgb = { GPU_REPLACE, { S_COMBINED, S_COMBINED, S_COMBINED }, 1 };
            Op a;
            if (src == 0) a = { GPU_REPLACE, { S_PRIM_A, S_PRIM_A, S_PRIM_A }, 1 };
            else if (src == 1) a = { GPU_MODULATE, { S_COMBINED_A, S_PRIM_A, S_PRIM_A }, 2 };
            else a = { GPU_REPLACE, { S_SHADE_A, S_SHADE_A, S_SHADE_A }, 1 };
            Consts kf = k;   // the fog colour rides in the stage constant
            kf.prim = (uint32_t)d.fog[0] | ((uint32_t)d.fog[1] << 8) | ((uint32_t)d.fog[2] << 16) | ((uint32_t)d.fog[3] << 24);
            build_stage(st, &rgb, &a, kf, buf, plan.fallbacks);
        }
    }
    plan.buffer_color = buf.value();
}

unsigned red_textures(const DrawRecord& d) {
    unsigned m = 0;
    for (int t = 0; t < 2; t++) {
        const TexDesc& x = d.tex[t];
        if (x.valid && x.rtt >= 0 && x.siz == 1) m |= 1u << t;
    }
    return m;
}

void tev_read_red(TevPlan& plan, unsigned textures) {
    auto reads = [&](GPU_TEVSRC s) {
        return ((textures & 1) && s == GPU_TEXTURE0) || ((textures & 2) && s == GPU_TEXTURE1);
    };
    for (int k = 0; k < plan.stages; k++) {
        TevStage& st = plan.stage[k];
        for (int i = 0; i < 3; i++) {
            if (reads(st.src_rgb[i])) {
                const bool inverted = st.op_rgb[i] == GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR || st.op_rgb[i] == GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA;
                st.op_rgb[i] = inverted ? GPU_TEVOP_RGB_ONE_MINUS_SRC_R : GPU_TEVOP_RGB_SRC_R;
            }
            if (reads(st.src_a[i])) {
                const bool inverted = st.op_a[i] == GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA;
                st.op_a[i] = inverted ? GPU_TEVOP_A_ONE_MINUS_SRC_R : GPU_TEVOP_A_SRC_R;
            }
        }
    }
}

void apply_tev(const TevPlan& plan) {
    // The buffer colour is the plan's second constant: no stage writes the
    // buffer, so every PREVIOUS_BUFFER read returns it.
    C3D_TexEnvBufUpdate(C3D_Both, 0);
    C3D_TexEnvBufColor(plan.buffer_color);
    for (int i = 0; i < 6; i++) {
        C3D_TexEnv* env = C3D_GetTexEnv(i);
        if (i < plan.stages) {
            const TevStage& st = plan.stage[i];
            C3D_TexEnvInit(env);
            C3D_TexEnvSrc(env, C3D_RGB, st.src_rgb[0], st.src_rgb[1], st.src_rgb[2]);
            C3D_TexEnvSrc(env, C3D_Alpha, st.src_a[0], st.src_a[1], st.src_a[2]);
            C3D_TexEnvOpRgb(env, st.op_rgb[0], st.op_rgb[1], st.op_rgb[2]);
            C3D_TexEnvOpAlpha(env, st.op_a[0], st.op_a[1], st.op_a[2]);
            C3D_TexEnvFunc(env, C3D_RGB, st.func_rgb);
            C3D_TexEnvFunc(env, C3D_Alpha, st.func_a);
            C3D_TexEnvColor(env, st.constant);
        }
        else {
            C3D_TexEnvInit(env);
            C3D_TexEnvSrc(env, C3D_Both, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
            C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
        }
    }
}

}   // namespace rt64_3ds
