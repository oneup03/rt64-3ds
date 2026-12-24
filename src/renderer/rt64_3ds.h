// rt64-3ds public API: the renderer a game hands to N64ModernRuntime.
#ifndef RT64_3DS_H
#define RT64_3DS_H

#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "ultramodern/renderer_context.hpp"
#include "rt64_3ds_types.h"

namespace rt64_3ds {

// How a draw is placed in depth for the stereo pair. Mirrors the owner's RT64
// classification: world geometry gets the full shear + convergence shift,
// "infinity" draws (skies) only the shear, screen overlays none, HUD draws a
// fixed screen-relative offset. ViewModel is a first-person model drawn by a
// camera of its own at a scale of its own (RenderDesc::view_model_conv).
enum class StereoClass : uint8_t { None, World, Infinity, ScreenOverlay, Hud, HudBubble, Rect, ViewModel };
// Rect matches texture/fill rectangles drawn while the rule's group id is in
// force; Any, Perspective and Ortho keep matching triangles only, so existing
// rule tables are unchanged.
enum class ProjKind : uint8_t { Any, Perspective, Ortho, Rect };


// A rule matches a projection-group id range (gEXMatrixGroup ids) and a
// projection kind. The first matching rule wins.
struct StereoRule {
    uint32_t id_lo, id_hi;
    ProjKind kind;
    StereoClass cls;
};

// How auto-convergence finds and follows the nearest object. The defaults
// are DK64's: a chase camera always has ground close under it at the bottom
// of the frame, so that strip is left out, and the answer is smoothed hard.
struct AutoConvTuning {
    float region_bottom = 0.75f;    // the near statistic samples the frame down to here (fraction of its height)
    int history = 9;                // frames in the median filter (1..9)
    float approach = 0.25f;         // per-frame pull toward a nearer depth (the retreat is slower)
    float retreat = 0.05f;          // ... and toward a farther one
    float cut_ratio = 2.5f;         // this much nearer for 2 frames is a camera cut: jump there
    float ease_in = 0.14f, ease_out = 0.06f;   // convergence easing toward the target, nearer / farther
    float near_clamp = 4.0f;        // convergence never comes nearer than this (world units)
};

struct RenderDesc {
    const char* game_name = "";
    Gbi gbi = Gbi::F3DEX2;
    const StereoRule* rules = nullptr;
    size_t rule_count = 0;
    StereoClass unclassified_persp = StereoClass::None;
    StereoClass unclassified_ortho = StereoClass::Hud;
    uint32_t frame_head_proj_id = 0;        // the projection group set at every frame head
    uint32_t hud_id_lo = 0, hud_id_hi = 0;  // perspective draws in this id range are HUD
    uint32_t bubble_id_lo = 0;              // ... and from here up, the "bubble" HUD variant
    float hud_k_ortho = 2.75f, hud_k_bubble = 1.3f, hud_k_persp = 1.35799f;
    // StereoClass::ViewModel: a first-person model (Banjo-Tooie's Breegull
    // Blaster: Kazooie in Banjo's hands) drawn after the world by a camera of
    // its own, whose w is in that camera's units (0.5-1) and not the world's
    // (8 and up). As world geometry it sat 13 times the background's
    // separation out of the screen, whatever the convergence. It is shifted
    // as the world is, x += e * sep * (conv - w), with this convergence in its
    // own camera's units in place of the frame's: zero parallax at that w,
    // nearer parts out of the screen, farther ones into it. The depth grid's
    // blocks under its draws are left out of auto-convergence's statistic,
    // which read them as the world's nearest object and put the convergence
    // at the gun (the whole world then at the background's depth).
    // This is the default of Settings::view_model_conv_tenths, which the
    // frames use; view_model_row names its 3D page row (none: no row).
    float view_model_conv = 1.0f;
    const char* view_model_row = nullptr;
    // The 3D page's aiming eye row, by this label (nullptr: no row; settings.ini
    // aim_eye still applies). While the frame aims (a reticle, a view model)
    // the chosen eye sees the frame as the game drew it, the other taking the
    // whole of the eyes' difference: a first-person weapon and what it fires
    // line up with the crosshair there, as in the game, where with both eyes
    // shifted they line up in neither (Settings::aim_eye).
    const char* aim_eye_row = nullptr;
    // The game's frame, in N64 pixels (its framebuffer's size: DK64 320x240,
    // Banjo 292x216). It is placed as RT64 places it: see ScreenGeometry.
    uint32_t vi_width = 320, vi_height = 240;
    // Follow the VI (a game that switches between 240p and 480i with no
    // frame size of its own per VI width, as Star Wars Episode I: Racer
    // does): the frame's width is the VI's visible scanout (H_START's span
    // times X_SCALE, in framebuffer pixels), its height vi_height, or
    // vi_interlaced_height while the VI interlaces (serrate) a framebuffer
    // whose stride is two of its lines (each field every other line of a
    // frame twice as tall: shown as vi_height, only its top half was on the
    // screen). Off (the default): vi_width x vi_height; frame_sizes win.
    bool follow_vi = false;
    uint32_t vi_interlaced_height = 0;
    // The frame's display aspect (width / height, 4:3 = 1.3333): a frame of
    // any size is shown that wide at the screen's height (a 320x480 frame
    // as wide as a 320x240 one), its margins in its own units. 0 (the
    // default): square pixels.
    float display_aspect = 0.0f;
    // A game whose frame size changes while it runs (Dinosaur Planet: 320x240
    // in play, 640x480 for its title and menus, 384x192 once): the sizes it
    // uses. Each display list is then placed by the VI's width when it is
    // read (VI_WIDTH_REG, matched to one of these), scaled to the screen's
    // height as ever, and the depth grid's blocks grow with the frame
    // (ceil(w / 50) px); a list that changes the size gets no in-between.
    // None (the default): vi_width x vi_height throughout.
    struct FrameSize { uint16_t w, h; };
    const FrameSize* frame_sizes = nullptr;
    size_t frame_size_count = 0;
    // The game marks its HUD for the touch screen (include/rt64_3ds_gbi.h):
    // the Game page's HUD row (Settings::hud_on_bottom) puts those draws
    // there or leaves them on the top screen.
    bool hud_on_bottom_supported = false;
    // Drawn behind that HUD on the touch screen: 320x240 RGB565 pixels, the
    // top row first, left to right (the console's text still goes over it).
    // None (the default): black.
    const uint16_t* hud_bottom_background = nullptr;
    // The picture is handed over while the game runs instead
    // (rt64_3ds::set_bottom_background: one the game builds from its own
    // data), and shows only in the game frames whose list asks for it
    // (gEX3DSBottomBackground), black in the rest. Its memory (300 KB of
    // linear memory) is set aside at start.
    bool hud_bottom_background_at_run_time = false;
    const uint32_t* snapshot_buffers = nullptr;   // RDRAM addresses the game copies frames into
    size_t snapshot_count = 0;
    // Write the rendered depth back into the game's RDRAM depth buffer each
    // frame (N64 compressed format, sampled on a 4x4 grid): for games that
    // read depth on the CPU (DK64's camera wall avoidance).
    bool depth_to_rdram = false;
    // Opaque world-class draws that neither test nor write depth are
    // overlays drawn in front of the camera (DK64's fairy-camera film card):
    // give them the HUD's depth instead of their very near world parallax.
    // Blended depthless draws (DK64's blob shadows) stay in the world.
    bool depthless_world_is_hud = false;
    // Always take gSPBranchLessZ's branch, i.e. always the near model of a
    // level-of-detail pair: what the recomp frontends set (RT64's
    // enhancementConfig.f3dex.forceBranch).
    bool force_lod_branch = true;
    // Honour gSPCullDisplayList, as the RSP does: a list whose tested
    // vertices all lie off one side of the visible area (with a quarter of
    // the frame's width and height of slack for the eyes' shifts and the
    // in-betweens) ends there, and the object's draws and vertex transforms
    // are skipped. DK64 tests up to 40 objects a frame; Banjo never uses it.
    bool cull_dl = true;
    // The microcode does not clip at the near plane: what lies between the
    // eye and the near plane is drawn at the near plane's depth (a .NoN
    // microcode; RT64 turns the GPU's depth clip off). The renderer finds
    // that in the microcode's name (its data segment's "RSP Gfx ucode
    // F3DEX.NoN ..."), as RT64 does; this forces it.
    bool no_near_clip = false;
    // Draw colour images the game renders off screen (neither a presented
    // framebuffer nor the depth buffer) into GPU textures, and sample those
    // where the game loads textures from them: Banjo's jiggy transition and
    // picture puzzles render the world into such an image. Off, off-screen
    // draws are dropped (copies of the presented frame use the snapshot).
    bool render_to_texture = false;
    // With render_to_texture: the game draws its off-screen images anew in
    // every frame (Dinosaur Planet's shadow textures), so an in-between may
    // draw its own versions of them and a list drawing off screen keeps its
    // in-betweens. Off (the default) a list drawing off screen gets none,
    // since an image drawn once and sampled for many frames (Banjo's jiggy
    // transition) must not be redrawn by an in-between.
    bool inbetween_offscreen = false;
    // With render_to_texture and 3D on: a rectangle that lays an off-screen
    // image back over the frame takes, in the eyes, the depth of the
    // perspective triangles drawn into that image this frame (their mean
    // view distance), as a world draw there would. Banjo-Tooie's shadow is
    // Banjo's silhouette drawn into an image from the world camera, flat on
    // the ground, and laid over the frame by two rectangles, which as
    // rectangles sat on the screen plane. Off, such rectangles are
    // rectangles (Banjo's jiggy transition shows its image as a picture).
    bool offscreen_overlay_depth = false;
    // With render_to_texture: the RDRAM address of an off-screen image the
    // game draws a shadow into and darkens the frame with (0: none). A frame
    // that clears it, draws perspective triangles into it and lays it over
    // the frame with textured rectangles draws it in each eye's alpha
    // instead: the clear sets the eye's alpha to 0, the triangles set it to
    // the rectangles' primitive alpha where they pass the eye's depth test
    // (as recorded: Banjo-Tooie's silhouette, flat on the ground, is a
    // decal against the frame's depth), and the rectangles, a little wider,
    // scale the eye's colour by one minus that alpha. As an image the depth
    // test was lost (the shadow lay across a rock or a step in its way) and
    // in 3D it sat at one depth; in the eyes it is cut where the N64 cuts
    // it and lies where it falls. A frame that samples itself
    // (sample_drawn_frame) keeps the image.
    uint32_t shadow_mask_image = 0;
    // Frame interpolation: a world camera that jumps between two lists is a
    // scene cut (no in-between): a move of more than this many units that
    // is also ten times the move before it. The default suits the sibling
    // games' cameras; a fast-flying one (Dinosaur Planet's Cloudrunner
    // starting from rest) needs a higher floor, or its first move is a cut.
    float cut_min_jump = 5.0f;
    // The game's gEXSetViewMatrixFloat carries a floating world origin in its
    // translation (Dinosaur Planet: gWorldX/Z, moved 640 units at a time as
    // the player crosses map blocks, the camera and everything with it): a
    // list whose origin moved from the list before goes without in-betweens.
    // The camera-cut rule above misses a move made at speed (the Cloudrunner
    // flight), and an in-between then put the camera halfway between the two
    // origins, everything not interpolated with it 320 units off for a frame.
    bool view_float_origin = false;
    // Decals (ZMODE_DEC) pass within RT64's window instead of a fixed 0.0004
    // of depth: max(the coplanar tolerance at their depth, 0.0005 halved per
    // leading one of the N64 depth up to an eighth, and their own depth
    // change per pixel). Far away the fixed nudge took in surfaces a few
    // units apart: Dinosaur Planet's wall switch went black under the dark
    // decal on the wall behind it. Off by default.
    bool decal_window = false;
    // The game copies parts of the frame it is still drawing into small
    // images of its own (texture rectangles out of the colour image, after
    // drawing into it) and draws with those copies in the same frame
    // (Goemon's menu boxes: their rims are strips of the backdrop drawn just
    // before). On the N64 the copies read the frame from RDRAM, which
    // rt64-3ds never writes. On: images of another width than the frame are
    // drawn into GPU textures (as render_to_texture would), loads from the
    // frame being drawn sample a copy of it, and the frames that do this
    // draw each eye's draws up to the last such load a second time, into a
    // 256x512 texture (about 1 MB of VRAM, allocated at start). Frames that
    // don't pay nothing.
    bool sample_drawn_frame = false;
    AutoConvTuning autoconv{};

