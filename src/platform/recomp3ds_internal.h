// Internal glue between the platform files.
#ifndef RECOMP3DS_INTERNAL_H
#define RECOMP3DS_INTERNAL_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
extern "C" {
#include <3ds/types.h>
#include <3ds/svc.h>
#include <3ds/console.h>
}

#include "ultramodern/input.hpp"

namespace recomp3ds {
    struct GameDesc;
    struct ButtonMap;
    // Milliseconds on the ARM11 system tick (268 MHz whatever the CPU clock).
    // Not libctru's osGetTime: ultramodern's N64 osGetTime shadows that name.
    inline uint64_t wall_ms() { return svcGetSystemTick() / 268123ull; }

    bool audio_init();
    bool audio_opendsp();               // OpenDSP's firmware runs (its reverb on the aux buses)
    // settings.ini's audio_engine=2: audio_init starts the console's own
    // firmware (sdmc:/3ds/dspfirm.cdc) instead of OpenDSP's, so no reverb.
    // Set before audio_init; OpenDSP's still starts if that one fails.
    void audio_set_console_firmware(bool on);
    void audio_shutdown();
    void audio_set_frequency(uint32_t freq);
    void audio_queue_samples(int16_t* samples, size_t sample_count);
    size_t audio_frames_remaining();
    size_t audio_frames_queued();       // all of it, without the margin (the stats line)
    // The AI stream's clock, in its samples (wrapping at 32 bits): those
    // handed to the DSP since init, and those it has played. A game's audio
    // frame plays when the samples before it have; dsp_synth.cpp schedules
    // its voices' events by it. audio_rate: the rate the AI plays at.
    uint32_t audio_frames_added();
    uint32_t audio_frames_played();
    uint32_t audio_rate();
    void audio_set_margin_frames(int video_frames);   // GameDesc::audio_margin_frames
    void audio_set_volume(float v);
    // Audio off: the audio task is skipped (no microcode work, which the
    // CPU does here) and silence is queued in place of its output.
    void audio_set_enabled(bool on);
    // The Audio row's High priority: the game's code is interrupted for its
    // audio thread while the audio runs short (recomp3ds_run.cpp's preempt_gate).
    void audio_set_high_priority(bool on);
    void audio_set_paused(bool paused);     // the HOME prompt (audio_ndsp.cpp)
    bool audio_enabled();
    // Since the previous call: frames the game queued, frames dropped because
    // the ring was full, and times the DSP had run dry before new samples came.
    // low_water: the fewest frames the DSP still held when the game handed
    // over its next buffer (0xFFFFFFFF: none handed over). Near zero means the
    // DSP ran short even when no underrun was caught (ndsp's status flags lag).
    struct AudioCounters { uint32_t submitted, dropped, underruns, rate, low_water; };
    AudioCounters audio_take_counters();

