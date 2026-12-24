/* rt64-3ds display-list markers for a game's patches (3DS builds only).
 *
 * The game's own G_SPNOOP with a magic in its free 24 bits: the N64's
 * microcode and the desktop's RT64 skip it, rt64-3ds reads it. Include after
 * the game's gbi.h (G_SPNOOP is its microcode's).
 *
 * gEX3DSBottomScreen(gfx, dx, dy): the draws that follow go to the touch
 * screen (RenderDesc::hud_on_bottom_supported, while the player has the HUD
 * there), moved by dx, dy N64 pixels (-2048..2047), in the game's own
 * coordinates: the widescreen origins and alignments set for the top screen
 * do not apply there. gEX3DSTopScreen(gfx): back to the top screen. Spans
 * carry into the display lists called inside them and end with the list.
 *
 * gEX3DSBottomBackground(gfx): this frame's touch screen shows the picture
 * the game set with rt64_3ds::set_bottom_background behind its draws
 * (RenderDesc::hud_bottom_background_at_run_time); frames without it show
 * black there. Once anywhere in the frame's lists.
 *
 * gEX3DSBottomUnchanged(gfx): the touch screen keeps the image it has, and
 * the game leaves its touch-screen draws out of this frame's lists (any it
 * has are not drawn). Text, button fills or a picture that changed there
 * wait for a frame with the draws: rt64_3ds::bottom_wants_draws() is true
 * until one comes. Once anywhere in the frame's lists.
 *
 * gEX3DSFrameNotShown(gfx): the game will never swap this frame in (it skips
 * the swap): it is drawn, so what it draws off screen is there for later
 * frames, but neither screen changes, and no in-between frame is drawn
 * toward it or from it. Once anywhere in the frame's lists; read whether
 * or not the HUD is on the touch screen.
 *
 * gEX3DSFog(gfx, start, end): distance fog for this frame's world draws
 * (perspective triangles the stereo rules class as the world): from none
 * at view distance `start` they blend into what is behind them (the sky,
 * drawn first), wholly gone at `end`; in the units of the world projection's
 * w (the distance along the view axis times the projection's scale, which
 * need not be 1: Banjo-Tooie's is a half; 0..2^28-1). A game that cuts its
 * world off at a distance hides the edge with it: past `end` the sky shows
 * either way. Fills two commands at gfx (advance it by two); once anywhere
 * in the frame's lists.
 */
#ifndef RT64_3DS_GBI_H
#define RT64_3DS_GBI_H

#define RT64_3DS_MARKER_MAGIC 0x523344 /* "R3D" */
#define RT64_3DS_MARKER_BOTTOM 1
#define RT64_3DS_MARKER_TOP 2
#define RT64_3DS_MARKER_BACKGROUND 3
#define RT64_3DS_MARKER_NOT_SHOWN 4
#define RT64_3DS_MARKER_FOG_START 5
#define RT64_3DS_MARKER_FOG_END 6
#define RT64_3DS_MARKER_UNCHANGED 7

#define gEX3DSBottomScreen(pkt, dx, dy)                                                         \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds->words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;               \
        _g3ds->words.w1 = ((unsigned int)RT64_3DS_MARKER_BOTTOM << 28) |                        \
                          (((unsigned int)(dx) & 0xFFF) << 12) | ((unsigned int)(dy) & 0xFFF);  \
    }

#define gEX3DSTopScreen(pkt)                                                                    \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds->words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;               \
        _g3ds->words.w1 = (unsigned int)RT64_3DS_MARKER_TOP << 28;                              \
    }

#define gEX3DSBottomBackground(pkt)                                                             \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds->words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;               \
        _g3ds->words.w1 = (unsigned int)RT64_3DS_MARKER_BACKGROUND << 28;                       \
    }

#define gEX3DSBottomUnchanged(pkt)                                                              \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds->words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;               \
        _g3ds->words.w1 = (unsigned int)RT64_3DS_MARKER_UNCHANGED << 28;                        \
    }

#define gEX3DSFrameNotShown(pkt)                                                                \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds->words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;               \
        _g3ds->words.w1 = (unsigned int)RT64_3DS_MARKER_NOT_SHOWN << 28;                        \
    }

#define gEX3DSFog(pkt, start, end)                                                              \
    {                                                                                           \
        Gfx *_g3ds = (Gfx *)(pkt);                                                              \
        _g3ds[0].words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;             \
        _g3ds[0].words.w1 = ((unsigned int)RT64_3DS_MARKER_FOG_START << 28) |                   \
                            ((unsigned int)(start) & 0x0FFFFFFF);                               \
        _g3ds[1].words.w0 = ((unsigned int)G_SPNOOP << 24) | RT64_3DS_MARKER_MAGIC;             \
        _g3ds[1].words.w1 = ((unsigned int)RT64_3DS_MARKER_FOG_END << 28) |                     \
                            ((unsigned int)(end) & 0x0FFFFFFF);                                 \
    }

#endif