    // ---- Parity with the desktop fork's renderer for games that ask for it
    // (Goemon). Every default keeps the behaviour DK64 and Banjo were tuned on.
    //
    // RT64's rect.fixRectLR (on by default there): a rectangle whose right or
    // bottom edge ends within one pixel of the scissor's is extended to it.
    // Games draw full-screen rectangles to x = 319 under a 320-wide scissor;
    // extended, they cover the width and are stretched over the wide screen.
    bool fix_rect_lr = false;
    // Honour a fill of the whole depth buffer once the list has drawn on the
    // screen, for a game that draws a picture over a scene that way
    // (Banjo-Kazooie's photos in its ending and its picture puzzles: drawn
    // without it, the scene hides them). Off: every such fill is taken as the
    // frame's own clear, which the eyes get anyway. Smaller ones never count.
    bool mid_frame_depth_clear = false;
    // For a game whose frame the screen enlarges by a fraction (Banjo-Kazooie's
    // 216 rows, Banjo-Tooie's 228, on the screen's 240): lettering drawn with
    // point sampling (an intensity texture on a rectangle or an orthographic
    // triangle) is filtered instead. Point sampled, every ninth or so of its
    // rows and columns was drawn twice, and where that was a letter's soft
    // edge it showed as a block of grey on one side. At 1:1 (a 240-row frame)
    // leave it off.
    bool smooth_scaled_text = false;
    // Scissor edges (G_SETSCISSOR) within this many pixels of the frame's own
    // edges are taken as the frame's: the scissor then counts as covering the
    // width, and is opened to the wide screen. Goemon's files 22 and 23 set
    // (0,0)-(319,239). 0 takes them as they are.
    int scissor_edge_slack = 0;
    // Screen tints drawn as triangles: one screen-aligned quad, untextured or
    // with a texture that repeats both ways, covering the frame to within a
    // few pixels (Goemon's Impact battle flashes and smoke, a quad in front
    // of a perspective camera sized to the 4:3 frame), is stretched to cover
    // the wide screen and kept on the screen plane, as full-screen rectangles
    // are; a texture keeps its texel size (stereo's stretch_tint_quad).
    bool stretch_tint_quads = false;
    // Plain-origin rectangles of one run of rectangles (no triangles between
    // them, one colour image) that share their rows (uly, lry) and together
    // reach both edges of the frame are stretched over the wide screen like
    // one full-width rectangle: backdrops drawn as slices, or split where
    // their texture wraps (the desktop fork's merged widescreen detection).
    bool merge_rect_slices = false;
    // Infinity-class rectangles (backdrops at infinity) are scaled about the
    // frame's centre by 1 + their per-eye shift as a fraction of the half
    // width, so the shifted image still covers the screen in both eyes
    // instead of uncovering a strip at one edge (the desktop's skybox-rect
    // cover zoom).
    bool infinity_rect_cover_zoom = false;
    // HUD-class rectangles take the orthographic HUD's offset (hud_offset *
    // hud_k_ortho: scaled by the separation, clamped like it) instead of the
    // fixed offset scaled by the 3D slider alone, so 2D text and panels sit
    // at the same depth as the rest of the HUD.
    bool rect_hud_follows_separation = false;
    // Hud, HudBubble and HUD-rectangle shifts are rounded to whole screen
    // pixels (each eye's, symmetrically), so text samples the same texels in
    // both eyes.
    bool snap_hud_shift = false;
    // The projection group (gEXMatrixGroup id) of a HUD camera: perspective
    // HUD items drawn by a private camera the game's rules place as Hud.
    // When its full-width perspective draws outnumber the frame's full-width
    // world draws (a cutscene shot through a camera that passes the game's
    // HUD-camera test), it is the frame's world: its draws are placed as
    // World and its projection gives the depth terms. 0 = none.
    uint32_t hud_camera_id = 0;
    // How hud_camera_id becomes the world, as the desktop fork picks its
    // primary world (rt64_projection_processor.cpp): off, every draw of the
    // HUD camera is the world when its full-width draws outnumber the
    // world's. On, one projection instance is: of the full-width perspective
    // instances (DrawRecord::proj_inst) under the HUD camera or placed as
    // World, the one with the most triangles; if it is a HUD-camera instance,
    // only its draws are the world (and its projection the depth camera),
    // and the HUD camera's other instances (Goemon's menu panels next to the
    // curtain) stay HUD.
    bool primary_world_instance = false;
    // One depth scale for the world. A game may draw part of the world under
    // a second projection with a nearer near plane (Goemon's own model in
    // the closest camera zoom: near 15 against the world's 35, so the
    // model, nearer than 35, is not cut away), which leaves the depth buffer
    // holding two scales: the ground a little ahead of the camera, drawn
    // first, then hides the nearer model below a straight line. On, every
    // triangle draw under a World projection id (perspective, not
    // prim-depth) takes the depth of the frame's World projection with the
    // nearest near plane, from its distance (w): exact, as clipping already
    // happened at each draw's own near plane. The depth camera's terms
    // follow.
    bool unify_world_depth = false;
    // Rectangles that cover their scissor stay on the screen plane (off), or
    // take the HUD rectangles' shift like any other (on: the desktop gives
    // every non-skybox rectangle that shift; Goemon's panels drawn inside a
    // scissor of their own). Rectangles covering the whole frame stay on the
    // screen plane either way: a uniform full-screen tint or fade shows no
    // depth, and shifted it would bare a strip at one edge of each eye.
    bool covering_rects_hud = false;