    void input_set_deadzones(int stick_percent, int cstick_percent);
    void input_set_cstick_up(bool on);  // C-Stick up presses C-Up (off: nothing)
    void input_set_cstick_down(bool on);    // C-Stick down presses C-Down (off: nothing)
    // The buttons the Controls page maps, in its order (input_hid.cpp):
    // A, B, X, Y, L, R, ZL, ZR, D-pad up, down, left, right. START, SELECT
    // and HOME are not mapped there (START stays the game's, SELECT and HOME
    // are the system's).
    constexpr int kMappableKeys = 12;
    // The N64 buttons a Controls row can choose, by index: none, then A, B,
    // Z, L, R, the D-pad's four and the C buttons' four (names up to 12
    // characters, as the menu shows them and the touch buttons label).
    // Not START: it stays on the 3DS's START, where the game's map has it.
    constexpr int kN64Choices = 14;
    extern const char* const kN64ChoiceNames[kN64Choices];
    extern const uint16_t kN64ChoiceButtons[kN64Choices];
    int n64_choice_of(uint16_t n64);    // the index of a button set (a set of more than one: its first in this order)
    u32 input_mappable_key(int i);
    // The game's own map, as it starts (GameDesc::button_map, else the
    // library's default): the Controls page's defaults, and what tells a
    // mod mode's map (input_set_map) from it.
    void input_set_base_map(const ButtonMap* map, size_t count);
    // The N64 buttons a map gives one 3DS key (0: none).
    uint16_t input_map_buttons(const ButtonMap* map, size_t count, u32 key);
    void input_base_map(const ButtonMap** map, size_t* count);
    // The Controls page's choice for each mappable key, N64 buttons (0:
    // nothing). A key whose buttons the game's current map changes from its
    // base map (a mod mode) presses what that map says instead.
    void input_set_user_buttons(const uint16_t* n64_per_key);
    // GameDesc::cstick_camera_*: hold 0 turns the camera mode off.
    void input_set_cstick_camera(uint16_t hold, uint16_t lead_ms, uint16_t press_ms, uint16_t period_ms);
    // GameDesc::cstick_camera_analog_x.
    void input_set_cstick_camera_analog_x(bool on);
    void input_poll();
    void input_motion_update();         // main thread, after input_scan_main
    bool input_get(int controller_num, uint16_t* buttons, float* x, float* y);
    void input_get_right_stick(float* x, float* y);
    // The pad scanned from the main thread (settings menu, prompts) under
    // the lock input_poll's scan takes: the keys held and the touch point.
    // Callers find their own presses (hidKeysDown is the last scan's,
    // whichever thread made it).
    struct PadScan { u32 held; bool touching; int touch_x, touch_y; };
    PadScan input_scan_main();
    u32  input_raw_held();              // the keys input_scan_main last found held
    void input_set_rumble(int controller_num, bool rumble);
    ultramodern::input::connected_device_info_t input_device_info(int controller_num);
    void input_set_controller_pak(ultramodern::input::Pak pak);   // GameDesc::controller_pak

    // The ROM read from the SD card as the game needs it (rom_stream.cpp):
    // installs the runtime's RomStream with a block cache of about
    // cache_bytes, before start.
    void rom_stream_install(size_t cache_bytes, size_t block_bytes = 128 * 1024);
    // Game modes (game_modes.cpp; nothing without RT64_3DS_STATIC_MODS): the
    // ROM patch handler, and the picker before the game starts (returns the
    // chosen mode's id, empty for the game itself).
    void game_modes_init(const char* base_path, const GameDesc& desc);
    std::string pick_game_mode(const GameDesc& desc);
    // Before the game starts: with a game mode chosen, leaves out the mods
    // GameDesc::mods_not_in_game_modes names, for this session only.
    void game_mode_begin(const GameDesc& desc, const std::string& game_mode);
    // Built-in mods whose binary the game's ROM carries (rom_mods.cpp,
    // mod_bake :rom): the runtime streams it from that file.
    void rom_mods_install(const char* rom_path);
    bool mod_left_out(const std::string& mod_id);
    // Before the mods load (settings_apply_mods): the choice row's mods not
    // chosen and what only they need, left out of this session beside the
    // game mode's, so their sections take no RDRAM.
    void exclude_unchosen_mods(const std::unordered_set<std::string>& mod_ids);
    bool rom_stream_active();
    // Since the last call: the card reads and their bytes, and the game's
    // waits in the stream (calls over 50 us), their time and the longest.
    void rom_stream_take_stats(uint32_t* misses, uint32_t* bytes, uint32_t* waits, uint32_t* wait_ms, uint32_t* wait_max_ms);

