// The settings menu on the touch screen. A tap of SELECT opens and closes it
// (holding SELECT takes a screenshot or a frame capture instead, the Game
// page's Hold SELECT row; see recomp3ds_run.cpp).
// While it is open the D-pad works it and the game does not see the D-pad:
// up/down chooses a row, left/right changes it (held to repeat); on the tab
// row at the top left/right changes the page. A tap chooses a tab or a row
// (values change with the D-pad only, which leaves the row's width to its
// label). Values go to <base>/settings.ini a second after the last change.
//
// The 3D page holds the stereo rows: the 3D slider sets the strength, these
// its shape (the owner's desktop settings, same units and defaults). The
// stick deadzones start the Controls page; C-Stick up and down, a row per
// button (its N64 button, the game's map by default) and the two touch
// buttons follow the game's rows there (an Old 3DS, with no C-Stick, ZL or
// ZR, has their rows in settings.ini only, and a game's
// MenuOption::new3ds_only rows); the game's own options (GameDesc::menu_options) go on
// the pages they name, and GameDesc::menu_defaults can change any row's
// default. A page with more rows than fit scrolls.
//
// With the runtime's mod system (RECOMP_STATIC_MODS), the Mods page lists
// the mods built into the executable once the game has started: an on/off
// row per mod (a baked code mod switches at once, nmr patch 0020), followed
// by the mod's options (applied at once). Their state is kept in
// settings.ini with everything else and handed to the runtime before the
// mods load (settings_apply_mods): the runtime's own mods.json and
// mod_config/ are never written on the 3DS (its writer thread is created
// before main and never runs). The game hears of a switch
// (GameDesc::on_mod_switched).
#include <3ds.h>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <algorithm>
#include <map>
#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

#include "rt64_3ds.h"
#include "recomp3ds.h"
#include "recomp3ds_internal.h"
#ifdef RECOMP_STATIC_MODS
#include "librecomp/mods.hpp"
#include "ultramodern/error_handling.hpp"
#endif