    // ---- Performance.
    //
    // Triangles textured from tiles that LOADTILE cut out of one wider image
    // sample one texture of the whole image instead (its full width, and the
    // rows the last list that used it loaded), their texel coordinates moved
    // into it, so draws that differ only in which part of the image they
    // loaded become one draw. Goemon's sky cylinder loads a 32-texel column of
    // its panorama for each of up to 400 quads: the 280 sky draws of the
    // heaviest opening frame become one. Only where that samples the same
    // texels: TEXEL0 alone, 8- or 16-bit texels, the tile starting where the
    // load put it and every texel coordinate of the triangle inside the
    // loaded rectangle (no clamp, mask or mirror comes into play); anything
    // else samples its tile as before. Bilinear filtering at a tile's edge
    // then reads the image's true neighbour instead of the clamped edge.
    bool merge_image_tiles = false;
    // The GPU's share of a frame (the defaults are what DK64 and Banjo were
    // tuned with; each is also a settings.ini key, read at start, for A/B
    // tests on the console, where the frame line logs GPU ms per frame):
    // eye_color16: the eyes' colour buffers RGB565 instead of
    // RGBA8 (the N64's own framebuffer is 16-bit): half the colour traffic
    // of every draw, blend, clear, ghost pass and display transfer.
    // Snapshots follow the eye's format and so lose their alpha (sampled as
    // 1): games that copy the frame and need it (DK64) keep RGBA8.
    bool eye_color16 = false;
    // depth_to_rdram_every: with depth_to_rdram, write the
    // game's depth buffer every Nth game frame instead of every one. The
    // write fills the whole 320x240 buffer from the renderer's 8x8 grid
    // (about 2 ms a frame on a New 3DS, three times that at the Old clock,
    // on the renderer's core); the game then reads a depth up to N - 1
    // frames old, which DK64's camera and sun tests tolerate. The grid
    // itself, which the auto-convergence and the aim depth use, is read
    // every frame whatever this says. 1 by default; depth_to_rdram_every_old3ds
    // is the Old 3DS's value when above 0 (DK64 set 2
    // before depth_to_rdram_blocks).
    int depth_to_rdram_every = 1;
    int depth_to_rdram_every_old3ds = 0;
    // depth_to_rdram_blocks: only the first pixel of each 8x8 block is written
    // (a block is one value of the grid): 1200 stores for 76800 pixels, cheap
    // enough for every frame on an Old 3DS. For a game whose own sampling is
    // patched to read there (x & ~7, y & ~7); its other pixels stay as they
    // were.
    bool depth_to_rdram_blocks = false;
    // eye_depth16: 16-bit depth buffers for the eyes instead
    // of 24-bit depth + stencil (nothing uses stencil): half the depth
    // traffic. 65536 steps of z/w, against the N64's own 18-bit z.
    bool eye_depth16 = false;
    // intensity_textures16: I and IA textures (and CI ones
    // with an IA16 palette) as the PICA's 16-bit LA8 instead of RGBA8: the
    // same texels (L replicated into RGB, 8-bit alpha), half the size.
    bool intensity_textures16 = false;
    // fill_clear: a frame whose first draw into the eye is
    // a fill-mode rectangle covering it (the game's own clear, Goemon's
    // every frame) clears the eyes to its colour instead of drawing it: one
    // full screen of fragments less per eye, the same pixels.
    bool fill_clear = false;
    // double_eyes (gpu_double_eyes), with frame_interpolation: the
    // in-between frames get eye targets of their own (two more 240x400
    // colour + depth buffers: 1125 KB of VRAM at RGBA8/D16, taken last and
    // skipped when the VRAM is not there), and the game's frame of each
    // interpolated pair is recorded into a command buffer of its own while
    // the GPU still draws the in-between. Without it that frame's
    // C3D_FrameBegin waits for all of the in-between's GPU work (citro3d
    // has one command buffer and one GX queue run per frame) before a
    // single command is recorded: about one eye pair of GPU time a list on
    // the game's path. The in-between's draws go to the GPU as soon as they
    // are recorded (its targets are its own); only its display transfer
    // waits for the frame before it to be on the screen. The presenter
    // thread then queues the recorded frame (its draws run while the
    // in-between waits for its refresh) and its display transfer once the
    // in-between is on the screen.
    bool double_eyes = false;