    // The bottom screen's text console is the platform's own (status panel,
    // settings menu, picker, messages): screen_init takes libctru's console
    // right after consoleInit, and screen_printf writes to it. stdout goes to
    // the log with stderr (log_init), so the runtime's diagnostic printf
    // lines ("Opening mod ...") don't stay on the screen.
    void screen_init(PrintConsole* console);
    // The game's ROM before the runtime's hash check (rom_find.cpp): one in
    // another byte order converted to .z64; when <game_id>.z64 is missing,
    // a file of the game's whose hash is right moved there from the game's
    // folder, a folder in it, sdmc:/3ds or the SD card's root. rom_explain
    // writes why there is no valid ROM on the touch screen and in the log.
    void rom_prepare(const char* base_path, const GameDesc& desc);
    void rom_explain(const char* base_path, const GameDesc& desc);
    // The copy of the console's framebuffer the renderer's GPU reads while
    // it has the touch screen (screen_bottom_update), in linear memory:
    // taken at boot, before other threads allocate there (libctru's linear
    // allocator has no lock), by a game with RenderDesc::hud_on_bottom_supported.
    void screen_reserve_shadow();
    void screen_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
    // The touch screen to the renderer for the game's HUD (hud: Settings::
    // hud_on_bottom with the settings menu closed), the console's text drawn
    // over it from a copy; or back to the console, once the renderer's last
    // copy to the screen is done (the main loop, each pass).
    void screen_bottom_update(bool hud);
    // The console back on the touch screen now (waiting up to timeout_ms for
    // the renderer's last copy): the HOME prompt and the fatal message, with
    // the renderer held or gone.
    void screen_take_console(uint32_t timeout_ms);
    // A pixel of what the console shows or would show (RGB565): the touch
    // pad's fill colours, made see-through over a HUD.
    uint16_t screen_pixel(int x, int y);
    // What the console drew since the last call, out of the cache to the
    // framebuffer the display reads (the main loop, each pass).
    void screen_flush();
    // A red line at the bottom of the touch screen from any thread, put on
    // the display at once ("" clears it): the stall watch's alerts.
    void screen_alert(const char* text, int row = 29);

    void log_init(const char* base_path);

    void log_start_writer();

    void log_flush();
    // How long the log's card write under way has taken (0: none under way).
    uint32_t log_write_stuck_ms();
    // The log's lines so far onto the card itself (fsync), at the writer's
    // next pass: the stall watch's alerts, before the power-off that ends a
    // freeze loses the file's last writes.
    void log_sync();
    void log_line(const char* s);
    // settings.ini's log_level: 2 everything, 1 a summary (no renderer
    // reports, the stats line every 10 s; the New 3DS default), 0 boot,
    // warnings and exit (the Old 3DS default).
    void log_set_level(int level);
    int log_level();