namespace {

using recomp3ds::MenuPage;

char g_path[160] = "";
bool g_open = false, g_dirty = false, g_redraw = true;
int g_page = 0;
int g_sel = -1;                         // row of the page, -1 = the tab row
int g_top = 0;                          // the page's first visible row

// Console layout (40 x 30 characters): the game's name on row 0 and the
// stats on row 2 belong to recomp3ds_run.cpp, as do the HOME prompt (rows
// 23-26) and the capture message (row 28).
constexpr int kHintRow = 4, kTabRow = 6, kFirstRow = 8, kRowStep = 2, kLastRow = 22;
constexpr int kSlots = 7;               // rows 8..20 visible; row 22 is the page's note
// A page with more rows scrolls: markers on the note's line (only the 3D
// page has a note, cut short of them when it scrolls) show there are more
// above or below, and tapping one scrolls.
constexpr int kMoreRow = kLastRow, kMoreUpCol = 22, kMoreDownCol = 32;
// Touch: a target is its text line and this many pixels either side, so a
// touch between two neighbouring targets hits neither.
constexpr int kTouchPad = 3;
// Contact must be gone this many updates (~60 a second) to count as lifted:
// the panel drops it for a frame now and then, which read as a second tap.
constexpr int kLiftFrames = 4;
// A row: the selection marker, the label, the value. Values change with the
// D-pad; a tap on a row selects it.
constexpr int kLabelWidth = 25, kValueWidth = 12;

const char* const kPageNames[recomp3ds::PageCount] = { "3D", "Controls", "Game", "Mods" };
int g_tab_col[recomp3ds::PageCount];

struct Row {
    const char* key;
    const char* label;
    int lo, hi;
    int* value;
    const char* const* names;       // shown instead of the number; stepping wraps
    bool tenths;                    // shown as n.n
    const char* suffix;             // after the number ("%")
    void (*on_change)(int value);
    int page, step;
    const char* zero_text;          // shown for 0 ("Off")
    // Rows kept elsewhere (the mods' state): not in settings.ini, and told
    // of changes with their context.
    bool no_save;
    void (*on_change_ctx)(void* ctx, int value);
    void* ctx;
    int def;                        // its default, before settings.ini (Reset controls)
    int min_on = 0;                 // MenuOption::min_on: past 0 (zero_text), from here
};
constexpr int kMaxRows = 160;
Row g_rows[kMaxRows];
int g_row_count = 0;

// Convergence is kept in hundredths (0.2 world units each) but shown and
// stepped in tenths like the desktop slider; auto-convergence is a bool.
int g_conv_tenths = 60;
int g_auto = 1;
const char* const kOffOn[] = { "off", "on" };
const char* const kCrosshairNames[] = { "Dynamic", "HUD depth" };
const char* const kAimEyeNames[] = { "Both", "Left", "Right" };

void apply_conv(int v) { rt64_3ds::settings().convergence_hundredths = v * 10; }
void apply_auto(int v) { rt64_3ds::settings().auto_convergence = v != 0; }

// The New 3DS CPU speed, to see how an Old 3DS would fare.
int g_dbg_old_clock = 0;    // dbg_old_clock: a New 3DS at the Old 3DS clock (268 MHz, no L2)
void apply_old_clock(int v) { recomp3ds::set_cpu_speed(v == 0); }

// An Old 3DS's layout on a New 3DS (read at start; recomp3ds_run.cpp):
// core 2 left unused, the game on core 1 and the rest on core 0, or the
// other way round. Auto: three cores on a New 3DS, and on an Old 3DS the
// game's own choice (GameDesc::two_cores_game_on_core0).
const char* const kCoresNames[] = { "Auto", "2, game on 1", "2, game on 0" };
int g_cores = 0;
// settings.ini only: the touch screen's game-thread shares and audio rows.
int g_debug_rows = 0;
// The Game page's Log level, how much goes to log.txt (log.cpp): the summary
// (1), on an Old 3DS (core 0 full) boot, warnings and exit only (0), unless a
// game or the file asks otherwise; 2 the stats line every second.
int g_log_level = 1;
const char* const kLogLevelNames[] = { "Warnings", "Summary", "Full" };
void apply_log_level(int v) { recomp3ds::log_set_level(v); }
// The game's HUD on the touch screen (RenderDesc::hud_on_bottom_supported:
// the game marks it) or on the top screen (rt64_3ds::Settings::hud_on_bottom).
bool g_hud_supported = false;
int g_hud_bottom = 1;
const char* const kHudNames[] = { "Top screen", "Touch screen" };
void apply_hud_bottom(int v) { rt64_3ds::settings().hud_on_bottom = v != 0; }

// Audio: Off skips the audio microcode, which the CPU runs here, and the DSP
// synthesizer's voices, for speed (an Old 3DS). High priority interrupts the
// game's code for its audio thread while the audio runs short (the runtime's
// preemption, recomp3ds_run.cpp's preempt_gate), which keeps the music at
// its tempo; Low priority never does, which on an Old 3DS is worth 4.5% of
// the frame rate in Banjo (each interruption costs ~0.4 ms there) for music
// up to 1.4% slow. Low by default on an Old 3DS, High on a New 3DS.
int g_audio_mode = 2;
const char* const kAudioNames[] = { "Off", "Low priority", "High priority" };
void apply_audio(int v) {
    recomp3ds::audio_set_enabled(v != 0);
    recomp3ds::audio_set_high_priority(v == 2);
}
// Where the game's voices are made (GameDesc::synth): the DSP (dsp_synth.h),
// or with settings.ini's audio_engine=0 the audio task (its microcode,
// interpreted on the CPU). 2 is the DSP on the console's own firmware
// (sdmc:/3ds/dspfirm.cdc, read at start) instead of OpenDSP's: no reverb.
// Not in the menu.
int g_audio_engine = 1;
const char* const kAudioEngineNames[] = { "RSP", "DSP", "DSP (console firmware)" };
void apply_audio_engine(int v) {
    recomp3ds::dsp_synth_set_enabled(v != 0);
    recomp3ds::audio_set_console_firmware(v == 2);
}

// The frame cap (rt64_3ds::Settings::frame_cap): the game's own rate, or at
// most 30 drawn frames a second while it asks for more (the game and its
// audio keep their rate; every other frame stays on the screen twice), or,
// for games that offer it (RenderDesc::frame_interpolation), 60 while the
// game asks for 30: an interpolated frame between each two of the game's
// ("60 interpolated"; the row is 12 columns wide).
const char* const kFrameCapNames[] = { "Game", "30 fps", "60 interp." };

// Where the ROM lives, set in settings.ini only (it takes effect at start,
// so the menu does not show it): 0 the game's choice for the console
// (GameDesc::rom_new3ds / rom_old3ds), 1 in memory, 2 from the SD card. A
// row on no page: loaded and saved, never drawn.
int g_rom_stream = 0;

// The Game page's Hold SELECT row (settings.ini's dbg_capture): what a
// SELECT hold saves, a screenshot, a frame capture for the host tools
// (gfx_task.bin, gfx_frame.ppm), or two in a row (gfx_task.bin and
// gfx_task1.bin, the frames one after the other: dl_test's DL_PREV, for an
// in-between).
int g_debug_capture = 0;
const char* const kSelectHoldNames[] = { "Screenshot", "Debug Capture", "Capture pair" };
recomp3ds::DebugSettings g_dbg;         // the platform's dbg_* keys (recomp3ds::debug_settings)

// Stick deadzones in percent of the travel.
int g_stick_dz = 5, g_cstick_dz = 20;
void apply_deadzones(int) { recomp3ds::input_set_deadzones(g_stick_dz, g_cstick_dz); }

// Whether pushing the C-Stick up presses C-Up (in many games first person,
// easy to hit while turning the camera), and down C-Down.
int g_cstick_up = 1, g_cstick_down = 1;
const char* const kCstickUpNames[] = { "Off", "C-Up" };
const char* const kCstickDownNames[] = { "Off", "C-Down" };
void apply_cstick_up(int v) { recomp3ds::input_set_cstick_up(v != 0); }
void apply_cstick_down(int v) { recomp3ds::input_set_cstick_down(v != 0); }

// The buttons' N64 buttons (recomp3ds::input_set_user_buttons), one row per
// 3DS button in input_mappable_key's order, each an index into
// kN64ChoiceButtons (the defaults: the game's own map, input_base_map). A
// button may press what another does.
int g_button_choice[recomp3ds::kMappableKeys] = {};
void apply_buttons(int) {
    uint16_t n64[recomp3ds::kMappableKeys];
    for (int i = 0; i < recomp3ds::kMappableKeys; i++) n64[i] = recomp3ds::kN64ChoiceButtons[g_button_choice[i]];
    recomp3ds::input_set_user_buttons(n64);
}
// The screens' brightness (gsp::Lcd, in the library's CIA template): 0
// leaves it to the system (the HOME Menu's setting), 1-5 are the system's
// own levels. Set again after the HOME Menu and sleep, which may put the
// system's back. Back to "System" from a level, the screen gets the
// system's level again: config block 0x00050001's second byte, the
// brightness the system set (cfg:s, in the CIA template; GSP reads the same
// block).
int g_brightness[2] = { 0, 0 };         // top, bottom
bool g_brightness_ours[2] = { false, false };   // a level of ours is on that screen
const char* const kBrightnessNames[] = { "System", "1", "2", "3", "4", "5" };
bool g_lcd_ready = false;
aptHookCookie g_lcd_cookie;
// Each screen's raw brightness before a level of ours went on (0: unread),
// for the exit when the config block can't be read.
u32 g_raw_before[2] = { 0, 0 };
// The system's brightness level (1-5), or 0 when it can't be read.
int system_brightness() {
    u8 blk[2] = {};
    if (R_FAILED(cfguInit())) return 0;
    const Result rc = CFG_GetConfigInfoBlk4(sizeof(blk), 0x00050001, blk);
    cfguExit();
    if (R_FAILED(rc) || blk[1] < 1 || blk[1] > 5) {
        fprintf(stderr, "recomp3ds: the system's brightness unread (rc %08lx, level %u): it returns at the HOME Menu or a restart\n", (unsigned long)rc, (unsigned)blk[1]);
        return 0;
    }
    return blk[1];
}
void set_brightness() {
    for (int s = 0; s < 2; s++) {
        if (g_brightness[s] <= 0) {
            // "System" after a level of ours: the system's again.
            if (!g_brightness_ours[s] || !g_lcd_ready) continue;
            const int level = system_brightness();
            if (level > 0) GSPLCD_SetBrightness(s == 0 ? GSPLCD_SCREEN_TOP : GSPLCD_SCREEN_BOTTOM, (u32)level);
            g_brightness_ours[s] = false;
            continue;
        }
        g_brightness_ours[s] = true;
        if (!g_lcd_ready) {
            if (R_FAILED(gspLcdInit())) { fprintf(stderr, "recomp3ds: gsp::Lcd unavailable: brightness stays the system's\n"); return; }
            g_lcd_ready = true;
            for (int i = 0; i < 2; i++) {
                if (R_FAILED(GSPLCD_GetBrightness(i == 0 ? GSPLCD_SCREEN_TOP : GSPLCD_SCREEN_BOTTOM, &g_raw_before[i]))) g_raw_before[i] = 0;
            }
            fprintf(stderr, "recomp3ds: brightness: the system's level %d (0: unread)\n", system_brightness());
            aptHook(&g_lcd_cookie, [](APT_HookType type, void*) {
                if (type == APTHOOK_ONRESTORE || type == APTHOOK_ONWAKEUP) set_brightness();
            }, nullptr);
        }
        GSPLCD_SetBrightness(s == 0 ? GSPLCD_SCREEN_TOP : GSPLCD_SCREEN_BOTTOM, (u32)g_brightness[s]);
    }
}
void apply_brightness(int) { set_brightness(); }

// The player's two touch buttons (touch_pad.cpp), none by default.
int g_touch_choice[2] = { 0, 0 };
void apply_touch(int) {
    recomp3ds::touch_pad_set_user(recomp3ds::kN64ChoiceButtons[g_touch_choice[0]], recomp3ds::kN64ChoiceButtons[g_touch_choice[1]]);
}

// GameDesc::cstick_camera_hold games: the C-Stick as the game's button
// camera (1, the default) or the plain C buttons (0).
int g_cstick_camera = 1;
const char* const kCstickCameraNames[] = { "C buttons", "Camera" };
const recomp3ds::GameDesc* g_cam_desc = nullptr;
void apply_cstick_camera(int v) {
    const recomp3ds::GameDesc* d = g_cam_desc;
    if (d == nullptr) return;
    recomp3ds::input_set_cstick_camera(v != 0 ? d->cstick_camera_hold : 0, d->cstick_camera_lead_ms, d->cstick_camera_press_ms,
                                       d->cstick_camera_period_ms);
}

void add_row(const Row& r) {
    if (g_row_count < kMaxRows) g_rows[g_row_count++] = r;
}

// The rows of a page, in order.
int page_rows(int page, int* out) {
    int n = 0;
    for (int i = 0; i < g_row_count; i++) {
        if (g_rows[i].page == page) out[n++] = i;
    }
    return n;
}
int page_count(int page) {
    int idx[kMaxRows];
    return page_rows(page, idx);
}


bool visible(int slot) { return slot >= g_top && slot < g_top + kSlots; }
int slot_line(int slot) { return kFirstRow + (slot - g_top) * kRowStep; }

void draw_row(int slot) {
    int idx[kMaxRows];
    if (slot < 0 || slot >= page_rows(g_page, idx) || !visible(slot)) return;
    const Row& r = g_rows[idx[slot]];
    char val[24];
    if (r.names != nullptr) snprintf(val, sizeof(val), "%s", r.names[*r.value - r.lo]);
    else if (*r.value == 0 && r.zero_text != nullptr) snprintf(val, sizeof(val), "%s", r.zero_text);
    else if (r.tenths) snprintf(val, sizeof(val), "%d.%d", *r.value / 10, *r.value % 10);
    else snprintf(val, sizeof(val), "%d%s", *r.value, r.suffix != nullptr ? r.suffix : "");
    const bool sel = slot == g_sel;
    // A value wider than its column ("Debug Capture") takes the room from
    // the label's (touches go by the line, not the column).
    int vw = (int)strlen(val);
    if (vw < kValueWidth) vw = kValueWidth;
    const int lw = kLabelWidth - (vw - kValueWidth);
    recomp3ds::screen_printf("\x1b[%d;0H%s%s %-*.*s %-*.*s\x1b[0m", slot_line(slot), sel ? "\x1b[33m" : "", sel ? ">" : " ",
           lw, lw, r.label, vw, vw, val);
}

void draw_tabs() {
    // "[3D]  Controls  Game  Mods": the current page in brackets,
    // yellow while the tab row is chosen. Each tab is its name plus two
    // columns, one apart, so five fit the 40 columns.
    recomp3ds::screen_printf("\x1b[%d;0H%40s\x1b[%d;0H", kTabRow, "", kTabRow);
    int col = 0;
    for (int p = 0; p < recomp3ds::PageCount; p++) {
        g_tab_col[p] = -1;
        if (page_count(p) == 0) continue;
        if (col > 0) { recomp3ds::screen_printf(" "); col++; }
        g_tab_col[p] = col;
        const bool cur = p == g_page;
        if (cur && g_sel < 0) recomp3ds::screen_printf("\x1b[33m[%s]\x1b[0m", kPageNames[p]);
        else if (cur) recomp3ds::screen_printf("[%s]", kPageNames[p]);
        else recomp3ds::screen_printf(" %s ", kPageNames[p]);
        col += (int)strlen(kPageNames[p]) + 2;
    }
}

void blank_rows(int from, int to) {
    for (int r = from; r <= to; r++) recomp3ds::screen_printf("\x1b[%d;0H%40s", r, "");
}

// The performance monitor: the touch screen's text while the menu is closed
// (the game's name, the frame rate and the cores' load, the SELECT hint).
// Off leaves the touch buttons, the alerts and the menu itself.
int g_perf_monitor = 1;
const char* const kPerfMonitorNames[] = { "Off", "On" };
const char* g_game_name = "";
void apply_perf_monitor(int v) {
    // The load monitor's idle threads too (loadmon.cpp), kept for the
    // game profile (dbg_profile 2 or 3), which reads them.
    recomp3ds::loadmon_want(v != 0 || (rt64_3ds::settings().dbg_profile & 2) != 0);
    // The name on row 1 (printed at boot); the stats line on row 2 is the
    // stats loop's (recomp3ds_run.cpp), blanked here and left so while off.
    if (v != 0) recomp3ds::screen_printf("\x1b[1;0H%-40.40s", g_game_name);
    else blank_rows(1, 2);
    g_redraw = true;
}

void draw_hint() {
    const char* hint = g_open ? "SELECT: close   D-Pad: choose, change" : g_perf_monitor != 0 ? "SELECT: settings" : "";
    recomp3ds::screen_printf("\x1b[%d;0H%-40s", kHintRow, hint);
}

void draw_page() {
    blank_rows(kFirstRow - 1, kLastRow);
    const int n = page_count(g_page);
    for (int s = 0; s < n; s++) draw_row(s);
    if (g_page == recomp3ds::Page3D) recomp3ds::screen_printf("\x1b[%d;0H3D slider: strength.%s", kLastRow, n > kSlots ? "" : "  HUD 50: on screen.");
    if (g_top > 0) recomp3ds::screen_printf("\x1b[%d;%dH^ more", kMoreRow, kMoreUpCol);
    if (g_top + kSlots < n) recomp3ds::screen_printf("\x1b[%d;%dHv more", kMoreRow, kMoreDownCol);
}

// Scrolls so that the first visible row is `top`.
void scroll_to(int top) {
    const int n = page_count(g_page);
    if (top > n - kSlots) top = n - kSlots;
    if (top < 0) top = 0;
    if (top == g_top) return;
    g_top = top;
    draw_page();
}

bool g_pad_redraw = true;              // the touch pad's rows were cleared

void draw() {
    g_pad_redraw = true;
    blank_rows(kHintRow - 1, kLastRow);
    draw_hint();
    if (!g_open) return;
    draw_tabs();
    draw_page();
}

// The built-in mods' state, also in settings.ini: "mod.<id>" on or off and
// "mod.<id>.<option>" the option's row value, whether or not a row shows it
// now (the Mods page is built once the game has started, and hides some
// mods in game modes); and "game_mode", the picker's last choice.
std::map<std::string, int> g_mod_values;
std::string g_game_mode;
std::vector<std::string> g_required_mods;     // GameDesc::required_mods
std::string g_required_mods_hint;
bool mod_required(const std::string& id) {
    for (const std::string& r : g_required_mods) if (r == id) return true;
    return false;
}
// GameDesc::mod_choice_*: built-in mods that don't work together, on one row.
std::string g_mod_choice_label, g_mod_choice_off;
std::vector<std::string> g_mod_choice_ids, g_mod_choice_names;
int g_mod_choice_default = -1;      // GameDesc::mod_choice_default
int in_mod_choice(const std::string& id) {
    for (size_t i = 0; i < g_mod_choice_ids.size(); i++) if (g_mod_choice_ids[i] == id) return (int)i;
    return -1;
}
#ifdef RECOMP_STATIC_MODS
// Whether mod `id` is a dependency of the choice's mod `which` (of any of
// them for which < 0), by their manifests: such a mod follows the choice.
bool choice_dependency(const std::vector<recomp::mods::ModDetails>& mods, const std::string& id, int which) {
    for (const recomp::mods::ModDetails& d : mods) {
        const int c = in_mod_choice(d.mod_id);
        if (c < 0 || (which >= 0 && c != which)) continue;
        for (const recomp::mods::Dependency& dep : d.dependencies) if (dep.mod_id == id) return true;
    }
    return false;
}
#endif
// The one of them settings.ini has on (the first, should it have several), or
// -1; the game's default while it has none of their keys.
int saved_mod_choice() {
    bool saved = false;
    for (size_t i = 0; i < g_mod_choice_ids.size(); i++) {
        const auto on = g_mod_values.find("mod." + g_mod_choice_ids[i]);
        if (on == g_mod_values.end()) continue;
        if (on->second != 0) return (int)i;
        saved = true;
    }
    return saved ? -1 : g_mod_choice_default;
}
LightLock g_file_lock;

// What settings.ini holds now, as text (the main thread's values).
std::string serialize() {
    std::string out;
    char line[192];
    for (int i = 0; i < g_row_count; i++) {
        if (g_rows[i].no_save) continue;
        snprintf(line, sizeof(line), "%s=%d\n", g_rows[i].key, *g_rows[i].value);
        out += line;
    }
    for (const auto& [key, v] : g_mod_values) {
        snprintf(line, sizeof(line), "%s=%d\n", key.c_str(), v);
        out += line;
    }
    if (!g_game_mode.empty()) out += "game_mode=" + g_game_mode + "\n";
    return out;
}

// settings.ini is replaced, never truncated in place: written to a .part
// file first, then moved over (the SD card's rename refuses an existing
// destination, so the old file goes first; a power-off between the two
// leaves the .part, which load() takes). A failed write keeps the old file.
void write_settings(const std::string& text) {
    LightLock_Lock(&g_file_lock);
    char tmp[sizeof(g_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.part", g_path);
    bool ok = false;
    if (FILE* f = fopen(tmp, "w")) {
        ok = fwrite(text.data(), 1, text.size(), f) == text.size();
        if (fclose(f) != 0) ok = false;
        if (ok) {
            remove(g_path);
            if (rename(tmp, g_path) != 0) ok = false;    // the .part stays: load() recovers it
        }
        else remove(tmp);
    }
    if (!ok) {
        static bool said = false;
        if (!said) {
            said = true;
            fprintf(stderr, "recomp3ds: settings.ini could not be written (%s)\n", strerror(errno));
        }
    }
    LightLock_Unlock(&g_file_lock);
}

// The writes happen on a thread of their own: on some SD cards creating,
// removing and renaming a file takes seconds (players saw the menu freeze
// for ~10 s after each change, "STOPPED: main" at m@pad, when the main
// thread, which also runs the menu, HOME and the touch screen, wrote it).
// The main thread hands over the text; a newer text replaces one not yet
// written.
LightLock g_save_lock;
LightEvent g_save_wake;
std::string g_save_text;
bool g_save_pending = false;
volatile bool g_save_busy = false;
Thread g_saver = nullptr;

void saver_thread(void*) {
    for (;;) {
        LightEvent_Wait(&g_save_wake);
        for (;;) {
            LightLock_Lock(&g_save_lock);
            if (!g_save_pending) {
                g_save_busy = false;
                LightLock_Unlock(&g_save_lock);
                break;
            }
            std::string text = std::move(g_save_text);
            g_save_pending = false;
            g_save_busy = true;
            LightLock_Unlock(&g_save_lock);
            write_settings(text);
        }
    }
}

// The settings as they are now, written soon (main thread).
void save() {
    g_dirty = false;
    std::string text = serialize();
    if (g_saver == nullptr) {
        // Before the thread exists (or without one): written here.
        write_settings(text);
        return;
    }
    LightLock_Lock(&g_save_lock);
    g_save_text = std::move(text);
    g_save_pending = true;
    g_save_busy = true;
    LightLock_Unlock(&g_save_lock);
    LightEvent_Signal(&g_save_wake);
}

void load() {
    // A save interrupted between removing the old file and moving the new
    // one over leaves only the .part: take it.
    char tmp[sizeof(g_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.part", g_path);
    if (FILE* probe = fopen(g_path, "r")) fclose(probe);
    else if (rename(tmp, g_path) == 0) fprintf(stderr, "recomp3ds: settings.ini recovered from its .part file\n");
    FILE* f = fopen(g_path, "r");
    if (f == nullptr) return;
    char line[192];
    while (fgets(line, sizeof(line), f)) {
        char key[128], text[64];
        int v;
        if (sscanf(line, "game_mode=%63s", text) == 1) { g_game_mode = text; continue; }
        if (sscanf(line, "%127[^=]=%d", key, &v) != 2) continue;
        // The Audio row before its priorities (audio_mode): only its Off carries over.
        if (strcmp(key, "audio") == 0) { if (v == 0) g_audio_mode = 0; continue; }
        if (strncmp(key, "mod.", 4) == 0) { g_mod_values[key] = v; continue; }
        for (int i = 0; i < g_row_count; i++) {
            const Row& r = g_rows[i];
            if (!r.no_save && strcmp(key, r.key) == 0) {
                *r.value = v < r.lo ? r.lo : v > r.hi ? r.hi : v;
                if (r.min_on > 0 && *r.value > 0 && *r.value < r.min_on) *r.value = r.min_on;
            }
        }
    }
    fclose(f);
}

// Written when the menu closes (settings_menu_toggle), not on every step.
void changed() {
    g_dirty = true;
}

void step(int slot, int d) {
    int idx[kMaxRows];
    if (slot < 0 || slot >= page_rows(g_page, idx)) return;
    Row& r = g_rows[idx[slot]];
    int v = *r.value + d * r.step;
    // Past 0 from min_on: up from 0 jumps there, down below it back to 0.
    if (r.min_on > 0) {
        if (*r.value == 0 && d > 0) v = r.min_on;
        else if (d < 0 && v < r.min_on) v = 0;
    }
    if (r.names != nullptr) v = v < r.lo ? r.hi : v > r.hi ? r.lo : v;
    else v = v < r.lo ? r.lo : v > r.hi ? r.hi : v;
    if (v == *r.value) return;
    *r.value = v;
    // In the log, so a session's stats and profile lines can be split at the
    // player's changes.
    fprintf(stderr, "settings: %s=%d\n", r.key, v);
    if (r.on_change != nullptr) r.on_change(v);
    if (r.on_change_ctx != nullptr) r.on_change_ctx(r.ctx, v);
    if (!r.no_save) changed();
    draw_row(slot);
}

// "Reset controls" (the Controls page's last row): a first press of left
// or right arms it, a second puts every Controls row back to its default
// (the game's, before settings.ini), the ZL, ZR and C-Stick rows an Old 3DS
// hides included. Choosing another row disarms it.
int g_reset_value = 0;
const char* const kResetNames[] = { "Press >", "Again: reset" };
void reset_controls(void*, int) {
    if (g_reset_value == 1) return;     // stepped onto "Again": armed
    // Stepped off "Again" (either way): reset.
    for (int i = 0; i < g_row_count; i++) {
        Row& r = g_rows[i];
        const bool controls = r.page == recomp3ds::PageControls || strncmp(r.key, "button_", 7) == 0 ||
                              strncmp(r.key, "cstick_", 7) == 0;
        if (!controls || r.no_save || *r.value == r.def) continue;
        *r.value = r.def;
        fprintf(stderr, "settings: %s=%d (reset)\n", r.key, r.def);
        if (r.on_change != nullptr) r.on_change(r.def);
    }
    g_reset_value = 0;
    changed();
    draw_page();
}

void select_slot(int s) {
    const int n = page_count(g_page);
    if (s >= n) s = n - 1;
    if (s < -1) s = -1;
    if (s == g_sel) return;
    const int old = g_sel;
    g_sel = s;
    g_reset_value = 0;                  // a Reset controls left armed: disarmed (redrawn below)
    if (old < 0 || s < 0) draw_tabs();
    // Scroll the chosen row into view (redraws the page), else redraw the two.
    const int top = g_top;
    if (s >= 0 && s < g_top) scroll_to(s);
    else if (s >= g_top + kSlots) scroll_to(s - kSlots + 1);
    if (g_top != top) return;
    draw_row(old);
    draw_row(s);
}

void set_page(int p) {
    if (p == g_page || p < 0 || p >= recomp3ds::PageCount || page_count(p) == 0) return;
    g_page = p;
    g_top = 0;
    draw_tabs();
    draw_page();
}

// The next non-empty page that way, wrapping.
void turn_page(int d) {
    for (int k = 1; k < recomp3ds::PageCount; k++) {
        const int p = (g_page + d * k + recomp3ds::PageCount * 2) % recomp3ds::PageCount;
        if (page_count(p) != 0) { set_page(p); return; }
    }
}

// What a touch at (x, y) lands on.
enum TouchKind { TouchNone, TouchTab, TouchLabel, TouchUp, TouchDown };
struct TouchTarget {
    TouchKind kind = TouchNone;
    int arg = 0;                        // the page of a tab, the row of the others
    bool operator==(const TouchTarget& o) const { return kind == o.kind && arg == o.arg; }
};

TouchTarget touch_target(int x, int y) {
    const int col = x / 8;
    auto on_line = [&](int line) { return y >= line * 8 - kTouchPad && y < line * 8 + 8 + kTouchPad; };
    if (on_line(kTabRow)) {
        for (int p = 0; p < recomp3ds::PageCount; p++) {
            if (g_tab_col[p] >= 0 && col >= g_tab_col[p] && col < g_tab_col[p] + (int)strlen(kPageNames[p]) + 2) return { TouchTab, p };
        }
        return {};
    }
    if (on_line(kMoreRow)) {
        if (col >= kMoreDownCol - 1) return g_top + kSlots < page_count(g_page) ? TouchTarget{ TouchDown, 0 } : TouchTarget{};
        if (col >= kMoreUpCol - 1) return g_top > 0 ? TouchTarget{ TouchUp, 0 } : TouchTarget{};
        return {};
    }
    for (int v = 0; v < kSlots; v++) {
        if (!on_line(kFirstRow + v * kRowStep)) continue;
        const int s = g_top + v;
        if (s >= page_count(g_page)) return {};
        return { TouchLabel, s };
    }
    return {};
}

void touch_act(const TouchTarget& t) {
    switch (t.kind) {
        case TouchTab: set_page(t.arg); select_slot(-1); break;
        case TouchLabel: select_slot(t.arg); break;
        case TouchUp: scroll_to(g_top - 1); break;
        case TouchDown: scroll_to(g_top + 1); break;
        default: break;
    }
}

// Held, these repeat: the scroll markers.
bool touch_repeats(const TouchTarget& t) {
    return t.kind == TouchUp || t.kind == TouchDown;
}

// ---- The mods built into the executable (RECOMP_STATIC_MODS).

std::string g_mod_game_id;
void (*g_on_mod_switched)(const char* mod_id, bool on) = nullptr;
void (*g_on_mod_option_changed)(const char* mod_id, const char* option_id) = nullptr;
#ifdef RECOMP_STATIC_MODS
struct ModRow {
    std::string mod_id, option_id;      // option_id empty: the mod's on/off row
    std::string key;                    // in settings.ini (g_mod_values)
    std::string label;
    std::vector<std::string> names;
    std::vector<const char*> name_ptrs;
    std::vector<uint32_t> enum_values;  // an enum option's values, by row value
    enum Kind { Toggle, Enum, Bool, Number } kind = Toggle;
    double num_step = 1.0;
    int value = 0;
};
std::deque<ModRow> g_mod_rows;          // stable addresses: rows point into them
bool g_mods_added = false;
const char* const kModOffOn[] = { "Off", "On" };

// An option's row value as the mod's config value (enum rows count the
// options; number rows count steps).
recomp::config::ConfigValueVariant mod_option_value(const recomp::config::ConfigOption& o, int v) {
    switch (o.type) {
        case recomp::config::ConfigOptionType::Enum: {
            const auto& e = std::get<recomp::config::ConfigOptionEnum>(o.variant);
            return e.options[v < 0 ? 0 : (size_t)v < e.options.size() ? (size_t)v : e.options.size() - 1].value;
        }
        case recomp::config::ConfigOptionType::Bool: return v != 0;
        case recomp::config::ConfigOptionType::Number: {
            const auto& num = std::get<recomp::config::ConfigOptionNumber>(o.variant);
            return (double)v * (num.step > 0.0 ? num.step : 1.0);
        }
        default: return std::monostate{};
    }
}

void apply_mod_row(void* ctx, int v) {
    const ModRow& m = *static_cast<const ModRow*>(ctx);
    switch (m.kind) {
        case ModRow::Toggle:
            recomp::mods::enable_mod(m.mod_id, v != 0);
            if (g_on_mod_switched != nullptr) g_on_mod_switched(m.mod_id.c_str(), v != 0);
            break;
        case ModRow::Enum: recomp::mods::set_mod_config_value(m.mod_id, m.option_id, m.enum_values[v]); break;
        case ModRow::Bool: recomp::mods::set_mod_config_value(m.mod_id, m.option_id, v != 0); break;
        case ModRow::Number: recomp::mods::set_mod_config_value(m.mod_id, m.option_id, (double)v * m.num_step); break;
    }
    if (m.kind != ModRow::Toggle && g_on_mod_option_changed != nullptr) g_on_mod_option_changed(m.mod_id.c_str(), m.option_id.c_str());
    g_mod_values[m.key] = v;
    changed();
}

std::string clip(const std::string& s, size_t n) { return s.size() <= n ? s : s.substr(0, n); }

// The mods' rows, once the runtime has scanned them (after the game starts).
void add_mod_rows() {
    if (g_mods_added || g_mod_game_id.empty()) return;
    std::vector<recomp::mods::ModDetails> mods = recomp::mods::get_all_mod_details(g_mod_game_id);
    if (mods.empty()) return;
    g_mods_added = true;
    auto add = [](ModRow&& m, int lo, int hi, const char* const* names) {
        ModRow& row = g_mod_rows.emplace_back(std::move(m));
        if (!row.names.empty()) {
            for (const std::string& s : row.names) row.name_ptrs.push_back(s.c_str());
            names = row.name_ptrs.data();
        }
        add_row({ row.mod_id.c_str(), row.label.c_str(), lo, hi, &row.value, names, false, nullptr, nullptr, recomp3ds::PageMods, 1, nullptr,
                  true, apply_mod_row, &row });
    };
    // Not in a game mode that leaves all its mods out, as their toggles.
    const bool choice_shown = std::any_of(g_mod_choice_ids.begin(), g_mod_choice_ids.end(), [](const std::string& id) { return !recomp3ds::mod_left_out(id); });
    if (choice_shown) {
        // The mods that don't work together: none ("Off") or one of them,
        // kept as each one's on/off key and applied at the next start (a ROM
        // patch goes in as the mods load; switching a code mod alone at once
        // would leave its start-up hooks unrun).
        static int choice = 0;
        static std::vector<const char*> names;
        names.assign(1, g_mod_choice_off.c_str());
        for (const std::string& s : g_mod_choice_names) names.push_back(s.c_str());
        choice = saved_mod_choice() + 1;
        add_row({ "mod_choice", g_mod_choice_label.c_str(), 0, (int)g_mod_choice_ids.size(), &choice, names.data(), false, nullptr, nullptr,
                  recomp3ds::PageMods, 1, nullptr, true, [](void*, int v) {
                      for (size_t i = 0; i < g_mod_choice_ids.size(); i++) g_mod_values["mod." + g_mod_choice_ids[i]] = v == (int)i + 1 ? 1 : 0;
                      changed();
                  }, nullptr });
    }
    for (const recomp::mods::ModDetails& d : mods) {
        if (d.custom_gamemode) continue;    // chosen at start, not toggled
        if (recomp3ds::mod_left_out(d.mod_id)) continue;   // not with this game mode
        if (!mod_required(d.mod_id) && in_mod_choice(d.mod_id) < 0 && !choice_dependency(mods, d.mod_id, -1)) {
            ModRow toggle;
            toggle.mod_id = d.mod_id;
            toggle.key = "mod." + d.mod_id;
            toggle.label = clip(d.display_name, kLabelWidth);
            toggle.value = recomp::mods::is_mod_enabled(d.mod_id) ? 1 : 0;
            add(std::move(toggle), 0, 1, kModOffOn);
        }
        const recomp::config::ConfigSchema& schema = recomp::mods::get_mod_config_schema(d.mod_id);
        for (const recomp::config::ConfigOption& o : schema.options) {
            if (o.hidden) continue;
            ModRow m;
            m.mod_id = d.mod_id;
            m.option_id = o.id;
            m.key = "mod." + d.mod_id + "." + o.id;
            m.label = " " + clip(o.name, kLabelWidth - 1);
            recomp::config::ConfigValueVariant cur = recomp::mods::get_mod_config_value(d.mod_id, o.id);
            if (o.type == recomp::config::ConfigOptionType::Enum) {
                const auto& e = std::get<recomp::config::ConfigOptionEnum>(o.variant);
                if (e.options.empty()) continue;
                m.kind = ModRow::Enum;
                for (size_t i = 0; i < e.options.size(); i++) {
                    m.names.push_back(clip(e.options[i].name.empty() ? e.options[i].key : e.options[i].name, kValueWidth));
                    m.enum_values.push_back(e.options[i].value);
                    if (std::holds_alternative<uint32_t>(cur) && std::get<uint32_t>(cur) == e.options[i].value) m.value = (int)i;
                }
                const int hi = (int)e.options.size() - 1;
                add(std::move(m), 0, hi, nullptr);
            }
            else if (o.type == recomp::config::ConfigOptionType::Bool) {
                m.kind = ModRow::Bool;
                m.value = std::holds_alternative<bool>(cur) && std::get<bool>(cur) ? 1 : 0;
                add(std::move(m), 0, 1, kModOffOn);
            }
            else if (o.type == recomp::config::ConfigOptionType::Number) {
                const auto& num = std::get<recomp::config::ConfigOptionNumber>(o.variant);
                m.kind = ModRow::Number;
                m.num_step = num.step > 0.0 ? num.step : 1.0;
                m.value = std::holds_alternative<double>(cur) ? (int)(std::get<double>(cur) / m.num_step + 0.5) : 0;
                add(std::move(m), (int)(num.min / m.num_step), (int)(num.max / m.num_step), nullptr);
            }
            // Strings keep their values: no text entry here.
        }
    }
}
#else
void add_mod_rows() {}
#endif

}   // namespace

#ifdef RECOMP_STATIC_MODS
// Before the mods load (the game's init, after the runtime's scan): every
// built-in code mod as settings.ini has it, off unless saved on.
void recomp3ds::settings_apply_mods() {
    std::vector<std::string> missing = g_required_mods;
    const int chosen = saved_mod_choice();
    const std::vector<recomp::mods::ModDetails> mods = recomp::mods::get_all_mod_details(g_mod_game_id);
    // A mod's own state: required, or as settings.ini has it; of the choice's
    // mods, the one chosen alone.
    auto own_state = [&](const recomp::mods::ModDetails& d) {
        const int c = in_mod_choice(d.mod_id);
        if (c >= 0) return c == chosen;
        const auto on = g_mod_values.find("mod." + d.mod_id);
        return mod_required(d.mod_id) || (on != g_mod_values.end() && on->second != 0);
    };
    // What the choice's mods depend on follows the choice: on when the mod
    // chosen (or another mod on) needs it.
    auto follows_choice = [&](const std::string& id) { return !mod_required(id) && in_mod_choice(id) < 0 && choice_dependency(mods, id, -1); };
    // The choice's mods not chosen and what none on needs are left out of the
    // session: a baked mod's sections take RDRAM whether it is on or not
    // (Banjo's expansion pak mod: 2.66 MB of a 3 MB recomp heap).
    std::unordered_set<std::string> unchosen;
    for (const recomp::mods::ModDetails& d : mods) {
        if (d.custom_gamemode) continue;
        missing.erase(std::remove(missing.begin(), missing.end(), d.mod_id), missing.end());
        bool enable = false;
        if (follows_choice(d.mod_id)) {
            enable = chosen >= 0 && choice_dependency(mods, d.mod_id, chosen);
            for (const recomp::mods::ModDetails& o : mods) {
                if (o.custom_gamemode || in_mod_choice(o.mod_id) >= 0 || follows_choice(o.mod_id) || !own_state(o)) continue;
                for (const recomp::mods::Dependency& dep : o.dependencies) enable = enable || dep.mod_id == d.mod_id;
            }
        }
        else {
            enable = own_state(d);
        }
        if (!enable && (in_mod_choice(d.mod_id) >= 0 || follows_choice(d.mod_id))) unchosen.insert(d.mod_id);
        recomp::mods::enable_mod(d.mod_id, enable);
        const recomp::config::ConfigSchema& schema = recomp::mods::get_mod_config_schema(d.mod_id);
        for (const recomp::config::ConfigOption& o : schema.options) {
            const auto saved = g_mod_values.find("mod." + d.mod_id + "." + o.id);
            if (saved == g_mod_values.end()) continue;
            const recomp::config::ConfigValueVariant value = mod_option_value(o, saved->second);
            if (!std::holds_alternative<std::monostate>(value)) recomp::mods::set_mod_config_value(d.mod_id, o.id, value);
        }
    }
    recomp3ds::exclude_unchosen_mods(unchosen);
    // A required mod whose file is not on the card (GameDesc::required_mods).
    for (const std::string& id : missing) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s is part of this game but its file is missing: put %s.nrm in %s/mods/ and start again. %s",
                 id.c_str(), id.c_str(), recomp3ds::base_path(), g_required_mods_hint.c_str());
        fprintf(stderr, "recomp3ds: %s\n", msg);
        ultramodern::error_handling::message_box(msg);
        recomp3ds::request_exit();
    }
}
#else
void recomp3ds::settings_apply_mods() {}
#endif

std::string recomp3ds::settings_game_mode() { return g_game_mode; }

void recomp3ds::settings_set_game_mode(const std::string& mod_id) {
    if (mod_id == g_game_mode) return;
    g_game_mode = mod_id;
    save();
}

void recomp3ds::settings_menu_init(const char* base_path, const GameDesc& desc) {
    LightLock_Init(&g_file_lock);
    LightLock_Init(&g_save_lock);
    LightEvent_Init(&g_save_wake, RESET_ONESHOT);
    // Just above the game threads (0x30), which can keep their core busy:
    // it needs almost no CPU, it waits on the card.
    if (g_saver == nullptr) g_saver = threadCreate(saver_thread, nullptr, 16 * 1024, 0x2F, -2, true);
    snprintf(g_path, sizeof(g_path), "%s/settings.ini", base_path);
    rt64_3ds::Settings& st = rt64_3ds::settings();
    g_conv_tenths = st.convergence_hundredths / 10;
    g_auto = st.auto_convergence ? 1 : 0;
    g_row_count = 0;
    g_mod_game_id = desc.entry.mod_game_id;
    g_on_mod_switched = desc.on_mod_switched;
    g_on_mod_option_changed = desc.on_mod_option_changed;
    add_row({ "separation", "3D depth", 0, 300, &st.sep_slider, nullptr, false, "%", nullptr, Page3D, 1, nullptr });
    add_row({ "convergence_tenths", "Convergence", 1, 200, &g_conv_tenths, nullptr, true, nullptr, apply_conv, Page3D, 1, nullptr });
    add_row({ "hud_depth", "HUD depth", 0, 100, &st.hud_depth, nullptr, false, nullptr, nullptr, Page3D, 1, nullptr });
    // The crosshair at the depth under it (dynamic) or the HUD's (rt64_3ds::Settings::crosshair_hud).
    add_row({ "crosshair", "Crosshair", 0, 1, &st.crosshair_hud, kCrosshairNames, false, nullptr, nullptr,
              desc.render.crosshair_row ? Page3D : recomp3ds::PageCount, 1, nullptr });
    // A first-person model's own convergence (RenderDesc::view_model_row).
    st.view_model_conv_tenths = std::max(1, std::min(50, (int)(desc.render.view_model_conv * 10.0f + 0.5f)));
    add_row({ "view_model_conv_tenths", desc.render.view_model_row != nullptr ? desc.render.view_model_row : "View model convergence", 1, 50,
              &st.view_model_conv_tenths, nullptr, true, nullptr, nullptr,
              desc.render.view_model_row != nullptr ? Page3D : recomp3ds::PageCount, 1, nullptr });
    // The eye that sees the frame as the game drew it while aiming (RenderDesc::aim_eye_row).
    add_row({ "aim_eye", desc.render.aim_eye_row != nullptr ? desc.render.aim_eye_row : "Aiming eye", 0, 2, &st.aim_eye, kAimEyeNames, false,
              nullptr, nullptr, desc.render.aim_eye_row != nullptr ? Page3D : recomp3ds::PageCount, 1, nullptr });
    add_row({ "auto_convergence", "Auto convergence", 0, 1, &g_auto, kOffOn, false, nullptr, apply_auto, Page3D, 1, nullptr });
    add_row({ "comfort_target", "Comfort target", -20, 30, &st.comfort_target, nullptr, false, nullptr, nullptr, Page3D, 1, nullptr });
    // The desktop's ghost reduction: 100% contrast and a 0% floor are off.
    add_row({ "stereo_ghost_contrast", "Ghost reduction: contrast", 50, 100, &st.ghost_contrast, nullptr, false, "%", nullptr, Page3D, 1, nullptr });
    add_row({ "stereo_ghost_black_floor", "Ghost black floor", 0, 20, &st.ghost_black_floor, nullptr, false, "%", nullptr, Page3D, 1, nullptr });
    // The top screen's 800-column mode while the 3D effect is off. An Old 2DS
    // has no such mode: no row there.
    {
        u8 model = 0;
        if (R_SUCCEEDED(cfguInit())) {
            if (R_FAILED(CFGU_GetSystemModel(&model))) model = 0;
            cfguExit();
        }
        st.wide_2d_unsupported = model == CFG_MODEL_2DS;
    }
    add_row({ "wide_2d", "2D at 800 px", 0, 1, &st.wide_2d, kOffOn, false, nullptr, nullptr,
              st.wide_2d_unsupported ? recomp3ds::PageCount : Page3D, 1, nullptr });
    bool is_new_3ds = false;
    APT_CheckNew3DS(&is_new_3ds);
    // The C-Stick's rows (and a game's MenuOption::new3ds_only rows) only on
    // a New 3DS: an Old 3DS has no C-Stick, they would do nothing.
    const int cstick_page = is_new_3ds ? PageControls : recomp3ds::PageCount;
    add_row({ "stick_deadzone", "Circle Pad deadzone", 0, 50, &g_stick_dz, nullptr, false, "%", apply_deadzones, PageControls, 1, nullptr });
    add_row({ "cstick_deadzone", "C-Stick deadzone", 0, 50, &g_cstick_dz, nullptr, false, "%", apply_deadzones, cstick_page, 1, nullptr });
    for (size_t i = 0; i < desc.menu_option_count; i++) {
        const MenuOption& o = desc.menu_options[i];
        const int page = o.new3ds_only && !is_new_3ds ? recomp3ds::PageCount : o.page;
        Row r{ o.key, o.label, o.lo, o.hi, o.value, o.names, false, o.suffix, o.on_change, page, o.step > 0 ? o.step : 1, o.zero_text };
        r.min_on = o.min_on;
        add_row(r);
    }
    // After the game's rows: where C-Up is a camera (DK64's first person) it
    // follows the game's camera settings.
    if (desc.cstick_camera_hold != 0) {
        g_cam_desc = &desc;
        recomp3ds::input_set_cstick_camera_analog_x(desc.cstick_camera_analog_x);
        add_row({ "cstick_camera", "C-Stick", 0, 1, &g_cstick_camera, kCstickCameraNames, false, nullptr, apply_cstick_camera, cstick_page, 1, nullptr });
    }
    add_row({ "cstick_up", "C-Stick up", 0, 1, &g_cstick_up, kCstickUpNames, false, nullptr, apply_cstick_up, cstick_page, 1, nullptr });
    add_row({ "cstick_down", "C-Stick down", 0, 1, &g_cstick_down, kCstickDownNames, false, nullptr, apply_cstick_down, cstick_page, 1, nullptr });
    {
        // A row per button, each scrolling through every N64 button; the
        // defaults are the game's own map. ZL and ZR only on a New 3DS (an
        // Old 3DS has none: their rows would do nothing).
        const recomp3ds::ButtonMap* base = nullptr;
        size_t base_count = 0;
        recomp3ds::input_base_map(&base, &base_count);
        static const char* const kKeys[recomp3ds::kMappableKeys] = {
            "button_a", "button_b", "button_x", "button_y", "button_l", "button_r", "button_zl", "button_zr",
            "button_dup", "button_ddown", "button_dleft", "button_dright",
        };
        static const char* const kLabels[recomp3ds::kMappableKeys] = {
            "A button", "B button", "X button", "Y button", "L button", "R button", "ZL button", "ZR button",
            "D-pad up", "D-pad down", "D-pad left", "D-pad right",
        };
        for (int i = 0; i < recomp3ds::kMappableKeys; i++) {
            const u32 key = recomp3ds::input_mappable_key(i);
            g_button_choice[i] = recomp3ds::n64_choice_of(recomp3ds::input_map_buttons(base, base_count, key));
            const bool shown = is_new_3ds || (key != KEY_ZL && key != KEY_ZR);
            add_row({ kKeys[i], kLabels[i], 0, recomp3ds::kN64Choices - 1, &g_button_choice[i], recomp3ds::kN64ChoiceNames, false, nullptr,
                      apply_buttons, shown ? PageControls : recomp3ds::PageCount, 1, nullptr });
        }
        add_row({ "touch_button_1", "Touch button 1", 0, recomp3ds::kN64Choices - 1, &g_touch_choice[0], recomp3ds::kN64ChoiceNames, false, nullptr,
                  apply_touch, PageControls, 1, nullptr });
        add_row({ "touch_button_2", "Touch button 2", 0, recomp3ds::kN64Choices - 1, &g_touch_choice[1], recomp3ds::kN64ChoiceNames, false, nullptr,
                  apply_touch, PageControls, 1, nullptr });
        add_row({ "reset_controls", "Reset controls", 0, 1, &g_reset_value, kResetNames, false, nullptr, nullptr, PageControls, 1, nullptr,
                  true, reset_controls, nullptr });
    }
    g_audio_mode = is_new_3ds ? 2 : 1;
    add_row({ "audio_mode", "Audio", 0, 2, &g_audio_mode, kAudioNames, false, nullptr, apply_audio, PageGame, 1, nullptr });
    g_game_name = desc.render.game_name != nullptr ? desc.render.game_name : "";
    add_row({ "brightness_top", "Top screen brightness", 0, 5, &g_brightness[0], kBrightnessNames, false, nullptr, apply_brightness, PageGame, 1, nullptr });
    add_row({ "brightness_bottom", "Bottom screen brightness", 0, 5, &g_brightness[1], kBrightnessNames, false, nullptr, apply_brightness, PageGame, 1, nullptr });
    // With the HUD on the touch screen, its text is over the HUD: off by default.
    g_hud_supported = desc.render.hud_on_bottom_supported;
    recomp3ds::touch_pad_set_hud_area(desc.touch_area_hud.col, desc.touch_area_hud.row, desc.touch_area_hud.cols, desc.touch_area_hud.rows);
    if (g_hud_supported) g_perf_monitor = 0;
    add_row({ "perf_monitor", "Performance monitor", 0, 1, &g_perf_monitor, kPerfMonitorNames, false, nullptr, apply_perf_monitor, PageGame, 1, nullptr });
    add_row({ "frame_cap", "Frame rate", 0, desc.render.frame_interpolation ? 2 : 1, &st.frame_cap, kFrameCapNames, false, nullptr, nullptr, PageGame, 1, nullptr });
    if (g_hud_supported) {
        g_hud_bottom = st.hud_on_bottom ? 1 : 0;
        add_row({ "hud_on_bottom", "HUD", 0, 1, &g_hud_bottom, kHudNames, false, nullptr, apply_hud_bottom, PageGame, 1, nullptr });
    }
    add_row({ "rom_stream", "ROM stream", 0, 2, &g_rom_stream, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    g_log_level = is_new_3ds ? 1 : 0;
    add_row({ "log_level", "Log level", 0, 2, &g_log_level, kLogLevelNames, false, nullptr, apply_log_level, PageGame, 1, nullptr });
    add_row({ "dbg_capture", "Hold SELECT", 0, 2, &g_debug_capture, kSelectHoldNames, false, nullptr, nullptr, PageGame, 1, nullptr });
    // RenderDesc::double_eyes, settings.ini only and read at start: the
    // game's choice unless the file says otherwise.
    g_required_mods.assign(desc.required_mods, desc.required_mods + desc.required_mod_count);
    g_required_mods_hint = desc.required_mods_hint != nullptr ? desc.required_mods_hint : "";
    g_mod_choice_label = desc.mod_choice_label != nullptr ? desc.mod_choice_label : "Mod";
    g_mod_choice_off = desc.mod_choice_off_name != nullptr ? desc.mod_choice_off_name : "Off";
    g_mod_choice_ids.clear();
    g_mod_choice_names.clear();
    g_mod_choice_default = (desc.mod_choice_default >= 0 && (size_t)desc.mod_choice_default < desc.mod_choice_count) ? desc.mod_choice_default : -1;
    for (size_t i = 0; i < desc.mod_choice_count; i++) {
        g_mod_choice_ids.push_back(desc.mod_choice_ids[i]);
        g_mod_choice_names.push_back(desc.mod_choice_names != nullptr ? desc.mod_choice_names[i] : desc.mod_choice_ids[i]);
    }
    // The in-betweens' own eye targets serve "60 interp." alone, which an Old
    // 3DS does not run by default (GameDesc::old3ds_frame_cap): there they
    // would hold 1125 KB of VRAM (room for textures) and a 512 KB command
    // buffer of linear memory for nothing.
    st.gpu_double_eyes = desc.render.double_eyes && is_new_3ds ? 1 : 0;
    add_row({ "gpu_double_eyes", "GPU double eye targets", 0, 1, &st.gpu_double_eyes, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    // Debug keys (dbg_*): A/B switches and diagnostics for the console, off by
    // default, settings.ini only (hidden rows). The renderer's in
    // rt64_3ds::Settings, the platform's in g_dbg (recomp3ds::debug_settings).
    const int kBig = 1000000000;
    add_row({ "dbg_profile", "Profile (1 read, 2 game, 3 both)", 0, 3, &st.dbg_profile, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_screen_cull_off", "Screen cull off", 0, 1, &st.dbg_screen_cull_off, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_screen_cull_pct", "Screen cull slack %", 0, 400, &st.dbg_screen_cull_pct, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_interp_check", "Interpolation check", 0, 1, &st.dbg_interp_check, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_no_scissor", "No scissor", 0, 1, &st.dbg_no_scissor, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_frame_trace_from", "Frame trace from", 0, kBig, &st.dbg_frame_trace_from, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_frame_trace_count", "Frame trace count", 0, kBig, &st.dbg_frame_trace_count, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_draw_first", "Replay draws from", 0, kBig, &st.dbg_draw_first, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_draw_last", "Replay draws to", 0, kBig, &st.dbg_draw_last, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_gpu_debug_from", "GPU debug from frame", 0, kBig, &st.dbg_gpu_debug_from, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_gpu_debug_count", "GPU debug frames", 0, kBig, &st.dbg_gpu_debug_count, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_gpu_debug_sync", "GPU debug sync per draw", 0, 1, &st.dbg_gpu_debug_sync, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_aim_tex_log", "Log reticle textures", 0, 1, &st.dbg_aim_tex_log, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_slow_gfx_ms", "Pad each list (ms)", 0, 5000, &g_dbg.slow_gfx_ms, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_slow_audio_ms", "Pad each audio task (ms)", 0, 5000, &g_dbg.slow_audio_ms, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_audio_rsp", "Recompiled audio ucode", 0, 1, &g_dbg.audio_rsp, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_preempt_audio_ms", "High priority audio under (ms)", 0, 1000, &g_dbg.preempt_audio_ms, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    // Testing an Old 3DS on a New 3DS (settings.ini only): the Old clock, and
    // the two-core layouts an Old 3DS has (read at start).
    if (is_new_3ds) add_row({ "dbg_old_clock", "Old 3DS clock", 0, 1, &g_dbg_old_clock, nullptr, false, nullptr, apply_old_clock, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_cores", "Cores (at restart)", 0, 2, &g_cores, kCoresNames, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    add_row({ "dbg_rows", "Debug rows", 0, 1, &g_debug_rows, nullptr, false, nullptr, nullptr, recomp3ds::PageCount, 1, nullptr });
    if (desc.synth.flavor != recomp3ds::SynthFlavor::None) {
        // settings.ini only (audio_engine=0 runs the audio task as before,
        // 2 the DSP synth on the console's dspfirm.cdc).
        add_row({ "audio_engine", "Audio engine", 0, 2, &g_audio_engine, kAudioEngineNames, false, nullptr, apply_audio_engine, recomp3ds::PageCount, 1, nullptr });
    }
    // The game's defaults, then what settings.ini holds.
    for (size_t d = 0; d < desc.menu_default_count; d++) {
        const MenuDefault& md = desc.menu_defaults[d];
        if ((md.console == MenuDefault::New3dsOnly && !is_new_3ds) || (md.console == MenuDefault::Old3dsOnly && is_new_3ds)) continue;
        for (int i = 0; i < g_row_count; i++) {
            const Row& r = g_rows[i];
            if (strcmp(md.key, r.key) == 0) *r.value = md.value < r.lo ? r.lo : md.value > r.hi ? r.hi : md.value;
        }
    }
    // An Old 3DS can't afford in-betweens (no core 2 for the builder, and
    // the games run below their own rate there): a game's default of
    // "60 interp." is its old3ds_frame_cap there. settings.ini still decides.
    if (!is_new_3ds && st.frame_cap == 2) st.frame_cap = desc.old3ds_frame_cap < 0 ? 0 : desc.old3ds_frame_cap > 1 ? 1 : desc.old3ds_frame_cap;
    for (int i = 0; i < g_row_count; i++) g_rows[i].def = *g_rows[i].value;
    load();
    for (int i = 0; i < g_row_count; i++) {
        if (g_rows[i].on_change != nullptr) g_rows[i].on_change(*g_rows[i].value);
    }
    fprintf(stderr, "recomp3ds: settings:");
    for (int i = 0; i < g_row_count; i++) fprintf(stderr, " %s %d", g_rows[i].key, *g_rows[i].value);
    fprintf(stderr, "\n");
}

int recomp3ds::settings_rom_stream() { return g_rom_stream; }
int recomp3ds::settings_cores() { return g_cores; }
bool recomp3ds::settings_debug_rows() { return g_debug_rows != 0; }
bool recomp3ds::settings_perf_monitor() { return g_perf_monitor != 0; }
bool recomp3ds::hud_on_bottom() { return g_hud_supported && g_hud_bottom != 0; }
bool recomp3ds::settings_menu_open() { return g_open; }
int recomp3ds::settings_debug_capture() { return g_debug_capture; }
const recomp3ds::DebugSettings& recomp3ds::debug_settings() { return g_dbg; }

void recomp3ds::settings_menu_toggle() {
    g_open = !g_open;
    if (g_open) add_mod_rows();
    else if (g_dirty) save();
    g_redraw = true;
}

void recomp3ds::settings_menu_redraw() { g_redraw = true; }

u32 recomp3ds::settings_menu_keys() {
    return g_open ? (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT) : 0;
}

// Called ~60 times a second from the main thread.
void recomp3ds::settings_menu_update() {
    static u32 prev = 0;
    static u64 next_repeat = 0;
    static int ticks = 0;
    // The game scans the pad only while it polls it (not during loads).
    const PadScan scan = input_scan_main();
    const u32 keys = scan.held | autotest_keys();
    const u64 now = svcGetSystemTick();
    // The touch screen: the game's HUD there while the menu is closed.
    recomp3ds::screen_bottom_update(g_hud_supported && g_hud_bottom != 0 && !g_open);
    if (g_redraw) {
        draw();
        g_redraw = false;
    }
    else if (++ticks >= 60) {
        // The runtime's own messages land under the stats line.
        ticks = 0;
        blank_rows(kHintRow - 1, kHintRow - 1);
        draw_hint();
    }
    if (g_open) {
        // L+Down is Luma3DS's Rosalina combo on its way (SELECT completes
        // it), not a move: the D-pad does nothing while both are held, and
        // a Down still held once L is let go repeats only after the usual
        // delay.
        const bool rosalina = (keys & (KEY_L | KEY_DDOWN)) == (KEY_L | KEY_DDOWN);
        const u32 pad = rosalina ? 0 : keys & (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT);
        const u32 down = pad & ~prev;
        bool fire = false;
        u32 act = 0;
        if (rosalina) next_repeat = now + SYSCLOCK_ARM11 * 2 / 5;
        if (down != 0) { fire = true; act = down; next_repeat = now + SYSCLOCK_ARM11 * 2 / 5; }
        else if (pad != 0 && now >= next_repeat) { fire = true; act = pad; next_repeat = now + SYSCLOCK_ARM11 / 12; }
        if (fire) {
            const int n = page_count(g_page);
            if (act & KEY_DUP) select_slot(g_sel >= 0 ? g_sel - 1 : n - 1);
            else if (act & KEY_DDOWN) select_slot(g_sel + 1 < n ? g_sel + 1 : -1);
            else if (act & (KEY_DLEFT | KEY_DRIGHT)) {
                const int d = (act & KEY_DLEFT) ? -1 : 1;
                // Pages turn on the press only.
                if (g_sel < 0) { if (down & (KEY_DLEFT | KEY_DRIGHT)) turn_page(d); }
                else step(g_sel, d);
            }
        }

        // Touch: a tab, a row to choose it, or a scroll marker. A touch acts once its position has settled (its
        // second update), on what it landed on, and after that only on that
        // same target until it lifts: held on a repeating one, and while
        // still on it.
        static int contact_frames = 0, lift_frames = kLiftFrames;
        static TouchTarget locked;
        static bool acted = false;
        static u64 next_touch = 0;
        int tx = 0, ty = 0;
        bool contact = false;
        if (autotest_touch(&tx, &ty)) contact = true;
        else if (scan.touching) {
            tx = scan.touch_x; ty = scan.touch_y;
            contact = true;
        }
        if (contact) { lift_frames = 0; contact_frames++; }
        else if (lift_frames < kLiftFrames) lift_frames++;
        if (!contact && lift_frames >= kLiftFrames) {
            contact_frames = 0;
            acted = false;
            locked = {};
        }
        else if (contact && !acted && contact_frames >= 2) {
            locked = touch_target(tx, ty);
            touch_act(locked);
            acted = true;
            next_touch = now + SYSCLOCK_ARM11 / 2;
        }
        else if (contact && acted && now >= next_touch && touch_repeats(locked)) {
            if (touch_target(tx, ty) == locked) touch_act(locked);
            next_touch = now + SYSCLOCK_ARM11 / 12;
        }
    }
    else {
        // The touch pad's buttons while the menu is closed.
        int tx = 0, ty = 0;
        bool contact = autotest_touch(&tx, &ty);
        if (!contact && scan.touching) {
            tx = scan.touch_x; ty = scan.touch_y;
            contact = true;
        }
        touch_pad_update(true, g_hud_supported && g_hud_bottom != 0, contact, tx, ty, g_pad_redraw);
        g_pad_redraw = false;
    }
    if (g_open) touch_pad_update(false, false, false, 0, 0, false);
    prev = keys;
}

// At exit: what changed is handed to the saver, which gets a moment to
// finish; a card that takes longer is left to it (the old file stays until
// the new one is complete, and load() recovers a .part).
void recomp3ds::settings_flush() {
    if (g_dirty) save();
    for (int i = 0; i < 75 && g_save_busy; i++) svcSleepThread(20 * 1000000ll);
    if (g_save_busy) fprintf(stderr, "recomp3ds: settings.ini still being written at exit\n");
}

// At exit: a screen at a level of ours gets the system's back (the HOME
// Menu keeps whatever the screen has). The system's level from the config
// block, else the raw brightness the screen had before ours.
void recomp3ds::settings_restore_brightness() {
    if (!g_lcd_ready) return;
    aptUnhook(&g_lcd_cookie);
    const int level = system_brightness();
    for (int s = 0; s < 2; s++) {
        if (!g_brightness_ours[s]) continue;
        const u32 screen = s == 0 ? GSPLCD_SCREEN_TOP : GSPLCD_SCREEN_BOTTOM;
        if (level > 0) GSPLCD_SetBrightness(screen, (u32)level);
        else if (g_raw_before[s] != 0) GSPLCD_SetBrightnessRaw(screen, g_raw_before[s]);
        g_brightness_ours[s] = false;
    }
    gspLcdExit();
    g_lcd_ready = false;
}