    // early_drawn: the game hears a display list drawn (the RDP's
    // completion) as soon as the renderer has read it from RDRAM (when it
    // hears it parsed), not when the renderer is done with it. With frame
    // interpolation the renderer's waits for the screen (each frame of a
    // pair on a refresh of its own) then stay off the game's frame time: a
    // game that waits for the RDP before its next frame (Banjo's frame
    // limiter does, every frame) keeps its own pace, and its cutscenes keep
    // to their music. With depth_to_rdram the game hears it once the last
    // game frame's depth is in RDRAM, after the read and once the presenter
    // is done with that frame (the game must not run while it is written).
    bool early_drawn = false;

    // ---- Frame rate.
    //
    // Offer "60 interpolated" on the Frame rate row (Settings::frame_cap 2):
    // while the game asks for 30 frames a second (gEXSetRefreshRate), each
    // display list is drawn twice, first as an in-between frame halfway from
    // the list before (the desktop's high frame rate: RT64's matching and
    // interpolation of the transforms the game's patches tag with
    // gEXMatrixGroup), then as itself one refresh later. For games whose
    // patches tag their transforms for RT64's interpolation (Goemon).
    bool frame_interpolation = false;

    // The room for a list's deferred work when another core reads the list
    // (Settings::read_core: recomp3ds GameDesc::two_cores_read_on_game_core);
    // rt64_3ds_types.h has its parts.
    // The defaults take about 8.5 MB. A game whose ROM shares an Old 3DS's
    // heap sizes it from its lists: the log's "deferred room peaks" line
    // (log_level 2) gives each part's most in a list, its size and what a
    // full one lost. The platform's ROM placement counts it
    // (read_room_bytes).
    ReadRoom read_room;