    void autotest_load(const char* base_path);
    void autotest_scan_line(const char* line);
    u32  autotest_tick();
    u32  autotest_keys();               // the scripted keys autotest_tick last returned
    bool autotest_touch(int* x, int* y);
    bool autotest_take_home();          // a scripted HOME press since the last call
    // aptMainLoop, except with no HOME Menu behind the game (an Old 3DS's
    // 96 MB layout, from tools/launcher96): nothing jumps to it, and POWER
    // opens the quit prompt instead (recomp3ds_run.cpp).
    bool apt_main_loop();
    void input_set_blocked(bool blocked);
    // The settings menu on the touch screen (settings_menu.cpp).
    struct GameDesc;
    void settings_menu_init(const char* base_path, const GameDesc& desc);
    void set_cpu_speed(bool new3ds);    // the New 3DS clock and L2 on or off (recomp3ds_run.cpp)
    void settings_menu_update();        // ~60 times a second, main thread
    void settings_menu_toggle();
    int settings_rom_stream();          // settings.ini's rom_stream: 0 the game's choice, 1 in memory, 2 from the SD card
    int gu_native_count();              // libultra's matrix helpers as host functions (gu_native.cpp), how many
    bool settings_perf_monitor();       // the touch screen's name, frame rate and SELECT hint (Performance monitor)
    bool settings_debug_rows();         // settings.ini's dbg_rows: the touch screen's thread and audio rows
    int settings_cores();               // settings.ini's dbg_cores, read at start: 0 auto, 1 two cores with the game on core 1, 2 ... on core 0
    // settings.ini's dbg_* keys that the platform reads (hidden rows, 0 off;
    // the renderer's are in rt64_3ds::Settings).
    struct DebugSettings {
        int slow_gfx_ms = 0, slow_audio_ms = 0;   // pad every display list / audio task by that much (the emulator mimicking a slower console)
        int audio_rsp = 0;                        // the recompiled audio microcode instead of the interpreter
        int preempt_audio_ms = 25;                // High priority audio: events preempt the game's code while the audio holds less (1000: at every event)
    };
    const DebugSettings& debug_settings();
    // The core the DSP synthesizer's thread runs on (core 1 when the system
    // grants time there, core 0 when the game has core 1).
    int helper_core();
    // The built-in mods' saved state (settings.ini "mod.*") into the runtime,
    // before the mods load; and the game mode the picker chose last.
    void settings_apply_mods();
    // The touch-screen buttons (touch_pad.cpp): update from the main thread
    // with the touch point (shown: the settings menu is closed; redraw: the
    // console was cleared); the game thread reads what is held.
    // over_hud: the game's HUD is on the touch screen (GameDesc::touch_area_hud).
    void touch_pad_update(bool shown, bool over_hud, bool contact, int x, int y, bool redraw);
    void touch_pad_set_hud_area(int col, int row, int cols, int rows);
    uint16_t touch_pad_held();
    // The player's two touch buttons (the Controls page), N64 buttons each
    // (0: not shown): the top of the right-hand column, ahead of a game's.
    void touch_pad_set_user(uint16_t first, uint16_t second);
    std::string settings_game_mode();
    void settings_set_game_mode(const std::string& mod_id);
    int settings_debug_capture();       // settings.ini's dbg_capture: a SELECT hold saves a frame capture (1) or a pair (2)
    void settings_menu_redraw();        // after something else wrote over the console
    void settings_flush();              // write settings.ini now if a change is pending (at exit)
    void settings_restore_brightness(); // the system's brightness back on a screen at a level of ours (at exit)
    u32  settings_menu_keys();          // 3DS keys the open menu keeps from the game

    void loadmon_start(unsigned core_mask);     // the cores to watch (bit n: core n)
    int loadmon_sample(int core);                // busy % since the last call, -1 if not watched
    int loadmon_peek(int core);                  // the same apart from loadmon_sample's (the stall watch)
    void loadmon_idle_counts(int core, uint32_t* count, uint32_t* per_second);   // the idle count and its full-idle rate (the game profile)
    void loadmon_set_mhz(unsigned mhz);          // the CPU clock now (the calibrations scale with it)
    void loadmon_stop();
    // The idle threads are let go after the calibration, so the game's
    // threads find slots at boot (an application has 32); this brings them
    // back, as many as leave kThreadsSpare slots free.
    void loadmon_resume();
    // Whether the idle threads run, from the Performance monitor row (and
    // the game profile, which reads them); before loadmon_resume it only
    // decides whether that starts them.
    void loadmon_want(bool on);
    // The process's threads in use and its limit; false if unreadable.
    bool thread_budget(unsigned* used, unsigned* limit);

    // stall_watch.cpp: logs which game thread holds core 0 when the main
    // thread (stall_watch_beat, from update_gfx) has not run for 3 s, and
    // says on the touch screen when that thread, the frames or the log's
    // card writes have stopped for that long.
    void stall_watch_start(uint8_t* const* rdram, const GameDesc* desc);
    // Where the main thread's per-frame work is (update_gfx_inner), for the
    // stall watch's touch-screen line: 0 between passes (sleeping), then
    // 1 the menu and pad, 2 the touch screen's flush, 3 motion, 4 the HOME
    // check, 5 SELECT, 6 the once-a-second report, 7 the GPU watchdog,
    // 8 aptMainLoop.
    int main_stage();
    const char* main_stage_name(int stage);
    void stall_watch_beat();
    void stall_watch_pause(bool paused);   // the HOME prompt holds the game: no alert, no report meanwhile
    void stall_watch_stop();
}

#endif