    // ---- The aiming reticle, for the depth-aware crosshair.
    //
    // Textured rectangles (and with aim_texture_shapes, orthographic
    // triangles) whose texels hash to one of these (FNV-1a over the bytes
    // the tile load reads, as RDRAM holds them, and the palette entries of
    // a CI texture: rt64_3ds_dl.cpp hash_texture) are the game's aiming reticle:
    // placed at the depth under it (the aim sampler), as the desktop fork
    // finds its reticle by texture hash (Dinosaur Planet's moving 32x32
    // crosshair). settings.ini's dbg_aim_tex_log logs the hash, size
    // and format of every candidate (8..64 px, roughly square, and
    // orthographic triangles with a texture of 8..64 texels a side) to
    // collect them. None (the default): only DK64's quad heuristic under
    // first_person_scene(). set_aim_textures pauses the match.
    const uint64_t* aim_texture_hashes = nullptr;
    size_t aim_texture_count = 0;
    // The shapes of those textures, for a reticle drawn with triangles
    // (DK64's minigame crosshairs: orthographic quads of a 32x16 RGBA16 or a
    // 64x64 IA8 texture). Given, only a texture of one of these shapes is
    // hashed, a rectangle's or orthographic triangles': hashing every HUD
    // sprite's texels read up to 128 KB a frame in DK64. None: rectangles
    // alone, every candidate.
    const TexShape* aim_texture_shapes = nullptr;
    size_t aim_texture_shape_count = 0;
    // The 3D page's Crosshair row (Settings::crosshair_hud): off for a game
    // with no reticle the renderer places (Goemon), whose row would do
    // nothing.
    bool crosshair_row = true;
};

void set_render_desc(const RenderDesc& desc);
const RenderDesc& render_desc();
// The heap the list reader's room takes (RenderDesc::read_room).
size_t read_room_bytes(const ReadRoom& room);
// ScreenGeometry::make of render_desc()'s vi_width x vi_height (and display_aspect).
ScreenGeometry screen_geometry();

// The folder the renderer's one-shot input files (GFX_CAPTURE.TXT) and captures live in:
// the game's folder on the SD card, which the platform sets at start.
void set_data_dir(const char* dir);
void data_path(char* out, size_t size, const char* name);    // dir/name
FILE* data_fopen(const char* name, const char* mode);

// The ultramodern renderer callback. Runs on the runtime's gfx thread.
std::unique_ptr<ultramodern::renderer::RendererContext>
create_render_context(uint8_t* rdram, ultramodern::renderer::WindowHandle window_handle, bool developer_mode);

// Build-time choice for bring-up: a renderer that accepts every display list
// and draws nothing, for measuring the game's CPU cost without any GPU work.
std::unique_ptr<ultramodern::renderer::RendererContext>
create_null_render_context(uint8_t* rdram, ultramodern::renderer::WindowHandle window_handle, bool developer_mode);

// The desktop's stereo settings and units (DK64 defaults), plus the 3DS
// panel's gain: separation at full 3D slider = sep_slider * 0.002 * gain of
// the half screen width per eye (25 * 0.002 * 0.5 = 5 px each way).
struct Settings {
    // Set by the platform before the renderer starts: core 2 is not used
    // (an Old 3DS, or the Cores row testing one), so no core-1 helpers.
    bool no_core2 = false;
    // Set by the platform before the renderer starts: the core of the thread
    // that reads each display list (up to "parsed"), -1 the gfx thread. For
    // a game that waits on "parsed" every frame on a core faster than the
    // renderer's: the read runs there while the game waits, the rest of the
    // list on the gfx thread (send_dl).
    int read_core = -1;
    int read_priority = 0;            // the reader's thread priority, 0 the gfx thread's
    int sep_slider = 25;             // 0..300 (the desktop stops at 50), x0.002 = per-eye separation (fraction of half width)
    int convergence_hundredths = 600; // 10..2000, x0.2 = world units
    int hud_depth = 50;               // 0..100, 50 = screen plane
    // The crosshair (a draw classify_frame takes for the reticle): 0 at the
    // depth under it (dynamic, the default), 1 at the HUD's depth (hud_depth).
    int crosshair_hud = 0;
    // A view model's convergence (StereoClass::ViewModel), tenths of its
    // camera's units: the settings menu starts it at RenderDesc::
    // view_model_conv, settings.ini over that.
    int view_model_conv_tenths = 10;
    // The aiming eye (RenderDesc::aim_eye_row): 0 both (the eyes shifted
    // either way from the game's view), 1 left, 2 right (that eye unshifted
    // while the frame aims, the other shifted twice as far).
    int aim_eye = 0;
    bool auto_convergence = true;
    int comfort_target = 0;           // auto-convergence pop-out budget, thousandths of width (-20..30)
    bool hud_on_bottom = true;        // the HUD row (with RenderDesc::hud_on_bottom_supported): the touch screen
    // 2D at 800 px (the 3D page): while the 3D effect is off, the top screen
    // in its 800x240 mode, twice the columns, the 3D eyes' targets taken
    // together. Read each frame. wide_2d_unsupported: set by the platform on
    // an Old 2DS, whose screen has no such mode.
    int wide_2d = 0;
    bool wide_2d_unsupported = false;
    bool show_fps = true;
    // Ghost reduction, the desktop's anti-crosstalk range compression (only
    // while 3D is on): contrast squeezes each eye towards mid-grey, the black
    // floor lifts blacks. 100 and 0 are off.
    int ghost_contrast = 100;         // 50..100 percent
    int ghost_black_floor = 0;        // 0..20 percent
    float slider_gain = 0.5f;         // scales the desktop separation range down for the 3DS panel
    // Frame cap: 0 draws every frame the game sends; 1 draws at most 30 a
    // second while the game asks for more (gEXSetRefreshRate): every other
    // display list is passed over (see send_dl), the game and its audio run
    // on at their own rate and the screen keeps the last frame drawn.
    // 2 (RenderDesc::frame_interpolation only): 60 a second while the game
    // asks for 30, an interpolated frame between each two of the game's.
    int frame_cap = 0;
    // RenderDesc::double_eyes, as the game sets it unless settings.ini says
    // otherwise (read at start; off on an Old 3DS by default).
    int gpu_double_eyes = 0;
    // Debug keys (settings.ini dbg_*, hidden rows, read at start; 0 is off,
    // the normal behaviour): A/B switches and diagnostics for the console,
    // nothing a player needs. The platform's own are recomp3ds::DebugSettings.
    // docs/porting-a-game.md, "Files, switches and settings keys".
    int dbg_profile = 0;              // bit 0: the read profile per list (the clock read once per command: costly); bit 1: the game's functions sampled (recomp3ds game_profile.h)
    int dbg_screen_cull_off = 0;      // the screen cull off
    int dbg_screen_cull_pct = 0;      // its base slack in percent of the frame (0: the console's default)
    int dbg_interp_check = 0;         // each in-between's flat draws checked against their frames (costly)
    int dbg_no_scissor = 0;           // no scissor, to see draws a wrong clip would hide
    int dbg_frame_trace_from = 0, dbg_frame_trace_count = 0;   // a log line per replayed frame, count frames from `from`
    int dbg_draw_first = 0, dbg_draw_last = 0;                 // with last > 0: only draws first..last of every frame replayed
    int dbg_gpu_debug_from = 0, dbg_gpu_debug_count = 0, dbg_gpu_debug_sync = 1;   // the GPU debug mode (a sync per draw) for count frames from `from`
    int dbg_aim_tex_log = 0;          // every candidate reticle texture's hash logged once (aim_texture_hashes)
};
Settings& settings();

// Fed by the game's patches through host functions.
void set_first_person(bool on);
bool first_person_scene();
// A scene held at a set convergence: while set above 0, the convergence is
// exactly this many world units, manual or auto (auto convergence starts
// over when it ends), for a scene the measure gets wrong (DK64's bonus
// barrel games: the player's barrel cannon sits in the bottom strip it
// leaves out, and popped out of the screen). 0, the default: off.
void set_scene_convergence(float units);
float scene_convergence();
// RenderDesc::aim_texture_hashes matched (the default), or paused while a
// texture of the list is drawn as something else (DK64's race arrows are
// its minigame crosshair's frames).
void set_aim_textures(bool on);
bool aim_textures_on();

// The shift at infinity of the eye the frames shift furthest (a fraction of
// the half width, as StereoFrame::sep; twice it with an aiming eye,
// Settings::aim_eye), 0 while 3D is off: for a game
// that culls to its own view, the room its sides need for the eyes' shift
// (Banjo-Tooie widens its view by it). The renderer sets it each frame.
void set_stereo_separation(float sep);
float stereo_separation();
// The other half of that room. An eye moves a point by sep * (conv / w - 1)
// half widths (w the projection's, conv the convergence), so what is nearer
// than the convergence comes in from past the sides the further the nearer it
// is: a wall beside the camera, which a wider view alone does not keep. This
// is sep * conv (half widths times w): a point at x half widths, w away, shows
// in an eye only when |x| * w <= w * (1 + stereo_separation()) +
// stereo_near_reach(). A culling plane takes it as a distance outwards: this
// times the screen's half width per unit of w, times the plane's slant (the
// part of its unit normal across the view). 0 while 3D is off. What it and
// the separation keep is drawn for the sides alone, and costs the more the
// deeper the 3D: on Banjo-Kazooie 12% more triangles at a depth of 300, 35% in
// the worst view, 1% at 50.
void set_stereo_near_reach(float reach);
float stereo_near_reach();

// The game has freed an off-screen image's memory (render_to_texture; its
// RDRAM address): its texture's VRAM is given back once nothing has used it,
// or another image as wide, for ten seconds or so. Until then the next one as
// wide can take it over, so images shown one after the other don't look for
// VRAM each time. For images
// that come and go (Banjo-Kazooie's photos and puzzles); without this a
// texture stays until another image needs its place or its VRAM. Any thread.
void release_image(uint32_t addr);
uint32_t take_released_image();     // the renderer's: one released since, 0 for none

// Copy a region of the last finished frame (the left eye) into the game's
// RGBA16 framebuffer in RDRAM, for game code that reads pixels (DK64's fairy
// camera, Goemon's sepia photos in the ending). The rectangle is in N64
// pixels (the 4:3 area; the wide screen adds 40 px either side); fb_width is
// the framebuffer's width in pixels. Returns immediately; false when no
// frame is available - frames are kept only while keeping_frames(), from
// before the game takes its picture.
bool read_back_frame(uint8_t* rdram, uint32_t fb_addr, uint32_t fb_width, int x, int y, int w, int h);
// Keep finished frames for read_back_frame for the next `ms` milliseconds
// (a lease the game renews while a picture may come: Goemon's ending and
// credits). Each frame kept costs a display transfer and the frame's start
// waits for the GPU (no frame recorded while the one before still draws).
void keep_frames(int ms);
// In first person or within keep_frames' lease.
bool keeping_frames();

// Live progress of the gfx thread, for a watchdog on another thread: which
// frame and draw it is on. `dump_progress` writes the current draw's state
// to stderr (read racily; only meant for a hung GPU).
struct Progress {
    volatile uint32_t frames = 0;
    volatile uint32_t draw_index = 0, draw_count = 0;
    volatile uint32_t phase = 0;      // 0 idle, 1 interpreting, 2 frame begin, 3 replaying, 4 frame end
    volatile uint32_t blanked = 0;    // the game has the video blanked: it draws nothing by design (loads)
};
const Progress& progress();
void dump_progress();

struct FrameStats {
    float game_ms = 0, gfx_ms = 0, replay_ms = 0, audio_ms = 0;
    int draws = 0, tris = 0, tex_uploads = 0, combiner_fallbacks = 0;
    int dl_per_sec = 0;               // display lists received per second
    int late_frames = 0;              // gaps of more than 50 ms between display lists, last second
    float max_gap_ms = 0;             // the longest such gap, last second
    int game_fps = 0;                 // the rate the game asks for (gEXSetRefreshRate), 0 = not given
    int dl_skipped_per_sec = 0;       // of dl_per_sec, the lists the frame cap passed over (Settings::frame_cap)
    int presented_per_sec = 0;        // frames put on the screen, last second
    int inbetween_per_sec = 0;        // of those, interpolated in-between frames (Settings::frame_cap 2)
    int inbetween_dropped_per_sec = 0;// lists the game asked 30 for that got no in-between frame (late, unsafe, a cut)
    char inbetween_reasons[112] = ""; // ... by reason ("budget 12 cut 1")
};
const FrameStats& stats();
FrameStats& mutable_stats();   // for the renderer implementations

// Debugging: sleep this long after every display list (emulating console
// timing in the emulator).
void set_debug_gfx_delay_ms(int ms);

// The process is about to end: stop submitting GPU work.
void set_quitting();
// The same, then wait (on the calling thread) for the frame in flight and
// the GPU work already queued, under the lock the APT hooks take: the exit
// can then shut the GPU down at once (the platform's quick quit).
void wait_idle_for_exit();

// Hold the game: the renderer takes no display list while paused, so the
// game waits on its current one (a modal prompt). The top screen keeps the
// last frame.
void set_paused(bool paused);

// The touch screen (RenderDesc::hud_on_bottom_supported). On: the renderer
// draws the game's touch-screen spans there each game frame (the lists read
// from then on keep them off the eyes), over the background or black, with
// the fills and the console's text over them, and copies the image into the
// screen's framebuffer (only the strip of it that changed). Off: it stops;
// the console may write the framebuffer again once bottom_idle_ms() says
// the last copy is done (a copy queued in a frame reaches the screen within
// that frame's GPU work).
void set_bottom_screen(bool on);
// The console's framebuffer (240 px per column, RGB565, as libctru's
// console writes it), drawn with black see-through. The GPU reads it, so it
// is linear memory, and what the console wrote is out of the CPU's cache
// before note_bottom_console_changed says it changed.
void set_bottom_console(const uint16_t* console);
void note_bottom_console_changed();
// Rectangles drawn blended between the game's draws and the console's
// text: the touch buttons' see-through fills when the grid lies over the
// HUD (the console then writes only their labels). Touch-screen pixels, y
// down; count 0: none.
struct BottomFill {
    int16_t x, y, w, h;
    uint8_t rgba[4];
};
constexpr int kBottomFillsMax = 16;
void set_bottom_fills(const BottomFill* fills, int count);
// RenderDesc::hud_bottom_background_at_run_time: the picture behind the
// touch-screen HUD, 320x240 RGB565 pixels, the top row first, left to right
// (copied; nullptr: none). Any thread; the renderer takes it at the next
// game frame drawn there, a later one at most every few frames.
void set_bottom_background(const uint16_t* pixels);
// The touch screen needs a frame with the game's draws (its text, fills or
// picture changed under frames marked gEX3DSBottomUnchanged). Any thread.
bool bottom_wants_draws();
uint32_t bottom_idle_ms();     // since the last copy to the touch screen was queued (UINT32_MAX: none)

// Save the next frame for the host tools: its gfx task and RDRAM
// (gfx_task.bin) and what it rendered (gfx_frame.ppm), in the game's folder.
// A writer thread writes it while the game plays on; asked for while an
// earlier one is still being written, it is refused (capture_message says so).
void request_capture();
int capture_state();    // 0 none, 1 being written, 2 written, 3 failed, 4 refused
bool capture_pausing(); // one is being written by the renderer itself (no memory for a copy): no frame comes meanwhile
// The last capture event as one line for the touch screen ("Capture saved:
// gfx_task3.bin (11 s)", "Capture refused: ..."); *seq changes with each.
const char* capture_message(int* seq);
// Quitting: stop the capture writer between two requests, waiting up to
// timeout_ms for it; false if it is still busy (a stuck card).
bool capture_stop(int timeout_ms);
// The next `count` frames shown, as images (gfx_frame*.ppm), and this
// display list and the next with their RDRAM (gfx_task*.bin): the test
// scripts' CAPTURE command.
void request_frame_sequence(int count);
void request_capture_pair();

// A screenshot of what is on the screens: the top screen's eyes (the right
// one only when the frame was drawn in 3D) and the touch screen, as BMPs in
// the game's folder under screenshots/, numbered on from the highest
// there (never overwriting one) and then the date and time.
void request_screenshot();
int screenshot_state(); // 0 none, 1 being written, 2 written, 3 failed
const char* screenshot_name();      // the last one's name, without _top.bmp etc.

}   // namespace rt64_3ds

#endif
