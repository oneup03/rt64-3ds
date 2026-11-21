// The 3DS entry point: console services, the runtime's callbacks, and the
// runtime itself. The game supplies a GameDesc; everything else is shared.
#include <3ds.h>
#include <opendsp.h>
#include <malloc.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <new>
#include <string>
#include <sys/stat.h>

#include "librecomp/addresses.hpp"
namespace recomp { uint32_t heap_rdram_address() __attribute__((weak)); }
#include "librecomp/game.hpp"
#include "librecomp/rsp.hpp"
#ifdef RECOMP_STATIC_MODS
#include "librecomp/mods.hpp"
#endif
#include "ultramodern/ultramodern.hpp"
#include "ultramodern/error_handling.hpp"
#include "ultramodern/events.hpp"
#include "ultramodern/host_thread.hpp"
#include "o1heap/o1heap.h"
#include "librecomp/addresses.hpp"
#include "recomp3ds.h"
#include "recomp3ds_internal.h"
#include "naudio_hle.h"
#include "dsp_synth.h"
#include "aspmain_hle.h"
#include "audio_hle_diff.h"
#include "game_profile.h"

// libctru's default main stack is 32 KB; the runtime's start path and the
// C++ library want more. libctru's initSystem takes it from the heap and
// moves the main thread onto it, so the exheader's StackSize (the CIA
// template's 0x10000) only carries the start.
extern "C" { u32 __stacksize__ = 512 * 1024; }

namespace {

char g_base_path[128] = "sdmc:/3ds";

// RSP task timing (audio: the graphics tasks go to the renderer instead).
recomp::rsp::callbacks_t::get_rsp_microcode_t* g_game_get_ucode = nullptr;
RspUcodeFunc* g_ucode_inner = nullptr;
u64 g_ucode_ticks = 0;
u32 g_ucode_tasks = 0;

bool g_audio_hle = false;
recomp3ds::AudioHle g_audio_hle_family = recomp3ds::AudioHle::Naudio;

uint8_t* g_rdram = nullptr;
// dbg_slow_gfx_ms / dbg_slow_audio_ms (settings.ini): pad every display list
// and audio task by that much, to reproduce console timing in the emulator.
int g_slow_audio_ms = 0;

// The runtime's preemption gate (ultramodern.hpp's set_preempt_gate). The
// preemption is there for the audio thread, which a long stretch of game
// logic otherwise holds back until the DSP runs dry and the music slows; at
// every event it cost Banjo 11% of its frame rate on an Old 3DS
// (2026-11-02). So only with the Audio row's High priority, and then only
// while the audio the DSP holds, with the buffers of audio tasks still to
// run, comes to less than dbg_preempt_audio_ms (settings.ini; 1000 at every
// event): in Banjo's demos on an Old 3DS that preempted at 119 of 270 events
// a second and cost 4.5%. Counted for the stats line.
bool g_audio_high_priority = false;
int g_preempt_audio_ms = 25;
volatile uint32_t g_preempts_raised = 0, g_preempts_held = 0;

bool preempt_gate() {
    bool raise = false;
    if (g_audio_high_priority) {
        const size_t ahead = recomp3ds::audio_frames_queued() + ultramodern::pending_audio_bytes() / 4;
        raise = g_preempt_audio_ms >= 1000 || ahead < (size_t)recomp3ds::audio_rate() * (size_t)g_preempt_audio_ms / 1000;
    }
    if (raise) g_preempts_raised = g_preempts_raised + 1;
    else g_preempts_held = g_preempts_held + 1;
    return raise;
}

RspExitReason timed_ucode(uint8_t* rdram, uint32_t ucode_addr) {
    g_rdram = rdram;
    if (recomp3ds::audio_hle_capturing()) {
        // AUDIO_CAPTURE.TXT: the task as it arrives, whichever code runs it.
        OSTask task;
        memcpy(&task, &dmem[0xFC0], sizeof(OSTask));
        if (task.t.type == M_AUDTASK) recomp3ds::audio_hle_maybe_capture(rdram, task);
    }
    u64 t0 = svcGetSystemTick();
    RspExitReason r = g_ucode_inner(rdram, ucode_addr);
    if (g_slow_audio_ms > 0) svcSleepThread((s64)g_slow_audio_ms * 1000000);
    g_ucode_ticks += svcGetSystemTick() - t0;
    g_ucode_tasks++;
    return r;
}

// Audio off: the audio task completes at once, doing nothing.
RspExitReason audio_off_ucode(uint8_t*, uint32_t) {
    return RspExitReason::Broke;
}

RspUcodeFunc* timed_get_ucode(const OSTask* task) {
    // Audio off, or the voices on the DSP (dsp_synth.h): the task does nothing
    // and the AI stream carries silence, at the usual rate.
    if (task->t.type == M_AUDTASK && (!recomp3ds::audio_enabled() || recomp3ds::dsp_synth_enabled())) {
        return audio_off_ucode;
    }
    RspUcodeFunc* f = g_game_get_ucode(task);
    if (f == nullptr) {
        return nullptr;
    }
    // The first microcode the game hands over is its audio task's.
    static RspUcodeFunc* game_ucode = nullptr;
    if (game_ucode == nullptr) {
        game_ucode = f;
        char path[192];
        snprintf(path, sizeof(path), "%s/AUDIO_CAPTURE.TXT", g_base_path);
        if (FILE* c = fopen(path, "r")) {
            int first = 0;
            if (fscanf(c, "%d", &first) != 1) first = 0;   // the first task to capture
            fclose(c);
            recomp3ds::audio_hle_capture_dir(g_base_path, first);
        }
        if (g_audio_hle) {
            // The CPU interpreter replaces the game's (recompiled) microcode;
            // dbg_audio_rsp runs the recompiled microcode instead, for comparison.
            const bool aspmain = g_audio_hle_family == recomp3ds::AudioHle::Aspmain;
            if (recomp3ds::debug_settings().audio_rsp != 0) {
                g_audio_hle = false;
                fprintf(stderr, "recomp3ds: audio runs the recompiled RSP microcode (dbg_audio_rsp)\n");
            }
            if (g_audio_hle) {
                fprintf(stderr, "recomp3ds: audio task interpreted on the CPU (%s; dbg_audio_rsp selects the recompiled microcode)\n",
                        aspmain ? "aspMain" : "naudio");
            }
        }
    }
    if (g_audio_hle && f == game_ucode) {
        f = g_audio_hle_family == recomp3ds::AudioHle::Aspmain ? recomp3ds::aspmain_hle_run : recomp3ds::naudio_hle_run;
    }
    if (g_ucode_inner != nullptr && g_ucode_inner != f) {
        return f;   // a second microcode: leave it untimed rather than mix them
    }
    g_ucode_inner = f;
    return timed_ucode;
}

extern "C" void __appExit(void);   // libctru: closes the services __appInit opened
extern "C" void (*__system_retAddr)(void);   // libctru: set by aptExit to finish closing the application

const recomp3ds::GameDesc* g_desc = nullptr;
int g_sp_core = 2;
int g_gfx_core = 2;                     // core 1 or 0 on an Old 3DS, which has no core 2
int g_game_core = 0;                    // the N64 threads (the Cores row's "game on 1": core 1)
int g_helper_core = 0;                  // the DSP synthesizer's decoding thread
unsigned g_watch_cores = 1;             // the cores loadmon watches (bit n: core n)
bool g_core3 = false;                   // a New 3DS lets the application run threads on core 3
bool g_core1_granted = false;           // the system gives the application time on core 1
u32 g_core1_limit = 0;                  // the share of core 1 run() got, percent (the Rosalina throttle goes back to it)
volatile int g_main_stage = 0;          // recomp3ds::main_stage

// Thread placement: game code on core 0, renderer on core 2 (on an Old 3DS
// core 1 when the system grants time there, else 0), the audio task on
// g_sp_core (core 1 when the system grants time there), pacing threads
// above the game so their sleeps wake it, on its core. The Cores row's
// "game on 1" swaps: the game on core 1, everything else on core 0.
ultramodern::HostThreadSpec host_thread_spec(ultramodern::HostThreadKind kind) {
    using K = ultramodern::HostThreadKind;
    switch (kind) {
        case K::GameStart:
        case K::Game:    return { 128 * 1024, 0x30, g_game_core };
        case K::Gfx:     return { 256 * 1024, 0x2C, g_gfx_core };
        case K::SpTask:  return { 64 * 1024, 0x24, g_sp_core };
        case K::Vi:
        case K::Timer:   return { 32 * 1024, 0x28, g_game_core };
        default:         return { 32 * 1024, 0x30, g_game_core };
    }
}
volatile bool g_exit_requested = false;
void (*g_game_on_init)(uint8_t* rdram, recomp_context* ctx) = nullptr;

}   // namespace

int recomp3ds::helper_core() { return g_helper_core; }
void recomp3ds::audio_set_high_priority(bool on) { g_audio_high_priority = on; }
int recomp3ds::main_stage() { return g_main_stage; }
const char* recomp3ds::main_stage_name(int stage) {
    static const char* const kNames[] = { "sleep", "pad", "flush", "motion", "home", "select", "report", "watchdog", "apt" };
    return stage >= 0 && stage < 9 ? kNames[stage] : "?";
}

namespace {

void* create_gfx() { return nullptr; }

ultramodern::renderer::WindowHandle create_window(void*) {
    return ultramodern::renderer::WindowHandle{};
}

// The end of quitting, from run() once the runtime has returned or from the
// exit watchdog: libctru's exit minus C++ destructors and the heap unmapping,
// which would pull memory from under the game threads the runtime leaves
// blocked (a data abort on the way out). __appExit's aptExit sends
// PrepareToClose and leaves the final APT_CloseApplication in
// __system_retAddr, which __libctru_exit calls just before svcExitProcess;
// skipping that left the HOME Menu with a half-closed application.
// The main thread (run()'s), which polls the pad and APT ~60 times a
// second (update_gfx). An exit begun on another thread (a fatal error, the
// quit's 3 s fallback) parks it first: __appExit's hidExit unmapped the
// pad's shared memory under its next hidScanInput, a data abort reading
// 0x10000010 on core 0 (a New 3DS, 2026-10-18).
u32 g_main_thread_id = 0;
volatile bool g_park_main = false, g_main_parked = false;
bool on_main_thread() {
    u32 id = 0;
    svcGetThreadId(&id, CUR_THREAD_HANDLE);
    return id == g_main_thread_id;
}
void park_main_thread() {
    if (g_main_thread_id == 0 || on_main_thread()) return;
    g_park_main = true;
    for (int i = 0; i < 40 && !g_main_parked; i++) svcSleepThread(10000000ll);   // it wakes every ~16 ms
}

// An Old 3DS in the 96 MB layout: a game's hidden 96 MB CIA (add_cia's
// HIDDEN), which tools/launcher96 started through an NS restart with no HOME
// Menu behind it (the HOME Menu cannot run in 96 MB: the layout leaves the
// system 12 MB and its first heap is 13 MB, its crash at start on
// 2026-10-28). Nothing may start the HOME Menu then: HOME opens the quit
// prompt as ever, POWER does too (apt_main_loop), and the exit restarts the
// console into the HOME Menu (finish_exit).
bool g_no_home_menu = false;
bool g_power_pressed = false;
bool take_power_press() {
    const bool pressed = g_power_pressed;
    g_power_pressed = false;
    return pressed;
}

// The exit with no HOME Menu behind the game: NS restarts the console into
// it, in the system's default layout (NSS:RebootSystemClean). PTM tells the
// processes, waits up to 4 s for them and restarts the console, which ends
// this one; should that not come within 10 s, the exit goes on as ever.
void restart_into_home_menu() {
    fprintf(stderr, "recomp3ds: restarting the console into the HOME Menu\n");
    recomp3ds::screen_printf("\nRestarting into the HOME Menu...\n");
    gfxFlushBuffers();
    recomp3ds::log_flush();
    Result rc = nsInit();
    if (R_SUCCEEDED(rc)) {
        rc = NS_RebootSystem();
        nsExit();
    }
    if (R_FAILED(rc)) {
        fprintf(stderr, "recomp3ds: NS refused the restart (%08lx): a hardware reset\n", (unsigned long)rc);
        rc = APT_HardwareResetAsync();
    }
    if (R_SUCCEEDED(rc)) {
        for (int i = 0; i < 100; i++) svcSleepThread(100000000ll);
        fprintf(stderr, "recomp3ds: no restart after 10 s\n");
    }
    else fprintf(stderr, "recomp3ds: no restart (%08lx)\n", (unsigned long)rc);
    recomp3ds::log_flush();
}

void old3ds_check_layout() {
    const u32 layout = osGetApplicationMemType();
    bool home_menu = true;
    const Result rc = APT_IsRegistered(APPID_HOMEMENU, &home_menu);
    // 96 MB: no HOME Menu can be running. 80 or 72 MB: one may (the
    // HOME Menu starts a title that asks for them), so APT says.
    g_no_home_menu = layout == 2 || ((layout == 3 || layout == 4) && R_SUCCEEDED(rc) && !home_menu);
    if (g_no_home_menu) aptSetHomeAllowed(false);       // a HOME press before the frames start: the quit prompt
    fprintf(stderr, "recomp3ds: Old 3DS: layout %lu (app region %lu KB); HOME Menu %s (APT %s, %08lx)\n",
            (unsigned long)layout, (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024),
            g_no_home_menu ? "not running: HOME and POWER open the quit prompt, quitting restarts the console" : "running",
            home_menu ? "registered" : "not registered", (unsigned long)rc);
}

// An Old 3DS: the wireless off and the background network services
// (StreetPass, SpotPass, eShop, friends) paused while the game runs, both
// put back as it quits (the owner's rule for every game, 2026-10-28). Their
// work runs on core 1 beside the game. The wireless is left alone when it
// is off already (the shared page's network_state 7).
bool g_wireless_turned_off = false, g_net_paused = false;
void old3ds_quiet_start() {
    const unsigned state = OS_SharedConfig->network_state;
    Result rc = 0;
    if (state != 7) {
        rc = nwmExtInit();
        if (R_SUCCEEDED(rc)) {
            rc = NWMEXT_ControlWirelessEnabled(false);
            nwmExtExit();
        }
        g_wireless_turned_off = R_SUCCEEDED(rc);
    }
    Result net = ndmuInit();
    Result sched = -1;
    if (R_SUCCEEDED(net)) {
        net = NDMU_SuspendDaemons(NDM_DAEMON_MASK_ALL);
        sched = NDMU_SuspendScheduler(1);
        g_net_paused = R_SUCCEEDED(net);
        if (!g_net_paused) ndmuExit();
    }
    fprintf(stderr, "recomp3ds: Old 3DS: wireless %s (network state %u, %08lx); background network services %s (%08lx, scheduler %08lx)\n",
            state == 7 ? "already off" : g_wireless_turned_off ? "off" : "left on", state, (unsigned long)rc,
            g_net_paused ? "paused" : "left running", (unsigned long)net, (unsigned long)sched);
}
void old3ds_quiet_end() {
    if (g_net_paused) {
        NDMU_ResumeDaemons(NDM_DAEMON_MASK_ALL);
        NDMU_ResumeScheduler();
        ndmuExit();
        g_net_paused = false;
    }
    if (g_wireless_turned_off && R_SUCCEEDED(nwmExtInit())) {
        NWMEXT_ControlWirelessEnabled(true);
        nwmExtExit();
        g_wireless_turned_off = false;
    }
}

// Luma3DS's menu combo while the menu is held shut (update_rosalina_throttle),
// else 0. A combo changed in the menu counts from the next boot, as Luma
// reports the one it booted with.
u32 g_rosalina_combo = 0;

// The menu shut or let open: the plugin loader's SetRosalinaMenuBlock, on a
// port any process may connect to (Luma since v13.0). It takes one session,
// which a 3GX plugin may want, so none is kept open. Luma clears the block
// only when a process with a plugin ends: finish_exit clears ours. If it is
// refused, update_rosalina_throttle goes by the keys alone.
void set_rosalina_menu_shut(bool shut) {
    if (g_rosalina_combo == 0) return;
    Handle port = 0;
    Result rc = svcConnectToPort(&port, "plg:ldr");
    if (R_SUCCEEDED(rc)) {
        u32* cmd = getThreadCommandBuffer();
        cmd[0] = IPC_MakeHeader(11, 1, 0);
        cmd[1] = shut ? 1 : 0;
        rc = svcSendSyncRequest(port);
        if (R_SUCCEEDED(rc)) rc = (Result)cmd[1];
        svcCloseHandle(port);
    }
    if (R_FAILED(rc)) {
        fprintf(stderr, "recomp3ds: Rosalina's menu not %s (%08lx)\n", shut ? "held shut" : "let open", (unsigned long)rc);
        g_rosalina_combo = 0;
    }
}

[[noreturn]] void finish_exit() {
    static volatile u32 once = 0;
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_SEQ_CST) != 0) {
        for (;;) svcSleepThread(1000000000ll);    // the other path is already leaving
    }
    park_main_thread();
    set_rosalina_menu_shut(false);
    fflush(stderr);
    // A frame capture still being written stops between two FS requests
    // (its file stays incomplete): nothing of ours is in flight on the card
    // when FS is torn down below.
    rt64_3ds::capture_stop(1500);
    recomp3ds::settings_flush();           // a change inside the save's one-second debounce
    recomp3ds::log_flush();
    recomp3ds::stall_watch_stop();
    recomp3ds::game_profile_stop();
    recomp3ds::loadmon_stop();
    recomp3ds::dsp_synth_shutdown();
    recomp3ds::audio_shutdown();
    old3ds_quiet_end();
    if (g_no_home_menu) restart_into_home_menu();
    gfxExit();
    osSetSpeedupEnable(false);             // hand the system back at the clock it had
    __appExit();
    if (__system_retAddr) __system_retAddr();
    svcExitProcess();
}

// A fatal error anywhere: a failed operator new, std::terminate, abort, a
// failed assert, or exit() itself (the runtime's quick_exit after its
// message box). libctru's exit unmaps the heap while the other threads still
// run, and one of them then faults on its own stack: a data abort reading
// at SP on another core, with the cause lost (two console crashes showed
// only that, a thread in svcArbitrateAddress). Instead the reason goes to
// the log (flushed) and the touch screen, which waits for START (30 s at
// most), then the exit above, which leaves the heap mapped.
[[noreturn]] void fatal(const char* what) {
    static volatile u32 once = 0;
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_SEQ_CST) != 0) {
        for (;;) svcSleepThread(1000000000ll);    // another thread is already reporting
    }
    const struct mallinfo mi = mallinfo();
    unsigned threads = 0, thread_limit = 0;
    recomp3ds::thread_budget(&threads, &thread_limit);
    char line[320];
    snprintf(line, sizeof(line), "FATAL: %s (heap %lu KB in use, %lu KB taken of %lu; linear free %lu KB; threads %u of %u)", what,
             (unsigned long)(mi.uordblks / 1024), (unsigned long)(mi.arena / 1024), (unsigned long)(envGetHeapSize() / 1024),
             (unsigned long)(linearSpaceFree() / 1024), threads, thread_limit);
    fprintf(stderr, "recomp3ds: %s\n", line);
    recomp3ds::log_flush();
    recomp3ds::stall_watch_stop();             // its reports would write over the message
    park_main_thread();                        // the pad is read here now, and the screen left alone
    recomp3ds::screen_take_console(300);       // from the renderer's touch-screen HUD
    recomp3ds::screen_printf("\x1b[31m\n%s\x1b[0m\nPress START to exit.\n", line);
    u32 prev = KEY_START;              // held on entry: not a press
    for (int i = 0; i < 600; i++) {
        const u32 held = recomp3ds::input_scan_main().held;
        if (held & ~prev & KEY_START) break;
        prev = held;
        svcSleepThread(50000000ll);
    }
    // The renderer stops before the GPU is shut down (as the quit's forced
    // exit does): its command queue ran on after gfxExit otherwise.
    rt64_3ds::set_quitting();
    svcSleepThread(300000000ll);
    finish_exit();
}

void on_new_failed() { fatal("out of memory (operator new failed)"); }
void on_terminate() { fatal("std::terminate (an uncaught exception or a failed new)"); }
void on_exit_called() { fatal("exit() was called (an error exit; the message before it in the log says why)"); }

// Core 1's share for the application: APT takes up to 80%, PM (which
// checks the exheader's MaxCpu) more (run()).
Result set_core1_limit(u32 pct) {
    Result rc = pct <= 80 ? APT_SetAppCpuTimeLimit(pct) : -1;
    if (R_FAILED(rc) && R_SUCCEEDED(rc = pmAppInit())) {
        rc = PMAPP_SetAppResourceLimit(pct);
        pmAppExit();
    }
    return rc;
}

// Luma3DS's Rosalina menu runs on core 1, the system core, where the
// application has up to 80% (more on an Old 3DS: run()). Entered at that
// share it has frozen the console; at 30% it has not (why is not known).
// Once the menu is open the application is frozen and can
// no longer react, and Rosalina reads the pad every 50 ms, so keys alone lose
// the race when SELECT is pressed first and L+Down complete the combo. So the
// menu is held shut (set_rosalina_menu_shut) from before the share goes up:
// with the whole combo held the share drops to 30% and only then is the menu
// let open, whatever order the keys came in. A quarter second after they are
// let go the menu is shut again and only then does the share go back.
constexpr u32 kRosalinaLimit = 30;

// Before run() raises the application's share of core 1.
void hold_rosalina_menu_shut() {
    s64 luma = 0, combo = 0;
    if (R_FAILED(svcGetSystemInfo(&luma, 0x10000, 0)) || luma == 0) return;   // not Luma3DS
    svcGetSystemInfo(&combo, 0x10000, 0x101);
    g_rosalina_combo = combo != 0 ? (u32)combo : (KEY_L | KEY_DDOWN | KEY_SELECT);
    set_rosalina_menu_shut(true);
    fprintf(stderr, "recomp3ds: Luma3DS, Rosalina's combo %08lx%s\n", (unsigned long)(combo != 0 ? combo : (KEY_L | KEY_DDOWN | KEY_SELECT)),
            g_rosalina_combo != 0 ? ", its menu held shut" : "");
}

// The keys that mean the combo. With the menu not held shut (no Luma3DS, one
// older than v13.0, a plugin on the port) only L+Down gets the share down
// before SELECT completes the combo, in that order.
u32 rosalina_keys() { return g_rosalina_combo != 0 ? g_rosalina_combo : (KEY_L | KEY_DDOWN); }

// Called with the keys held each time the main thread scans the pad; returns
// whether rosalina_keys() are held.
bool update_rosalina_throttle(u32 held) {
    static bool throttled = false;
    static u64 released = 0;
    const bool combo = (held & rosalina_keys()) == rosalina_keys();
    if (g_core1_limit <= kRosalinaLimit) return combo;
    if (combo) {
        released = 0;
        if (!throttled) {
            const Result rc = set_core1_limit(kRosalinaLimit);
            throttled = true;
            fprintf(stderr, "recomp3ds: Rosalina's combo: core 1 limit %lu%% (%08lx)\n", (unsigned long)kRosalinaLimit, (unsigned long)rc);
            recomp3ds::log_flush();             // on the card should the menu then freeze the console
            set_rosalina_menu_shut(false);
        }
    }
    else if (throttled) {
        const u64 now = svcGetSystemTick();
        if (released == 0) released = now;
        else if (now - released > SYSCLOCK_ARM11 / 4) {
            set_rosalina_menu_shut(true);
            const Result rc = set_core1_limit(g_core1_limit);
            throttled = false;
            released = 0;
            fprintf(stderr, "recomp3ds: core 1 limit back to %lu%% (%08lx)\n", (unsigned long)g_core1_limit, (unsigned long)rc);
        }
    }
    return combo;
}

// HOME: a quit prompt on the touch screen instead of the HOME Menu (as in
// the Sonic R port). X quits (not A, which the game's own menus confirm
// with: a press meant for them must not quit); B (or HOME again) resumes. The HOME Menu is
// not offered: coming back from it froze the GPU queue on the console.
// While the prompt is up the game is held (the renderer takes no display
// list, so the game waits on its current one), its input is blocked and its
// sound paused where it is (audio_set_paused); the top screen keeps the last
// frame. It returns only once B is released, so that press does not reach
// the game.
u32 prompt_keys() {
    const u32 held = recomp3ds::input_scan_main().held | recomp3ds::autotest_tick();
    update_rosalina_throttle(held);
    return held;
}

void draw_home_prompt(bool show) {
    constexpr int kRow = 23;
    if (show) {
        recomp3ds::screen_printf("\x1b[%d;0H----------------------------------------", kRow);
        recomp3ds::screen_printf("\x1b[%d;0H  Quit %-33s", kRow + 1, g_desc != nullptr ? g_desc->render.game_name : "the game");
        // With no HOME Menu behind the game, quitting restarts the console.
        recomp3ds::screen_printf("\x1b[%d;0H  %-38s", kRow + 2, g_no_home_menu ? "X: quit and restart   B: resume" : "X: quit   B: resume");
        recomp3ds::screen_printf("\x1b[%d;0H----------------------------------------", kRow + 3);
    }
    else {
        for (int r = kRow; r < kRow + 4; r++) recomp3ds::screen_printf("\x1b[%d;0H%40s", r, "");
    }
    // The console writes through the CPU cache; with the game (and so the
    // renderer's frame flushes) paused, flush them to the screen here.
    recomp3ds::screen_flush();
    gfxFlushBuffers();
}

// Returns true when the player chose to quit.
bool home_prompt() {
    fprintf(stderr, "recomp3ds: HOME - quit prompt\n");
    rt64_3ds::set_paused(true);
    recomp3ds::stall_watch_pause(true);    // the main thread and the frames stop here by design
    recomp3ds::input_set_blocked(true);
    recomp3ds::audio_set_paused(true);
    recomp3ds::screen_take_console(300);   // the main loop gives it back to a touch-screen HUD after
    draw_home_prompt(true);
    u32 prev = prompt_keys();          // held on entry: not a press
    bool quit = false;
    for (;;) {
        if (!recomp3ds::apt_main_loop()) { quit = true; break; }
        const u32 keys = prompt_keys();
        const u32 down = keys & ~prev;
        prev = keys;
        if (aptCheckHomePressRejected() || take_power_press() || recomp3ds::autotest_take_home()) break;
        if (down & KEY_X) { quit = true; break; }
        if (down & KEY_B) break;
        svcSleepThread(16 * 1000000ll);
    }
    if (!quit) {
        while ((prompt_keys() & KEY_B) != 0) {
            if (!recomp3ds::apt_main_loop()) { quit = true; break; }
            svcSleepThread(16 * 1000000ll);
        }
    }
    draw_home_prompt(false);
    recomp3ds::stall_watch_pause(false);
    recomp3ds::settings_menu_redraw();
    recomp3ds::input_set_blocked(false);
    // Quitting keeps the sound paused and the game's audio thread held for
    // good (audio_queue_samples), and the game held (quick_quit).
    if (!quit) {
        recomp3ds::audio_set_paused(false);
        rt64_3ds::set_paused(false);
    }
    fprintf(stderr, "recomp3ds: HOME prompt closed (%s)\n", quit ? "quit" : "resume");
    return quit;
}

// The quit (the HOME prompt's, or the system closing the application),
// without the runtime's own shutdown (recomp::start joining the game's
// threads, which can hang): the game is held at its next display list and
// its sound stopped; ultramodern::quit ends the runtime's save thread, which
// writes what the game last saved first and is waited for (no save is lost
// and nothing is on the card when finish_exit closes it); the GPU finishes
// what it was given; then the process ends from here. Should the save or
// the GPU hang, the exit goes ahead after 3 s anyway.
[[noreturn]] void quick_quit() {
    fprintf(stderr, "recomp3ds: quitting\n");
    recomp3ds::game_profile_report(true);
    rt64_3ds::set_paused(true);
    recomp3ds::audio_set_paused(true);
    threadCreate([](void*) {
        svcSleepThread(3000000000ll);
        fprintf(stderr, "recomp3ds: exit forced after 3 s\n");
        rt64_3ds::set_quitting();
        svcSleepThread(300000000ll);      // the renderer finishes its frame and goes idle
        finish_exit();
    }, nullptr, 16 * 1024, 0x20, -2, true);
    const u64 t0 = svcGetSystemTick();
    ultramodern::quit();
    ultramodern::join_saving_thread();
    const u64 t1 = svcGetSystemTick();
    rt64_3ds::wait_idle_for_exit();
    fprintf(stderr, "recomp3ds: save thread done in %lu ms, GPU idle %lu ms later\n",
            (unsigned long)((t1 - t0) * 1000 / SYSCLOCK_ARM11), (unsigned long)((svcGetSystemTick() - t1) * 1000 / SYSCLOCK_ARM11));
    finish_exit();
}

// Called by the runtime's main loop (which sleeps 1 ms between calls) on
// core 0, the game's core: it sleeps most of a VI itself so the main thread
// wakes ~60 times a second instead of 1000.
void update_gfx_inner();
void update_gfx(void*) {
    if (g_park_main) {
        g_main_parked = true;
        for (;;) svcSleepThread(1000000000ll);    // another thread is ending the process (park_main_thread)
    }
    update_gfx_inner();
    g_main_stage = 0;
    if (!g_exit_requested) svcSleepThread(15 * 1000000ll);
}

void update_gfx_inner() {
    recomp3ds::stall_watch_beat();      // the main thread ran (stall_watch.cpp)
    g_main_stage = 1;
    recomp3ds::settings_menu_update();  // scans the pad
    g_main_stage = 2;
    recomp3ds::screen_flush();
    g_main_stage = 3;
    recomp3ds::input_motion_update();
    g_main_stage = 4;
    // HOME opens the quit prompt (above) rather than the HOME Menu (run()
    // disallowed it from the start).
    if (!g_exit_requested && (aptCheckHomePressRejected() || take_power_press() || recomp3ds::autotest_take_home())) {
        if (home_prompt()) g_exit_requested = true;
    }
    g_main_stage = 5;
    {
        // SELECT (the game has no use for it): a tap opens or closes the
        // settings menu; held for a second it saves a screenshot (with the
        // Game page's Hold SELECT on Debug Capture, dbg_capture=1, a frame
        // capture for the host tools instead), and says so on the touch screen.
        static u64 select_since = 0;
        static bool fired = false;
        const u32 held = recomp3ds::input_raw_held() | recomp3ds::autotest_keys();   // settings_menu_update's scan
        if (update_rosalina_throttle(held)) {
            // Rosalina's combo. Its SELECT neither opens the settings menu
            // nor takes a screenshot, and no screenshot starts while the rest
            // of the combo may be on its way.
            select_since = 0;
            fired = true;
        }
        else if (held & KEY_SELECT) {
            const u64 now = svcGetSystemTick();
            if (select_since == 0) select_since = now;
            else if (!fired && now - select_since > SYSCLOCK_ARM11 && (held & rosalina_keys() & ~KEY_SELECT) == 0) {
                fired = true;
                if (recomp3ds::settings_debug_capture() == 2) {
                    rt64_3ds::request_capture_pair();
                    recomp3ds::screen_printf("\x1b[28;0H%-39s", "Saving a pair of frame captures...");
                }
                else if (recomp3ds::settings_debug_capture()) {
                    rt64_3ds::request_capture();
                    recomp3ds::screen_printf("\x1b[28;0H%-39s", "Saving a frame capture...");
                }
                else {
                    rt64_3ds::request_screenshot();
                    recomp3ds::screen_printf("\x1b[28;0H%-39s", "Saving a screenshot...");
                }
                gfxFlushBuffers();
            }
        }
        else {
            if (select_since != 0 && !fired) recomp3ds::settings_menu_toggle();
            select_since = 0;
            fired = false;
        }
        // The capture writer's news: saving, progress, saved, refused (one
        // is still being written), failed or stalled.
        // A final line (saved, failed, refused) goes away after 10 s; one
        // still in progress stays until the next.
        static int shown_seq = 0, shown_shot = 0;
        static u64 clear_at = 0;
        int seq = 0;
        const char* capture_line = rt64_3ds::capture_message(&seq);
        if (seq != shown_seq) {
            shown_seq = seq;
            recomp3ds::screen_printf("\x1b[28;0H%-39.39s", capture_line);
            gfxFlushBuffers();
            clear_at = rt64_3ds::capture_state() >= 2 ? svcGetSystemTick() + 10ull * SYSCLOCK_ARM11 : 0;
        }
        const int shot = rt64_3ds::screenshot_state();
        if (shot >= 2 && shown_shot != shot) {
            char line[48];
            if (shot == 2) snprintf(line, sizeof(line), "Screenshot %s", rt64_3ds::screenshot_name());
            else snprintf(line, sizeof(line), "Screenshot failed");
            recomp3ds::screen_printf("\x1b[28;0H%-39.39s", line);
            gfxFlushBuffers();
            clear_at = svcGetSystemTick() + 10ull * SYSCLOCK_ARM11;
        }
        shown_shot = shot;
        if (clear_at != 0 && svcGetSystemTick() >= clear_at) {
            clear_at = 0;
            recomp3ds::screen_printf("\x1b[28;0H%-39s", "");
            gfxFlushBuffers();
        }
    }
    g_main_stage = 6;
    // Once a second: frame rate and CPU load to the log and the touch screen.
    static u64 last_report = 0;
    u64 now = svcGetSystemTick();
    if (last_report == 0) {
        last_report = now;
    }
    else if (now - last_report >= SYSCLOCK_ARM11) {
        const u64 interval = now - last_report;
        last_report = now;
        const int busy0 = recomp3ds::loadmon_sample(0), busy1 = recomp3ds::loadmon_sample(1);
        const int busy2 = recomp3ds::loadmon_sample(2), busy3 = recomp3ds::loadmon_sample(3);
        const rt64_3ds::FrameStats& st = rt64_3ds::stats();
        // Audio microcode cost over the last second: ms of CPU and task count.
        unsigned ucode_ms = (unsigned)(g_ucode_ticks * 1000 / SYSCLOCK_ARM11);
        unsigned ucode_tasks = g_ucode_tasks;
        g_ucode_ticks = 0;
        g_ucode_tasks = 0;
        // Audio stall watchdog: tasks ran, then none for 2 s.
        {
            static bool seen = false, reported = false;
            static int idle = 0;
            if (ucode_tasks > 0) { seen = true; idle = 0; }
            else if (seen && !reported && ++idle >= 2) {
                reported = true;
                fprintf(stderr, "recomp3ds: AUDIO STALL: no audio task for 2 s\n");
                if (g_desc != nullptr && g_desc->on_audio_stall != nullptr && g_rdram != nullptr) g_desc->on_audio_stall(g_rdram);
                fflush(stderr);
            }
        }
        const recomp3ds::AudioCounters ac = recomp3ds::audio_take_counters();
        char game_stats[96] = "";
        if (g_desc != nullptr && g_desc->append_stats != nullptr && g_rdram != nullptr) {
            g_desc->append_stats(g_rdram, game_stats, sizeof(game_stats));
        }
        char rom_stats[96] = "";
        if (recomp3ds::rom_stream_active()) {
            uint32_t misses = 0, bytes = 0, waits = 0, wait_ms = 0, wait_max = 0;
            recomp3ds::rom_stream_take_stats(&misses, &bytes, &waits, &wait_ms, &wait_max);
            snprintf(rom_stats, sizeof(rom_stats), " rom %lu reads (%lu KB) waited %lu ms in %lu (max %lu)", (unsigned long)misses, (unsigned long)(bytes / 1024),
                     (unsigned long)wait_ms, (unsigned long)waits, (unsigned long)wait_max);
        }
        // The audio interpreter's unknown commands (and the differential
        // mode's mismatches, which only the host tool runs now): shown when
        // non-zero.
        char hle_stats[96] = "";
        {
            const recomp3ds::AudioHleStats& hs = g_audio_hle_family == recomp3ds::AudioHle::Aspmain ? recomp3ds::aspmain_hle_stats()
                                                                                                    : recomp3ds::naudio_hle_stats();
            if (hs.unknown_opcodes != 0 || hs.diff_mismatches != 0)
                snprintf(hle_stats, sizeof(hle_stats), " audio-hle unknown %lu mismatches %lu/%lu", (unsigned long)hs.unknown_opcodes,
                         (unsigned long)hs.diff_mismatches, (unsigned long)hs.diff_tasks);
            if (hs.inexact != 0) {
                const size_t used = strlen(hle_stats);
                snprintf(hle_stats + used, sizeof(hle_stats) - used, " inexact %lu", (unsigned long)hs.inexact);
            }
        }
        // The audio interpreter's time by command (aspMain), ms in the
        // interval: which of its loops a faster interpreter must target.
        std::string hle_ms;
        char hle_row[48] = "";
        if (g_audio_hle && g_audio_hle_family == recomp3ds::AudioHle::Aspmain) {
            static const char* const kOps[16] = { "nop", "adpcm", "clear", "envmix", "loadbuf", "resamp", "savebuf", "segment",
                                                  "setbuff", "setvol", "dmemmv", "loadadp", "mixer", "interlv", "polef", "setloop" };
            static uint32_t prev_ticks[16] = {};
            const recomp3ds::AudioHleStats& hs = recomp3ds::aspmain_hle_stats();
            unsigned ms[16], order[16];
            for (int i = 0; i < 16; i++) {
                ms[i] = (unsigned)((uint64_t)(uint32_t)(hs.op_ticks[i] - prev_ticks[i]) * 1000 / SYSCLOCK_ARM11);
                prev_ticks[i] = hs.op_ticks[i];
                order[i] = (unsigned)i;
            }
            for (int i = 1; i < 16; i++)      // by time, largest first
                for (int j = i; j > 0 && ms[order[j]] > ms[order[j - 1]]; j--) { const unsigned t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
            size_t r = 0;
            for (int i = 0; i < 16 && ms[order[i]] > 0; i++) {
                hle_ms += (hle_ms.empty() ? " hle ms " : " ") + std::string(kOps[order[i]]) + " " + std::to_string(ms[order[i]]);
                if (i < 5 && r + 10 < sizeof(hle_row)) r += (size_t)snprintf(hle_row + r, sizeof(hle_row) - r, "%s%.2s%u", r ? " " : "hle ", kOps[order[i]], ms[order[i]]);
            }
        }
        // Each game thread's share of the interval and its wake-ups a second
        // (ultramodern's accounting at the thread switches): how much of
        // core 0 is the game's logic, its audio synthesizer, its scheduler;
        // what loadmon's core 0 figure has beyond the total is the host's
        // own threads and the switches themselves.
        std::string thread_stats;
        char thread_row[48] = "";
        {
            ultramodern::ThreadLoad loads[16];
            static ultramodern::ThreadLoad prev[16];
            static size_t prev_n = 0;
            const size_t n = ultramodern::get_thread_loads(loads, 16);
            const u64 span = interval != 0 ? interval : 1;
            unsigned total_pct = 0, total_wakes = 0;
            size_t r = 0;
            for (size_t i = 0; i < n; i++) {
                uint32_t ticks = loads[i].ticks, wakeups = loads[i].wakeups;
                for (size_t p = 0; p < prev_n; p++) {
                    if (prev[p].thread == loads[i].thread) { ticks -= prev[p].ticks; wakeups -= prev[p].wakeups; break; }
                }
                const unsigned pct = (unsigned)((u64)ticks * 100 / span);
                const unsigned wakes = (unsigned)((u64)wakeups * SYSCLOCK_ARM11 / span);
                total_pct += pct;
                total_wakes += wakes;
                if (pct == 0 && wakes == 0) continue;    // idle: left out
                std::string name = std::to_string(loads[i].thread);
                if (g_rdram != nullptr && g_desc != nullptr && g_desc->get_game_thread_name != nullptr) {
                    name = g_desc->get_game_thread_name(reinterpret_cast<const OSThread*>(g_rdram + (loads[i].thread & 0x7FFFFFFFu)));
                    if (name.rfind("[Game] ", 0) == 0) name.erase(0, 7);
                }
                thread_stats += (thread_stats.empty() ? " threads " : ", ") + name + " " + std::to_string(pct) + "% (" + std::to_string(wakes) + "/s)";
                if (r + 12 < sizeof(thread_row)) r += (size_t)snprintf(thread_row + r, sizeof(thread_row) - r, "%s%.5s %u", r ? " " : "", name.c_str(), pct);
            }
            if (n > 0) thread_stats += " = " + std::to_string(total_pct) + "%, " + std::to_string(total_wakes) + " wakes/s";
            if (r + 10 < sizeof(thread_row)) snprintf(thread_row + r, sizeof(thread_row) - r, " sw%u", total_wakes);
            memcpy(prev, loads, n * sizeof(loads[0]));
            prev_n = n;
        }
        char dsp_stats[352] = "";
        if (recomp3ds::dsp_synth_enabled()) {
            const recomp3ds::DspSynthStats ds = recomp3ds::dsp_synth_take_stats();
            // OpenDSP's own load: the last DSP frame's share of its time, the
            // peak since the last line, and the frames it rendered late (the
            // DSP overloaded: its output, and the synth's clock, fall behind).
            opendspStats os = {};
            os.struct_size = sizeof(os);
            const bool have_os = recomp3ds::audio_opendsp() && R_SUCCEEDED(opendspGetStats(&os, true));
            snprintf(dsp_stats, sizeof(dsp_stats), " dsp-synth %lu playing, %lu starts, %lu events, busy %lu us (decode %lu, events %lu), %lu starved, %lu ms late, %lu remaps, %lu callbacks, %lu ndsp-dropped, reverb %lu us, DSP load %d%% max %d%% late %lu, %lu lists skipped, %lu unplayable, %lu taken",
                     (unsigned long)ds.playing, (unsigned long)ds.starts, (unsigned long)ds.events, (unsigned long)ds.decode_us,
                     (unsigned long)ds.decode_only_us, (unsigned long)ds.apply_us, (unsigned long)ds.starved, (unsigned long)ds.late,
                     (unsigned long)ds.remaps, (unsigned long)ds.callbacks, (unsigned long)ds.ndsp_dropped,
                     (unsigned long)ds.reverb_us, have_os ? (int)(os.load * 100.0f + 0.5f) : -1, have_os ? (int)(os.load_max * 100.0f + 0.5f) : -1,
                     have_os ? (unsigned long)os.late_frames : 0ul, (unsigned long)ds.lists_skipped, (unsigned long)ds.unplayable, (unsigned long)ds.taken);
        }
        char want_fps[240] = "";
        if (st.game_fps > 0) snprintf(want_fps, sizeof(want_fps), ", game asks %d", st.game_fps);
        if (st.dl_skipped_per_sec > 0) {
            // The frame cap passed over some: how many were drawn.
            const size_t used = strlen(want_fps);
            snprintf(want_fps + used, sizeof(want_fps) - used, ", %d drawn, %d passed over", st.dl_per_sec - st.dl_skipped_per_sec, st.dl_skipped_per_sec);
        }
        if (rt64_3ds::settings().frame_cap == 2 && g_desc != nullptr && g_desc->render.frame_interpolation) {
            // Frame interpolation: frames shown, the in-betweens among them,
            // and the lists the game asked 30 for that got none.
            const size_t used = strlen(want_fps);
            snprintf(want_fps + used, sizeof(want_fps) - used, ", %d shown (%d in-between, %d without%s%s)", st.presented_per_sec, st.inbetween_per_sec,
                     st.inbetween_dropped_per_sec, st.inbetween_reasons[0] ? ": " : "", st.inbetween_reasons);
        }
        // log_level 1 logs the figures every 10 s, 0 not at all (log.cpp).
        static unsigned stats_tick = 0;
        stats_tick++;
        const int log_lv = recomp3ds::log_level();
        const bool log_stats = log_lv >= 2 || (log_lv == 1 && stats_tick % 10 == 0);
        // Core 2 when watched (not with two cores), and a New 3DS's core 3
        // when the system lets the application use it.
        char core2[16] = "", core3[16] = "";
        if (busy2 >= 0) snprintf(core2, sizeof(core2), " core2 %d%%", busy2);
        if (busy3 >= 0) snprintf(core3, sizeof(core3), " core3 %d%%", busy3);
        // The recomp heap (recomp_alloc, o1heap inside RDRAM at the fixed
        // heap_rdram_start without mods): what the game's patches take, for
        // sizing RECOMP_MEM_SIZE_MB (Dinosaur Planet's ReAsset).
        char rheap[64] = "";
#ifdef RECOMP_NO_MODS
        const uint32_t rheap_addr = (uint32_t)recomp::heap_rdram_start;
#else
        // With mods the heap sits above them: where the runtime put it
        // (librecomp heap_rdram_address, a runtime with that patch).
        const uint32_t rheap_addr = recomp::heap_rdram_address != nullptr ? recomp::heap_rdram_address() : 0;
#endif
        if (g_rdram != nullptr && rheap_addr != 0) {
            const O1HeapDiagnostics d = o1heapGetDiagnostics((const O1HeapInstance*)(g_rdram + (rheap_addr - 0x80000000u)));
            snprintf(rheap, sizeof(rheap), " rheap %lu/%lu KB (peak %lu, oom %lu)", (unsigned long)(d.allocated / 1024), (unsigned long)(d.capacity / 1024),
                     (unsigned long)(d.peak_allocated / 1024), (unsigned long)d.oom_count);
        }

        // The preemption gate's answers a second: events that preempted the
        // game's code, and events it held back (the audio had enough).
        char preempt_stats[48];
        {
            const uint32_t raised = g_preempts_raised, held = g_preempts_held;
            g_preempts_raised = g_preempts_raised - raised;
            g_preempts_held = g_preempts_held - held;
            const u64 span = interval != 0 ? interval : 1;
            snprintf(preempt_stats, sizeof(preempt_stats), " preempt %lu/s held %lu/s", (unsigned long)((u64)raised * SYSCLOCK_ARM11 / span),
                     (unsigned long)((u64)held * SYSCLOCK_ARM11 / span));
        }
        if (log_stats) fprintf(stderr, "stats: %d dl/s%s (late %d, max gap %.0f ms) core0 %d%% core1 %d%%%s%s ucode %u ms/s in %u tasks audio %zu frames queued, in %lu/s at %lu Hz, underruns %lu dropped %lu low water %lu heap %lu KB%s%s%s%s%s%s%s\n",
                st.dl_per_sec, want_fps, st.late_frames, st.max_gap_ms, busy0, busy1, core2, core3, ucode_ms, ucode_tasks, recomp3ds::audio_frames_queued(),
                (unsigned long)ac.submitted, (unsigned long)ac.rate, (unsigned long)ac.underruns, (unsigned long)ac.dropped, (unsigned long)(ac.low_water == 0xFFFFFFFFu ? 0u : ac.low_water),
                (unsigned long)(mallinfo().arena / 1024), rheap, hle_stats, hle_ms.c_str(), preempt_stats, rom_stats, game_stats, thread_stats.c_str());
        // On a line of its own: the log cuts lines at 512 characters.
        if (log_stats && dsp_stats[0] != '\0') fprintf(stderr, "%s\n", dsp_stats + 1);
        // dbg_profile 2 or 3: the game's hottest functions, every 10 s whatever the log level.
        if (stats_tick % 10 == 0) recomp3ds::game_profile_report(false);
        // One 40-column row: frames drawn and each core's load.
        char line[64];
        // Frames drawn (the frame cap passes some over; frame interpolation
        // adds its in-betweens).
        const int shown_fps = rt64_3ds::settings().frame_cap == 2 && g_desc != nullptr && g_desc->render.frame_interpolation
                                  ? st.presented_per_sec : st.dl_per_sec - st.dl_skipped_per_sec;
        // All four cores (a New 3DS's core 3 when the system lets the
        // application use it) fit the row only as c0-c3.
        // A core without a monitor (none until the game is up, and only as
        // many as the thread limit leaves room for: loadmon_resume) is left
        // out rather than shown as -1%.
        const int busy[4] = { busy0, busy1, busy2, busy3 };
        int watched = 0;
        for (int c = 0; c < 4; c++) watched += busy[c] >= 0;
        int used = snprintf(line, sizeof(line), "%3d fps", shown_fps);
        for (int c = 0; c < 4 && used < (int)sizeof(line); c++) {
            if (busy[c] < 0) continue;
            used += snprintf(line + used, sizeof(line) - used, watched > 3 ? " c%d %3d%%" : " cpu%d %3d%%", c, busy[c]);
        }
        // Performance monitor off: the row stays blank (settings_menu.cpp).
        if (recomp3ds::settings_perf_monitor()) recomp3ds::screen_printf("\x1b[2;0H%-39.39s\n", line);
        // settings.ini's dbg_rows=1: the game threads' shares (wake-ups a
        // second last) and the audio rows below.
        const bool debug_rows = recomp3ds::settings_debug_rows();
        if (debug_rows) recomp3ds::screen_printf("\x1b[3;0H%-39.39s", thread_row);
        // The audio pipeline's counters: tasks run a second, frames the game
        // handed over a second against the rate, frames the DSP still holds,
        // underruns and frames dropped for a full ring.
        // lw: the fewest frames the DSP held when a buffer arrived (near 0:
        // it ran short); q: frames queued now; ur: underruns caught.
        const unsigned long low_water = ac.low_water == 0xFFFFFFFFu ? 0ul : (unsigned long)ac.low_water;
        snprintf(line, sizeof(line), "aud %ut in %lu q %zu lw %lu ur %lu", ucode_tasks, (unsigned long)ac.submitted,
                 recomp3ds::audio_frames_queued(), low_water, (unsigned long)ac.underruns);
        if (debug_rows) {
            recomp3ds::screen_printf("\x1b[27;0H%-39.39s", line);
            recomp3ds::screen_printf("\x1b[29;0H%-39.39s", hle_row);   // the interpreter's ms a second by command
        }
    }
    // Watchdog: a frame that stays in the replay or the GPU wait for 4 s is
    // a hung GPU; say which draw it was on, once.
    g_main_stage = 7;
    // The load monitor's idle threads, back once the game has made its own
    // (loadmon_resume: only with thread slots to spare).
    {
        static bool resumed = false;
        if (!resumed && rt64_3ds::progress().frames >= 300) {
            resumed = true;
            recomp3ds::loadmon_resume();
        }
    }
    {
        static u32 last_frames = 0; static u64 since = 0; static bool reported = false;
        const rt64_3ds::Progress& pg = rt64_3ds::progress();
        if (pg.frames != last_frames || pg.phase == 0 || pg.phase == 1) { last_frames = pg.frames; since = now; }
        else if (!reported && since != 0 && now - since > 4ull * SYSCLOCK_ARM11) {
            reported = true;
            fprintf(stderr, "recomp3ds: WATCHDOG: no frame for 4 s\n");
            rt64_3ds::dump_progress();
        }
    }
    g_main_stage = 8;
    if (!recomp3ds::apt_main_loop() || g_exit_requested) quick_quit();
}

// The runtime shows a message box just before it quits, so everything logged
// goes onto the card now: the exit that follows may not get that far.
void message_box(const char* msg) {
    fprintf(stderr, "[message] %s\n", msg);
    recomp3ds::screen_printf("\n%s\n", msg);
    recomp3ds::log_flush();
}

std::string game_thread_name(const OSThread* t) {
    if (g_desc != nullptr && g_desc->get_game_thread_name != nullptr) {
        return g_desc->get_game_thread_name(t);
    }
    return "Game Thread " + std::to_string(t->id);
}

std::unique_ptr<ultramodern::renderer::RendererContext>
make_render_context(uint8_t* rdram, ultramodern::renderer::WindowHandle handle, bool developer_mode) {
    if (g_desc != nullptr && g_desc->null_renderer) {
        return rt64_3ds::create_null_render_context(rdram, handle, developer_mode);
    }
    return rt64_3ds::create_render_context(rdram, handle, developer_mode);
}

// libctru splits the process's memory between the application heap and the
// linear heap at start (a weak function, replaced here). Its default gives
// the linear heap up to 32 MB and caps the application heap at 24 MB when
// memory is short: on an Old 3DS (64 MB) that leaves no room for the N64's
// RDRAM beside everything else. Here the linear heap (what does not fit in
// VRAM, the draw lists, audio buffers: under 8 MB in use in DK64) gets
// 32 MB when there is plenty, as before on a New 3DS, and 16 MB otherwise;
// the application heap gets the rest.
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
extern "C" u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;
extern "C" void __system_allocateHeaps(void) {
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
    s64 max_commit = 0, current_commit = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&max_commit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&current_commit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    const u32 remaining = (u32)(max_commit - current_commit) & ~0xFFFu;
#ifdef RT64_3DS_LINEAR_HEAP_MB
    // The game's own choice (CMake RT64_3DS_LINEAR_HEAP_MB): Dinosaur Planet
    // takes 16 MB so its 64 MB ROM fits the application heap beside RDRAM.
    __ctru_linear_heap_size = (u32)RT64_3DS_LINEAR_HEAP_MB << 20;
    if (__ctru_linear_heap_size > remaining / 2) __ctru_linear_heap_size = remaining / 2;
#else
    __ctru_linear_heap_size = remaining >= (96u << 20) ? (32u << 20) : (16u << 20);
#endif
    __ctru_heap_size = remaining - __ctru_linear_heap_size;
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE)))) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE)))) svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char*)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}

void log_memory(const char* when) {
    // The memory the process got: libctru gives all of it, less the
    // executable, to the two heaps at start, so heap + linear heap + the
    // executable is the memory mode (64, 96, 124 MB...). The region's own
    // size says the same on the console (Azahar reports 96 MB there while
    // handing out 124 MB), and its free space reads 0 after the split.
    const struct mallinfo mi = mallinfo();
    unsigned threads = 0, thread_limit = 0;
    recomp3ds::thread_budget(&threads, &thread_limit);
    fprintf(stderr, "recomp3ds: %s: heap %lu KB + linear heap %lu KB (%s; app region %lu KB); heap in use %lu KB (%lu KB taken), linear free %lu KB; threads %u of %u\n", when,
            (unsigned long)(envGetHeapSize() / 1024), (unsigned long)(envGetLinearHeapSize() / 1024),
            envIsHomebrew() ? ".3dsx" : "title",
            (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024),
            (unsigned long)(mi.uordblks / 1024), (unsigned long)(mi.arena / 1024),
            (unsigned long)(linearSpaceFree() / 1024), threads, thread_limit);
}

}   // namespace

// The process's threads in use and its limit (the resource limit's
// RESLIMIT_THREAD: 32 for an application). false when it can't be read.
bool recomp3ds::thread_budget(unsigned* used, unsigned* limit) {
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) return false;
    ResourceLimitType name = RESLIMIT_THREAD;
    s64 cur = 0, max = 0;
    const bool ok = R_SUCCEEDED(svcGetResourceLimitCurrentValues(&cur, reslimit, &name, 1)) &&
                    R_SUCCEEDED(svcGetResourceLimitLimitValues(&max, reslimit, &name, 1));
    svcCloseHandle(reslimit);
    if (!ok) return false;
    *used = (unsigned)cur;
    *limit = (unsigned)max;
    return true;
}

namespace {

// The CPU clock, from a loop of single-cycle ALU ops timed against the system
// tick (268 MHz whatever the CPU runs at). Best of three to ride out preemption.
u32 measure_cpu_mhz() {
    constexpr u32 kIters = 100000, kOpsPerIter = 64 + 2;
    u64 best = UINT64_MAX;
    for (int run = 0; run < 3; run++) {
        u32 n = kIters, a = 0;
        u64 t0 = svcGetSystemTick();
        __asm__ volatile(
            "1:\n"
            ".rept 64\n"
            "add %1, %1, #1\n"
            ".endr\n"
            "subs %0, %0, #1\n"
            "bne 1b\n"
            : "+r"(n), "+r"(a) : : "cc");
        u64 ticks = svcGetSystemTick() - t0;
        if (ticks < best) best = ticks;
    }
    return (u32)((u64)kIters * kOpsPerIter * (SYSCLOCK_ARM11 / 1000) / best / 1000);
}

// Average latency of a dependent load walk over 1 MB: slow from FCRAM, far
// quicker when the New 3DS L2 cache (2 MB) is on.
u32 measure_load_ns() {
    constexpr u32 kNodes = (1024 * 1024) / 32, kHops = 100000;
    u32* buf = static_cast<u32*>(malloc(kNodes * 32));
    u32* order = static_cast<u32*>(malloc(kNodes * sizeof(u32)));
    if (buf == nullptr || order == nullptr) { free(buf); free(order); return 0; }
    // One random cycle through all nodes, 32 bytes (one cache line) apart.
    for (u32 i = 0; i < kNodes; i++) order[i] = i;
    u32 seed = 12345;
    for (u32 i = kNodes - 1; i > 0; i--) {
        seed = seed * 1103515245u + 12345u;
        u32 j = (seed >> 8) % (i + 1);
        u32 t = order[i]; order[i] = order[j]; order[j] = t;
    }
    for (u32 i = 0; i < kNodes; i++) {
        buf[order[i] * 8] = order[(i + 1) % kNodes] * 8;
    }
    free(order);
    u32 p = 0;
    for (u32 i = 0; i < kNodes; i++) p = buf[p];    // warm up
    u64 t0 = svcGetSystemTick();
    for (u32 i = 0; i < kHops; i++) p = buf[p];
    u64 ticks = svcGetSystemTick() - t0;
    volatile u32 sink = p; (void)sink;
    free(buf);
    return (u32)(ticks * 1000000000ull / SYSCLOCK_ARM11 / kHops);
}

u32 log_cpu(const char* when) {
    u32 mhz = measure_cpu_mhz();
    // loadmon's calibrations hold at the clock they were taken at: the
    // two clocks are 268 and 804 MHz (exactly 1:3).
    recomp3ds::loadmon_set_mhz(mhz > 500 ? 804 : 268);
    fprintf(stderr, "recomp3ds: %s: CPU ~%lu MHz, 1 MB load walk %lu ns/load\n", when,
            (unsigned long)mhz, (unsigned long)measure_load_ns());
    return mhz;
}

// The New 3DS clock and L2 cache (settings menu: CPU speed). Off, a New 3DS
// runs at an Old 3DS's 268 MHz without L2 - the CPU side of an Old 3DS,
// though it keeps the fourth core and the memory.
bool g_speedup = true;
bool g_clock_booted = false;

}   // namespace

void recomp3ds::set_cpu_speed(bool new3ds) {
    g_speedup = new3ds;
    if (!g_clock_booted) return;       // run() applies the saved choice at boot
    osSetSpeedupEnable(new3ds);
    log_cpu(new3ds ? "CPU speed set to New 3DS" : "CPU speed set to Old 3DS");
}

const char* recomp3ds::base_path() { return g_base_path; }

void recomp3ds::request_exit() { g_exit_requested = true; }

// libctru's aptMainLoop jumps to the HOME Menu on POWER (for its power-off
// menu), whatever aptSetHomeAllowed says. With no HOME Menu behind the game
// that would start it, so then a jump request is a POWER press for the quit
// prompt (update_gfx_inner), counted once while it stands.
bool recomp3ds::apt_main_loop() {
    if (!g_no_home_menu) return aptMainLoop();
    aptHandleSleep();
    static bool standing = false;
    const bool jump = aptShouldJumpToHome();
    if (jump && !standing) {
        fprintf(stderr, "recomp3ds: POWER (no HOME Menu): the quit prompt\n");
        g_power_pressed = true;
    }
    standing = jump;
    return !aptShouldClose();
}

// newlib's abort and assert, replaced: see fatal().
extern "C" void abort(void) {
    fatal("abort() was called");
}
extern "C" void __assert_func(const char* file, int line, const char* func, const char* expr) {
    char what[256];
    snprintf(what, sizeof(what), "assertion \"%s\" failed in %s (%s:%d)", expr != nullptr ? expr : "?", func != nullptr ? func : "?",
             file != nullptr ? file : "?", line);
    fatal(what);
}

int recomp3ds::run(const GameDesc& desc) {
    g_desc = &desc;
    svcGetThreadId(&g_main_thread_id, CUR_THREAD_HANDLE);
    // The main thread (the pad, APT, the prompts, the Rosalina throttle)
    // above the game's threads (0x30), with the VI and timer threads,
    // however it was started: level with the game on its core it waited
    // for the game to block.
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x28);
    // HOME opens the quit prompt from the start, the loading included
    // (update_gfx_inner; the HOME Menu is never offered).
    aptSetHomeAllowed(false);
    std::set_new_handler(on_new_failed);
    std::set_terminate(on_terminate);
    atexit(on_exit_called);

    gfxInitDefault();
    // Status text on the touch screen (screen_printf).
    recomp3ds::screen_init(consoleInit(GFX_BOTTOM, nullptr));
    if (desc.render.hud_on_bottom_supported) recomp3ds::screen_reserve_shadow();
    if (__3dslink_host.s_addr != 0) {
        link3dsStdio();
    }
    snprintf(g_base_path, sizeof(g_base_path), "sdmc:/3ds/%s", desc.sd_dir);
    mkdir(g_base_path, 0777);
    recomp3ds::log_init(g_base_path);          // stderr: debug log + <base>/log.txt
    recomp3ds::autotest_load(g_base_path);
    bool is_new_3ds = false;
    APT_CheckNew3DS(&is_new_3ds);
    fprintf(stderr, "recomp3ds: %s starting on %s 3DS\n", desc.render.game_name, is_new_3ds ? "a New" : "an Old");
    fprintf(stderr, "recomp3ds: %d libultra matrix helpers as host functions (RT64_3DS_GU_NATIVE, with the game's config ignoring them)\n", recomp3ds::gu_native_count());
    recomp3ds::screen_printf("%s\n", desc.render.game_name);
    log_memory("boot");
    if (!is_new_3ds) {
        old3ds_check_layout();
        old3ds_quiet_start();
    }
    // Before the settings: a loaded setting's on_change may pick another map,
    // and the Controls page's defaults are the game's own.
    recomp3ds::input_set_base_map(desc.button_map, desc.button_map_count);
    recomp3ds::input_set_map(desc.button_map, desc.button_map_count);
    recomp3ds::input_set_controller_pak(desc.controller_pak);
    recomp3ds::settings_menu_init(g_base_path, desc);
    {
        // dbg_slow_gfx_ms / dbg_slow_audio_ms: pad every display list and
        // audio task, to mimic a slower console in the emulator.
        const recomp3ds::DebugSettings& dbg = recomp3ds::debug_settings();
        if (dbg.slow_gfx_ms > 0 || dbg.slow_audio_ms > 0) {
            g_slow_audio_ms = dbg.slow_audio_ms;
            rt64_3ds::set_debug_gfx_delay_ms(dbg.slow_gfx_ms);
            fprintf(stderr, "recomp3ds: dbg_slow: +%d ms per display list, +%d ms per audio task\n", dbg.slow_gfx_ms, dbg.slow_audio_ms);
        }
        g_preempt_audio_ms = dbg.preempt_audio_ms;
        ultramodern::set_preempt_gate(&preempt_gate);
        fprintf(stderr, "recomp3ds: audio %s priority (preempting under %d ms when high)\n", g_audio_high_priority ? "high" : "low or off",
                g_preempt_audio_ms);
    }
    {
        // The ROM in memory, or read from the SD card as the game needs it:
        // the game's choice for this console (GameDesc::rom_new3ds /
        // rom_old3ds), unless settings.ini's rom_stream says (1 in memory, 2
        // from the SD card). Auto holds it when the heap has room for it
        // beside RDRAM, the list reader's room when the layout below will
        // start it (RenderDesc::read_room) and what the rest of the
        // port takes (GameDesc::rom_room_mb, the game's measured figure),
        // else streams.
        const int mode = recomp3ds::settings_rom_stream();
        const recomp3ds::GameDesc::RomPlace place = is_new_3ds ? desc.rom_new3ds : desc.rom_old3ds;
        char rom_path[192];
        snprintf(rom_path, sizeof(rom_path), "%s/%s.z64", g_base_path, (const char*)desc.game_id.c_str());
        struct stat rom_st;
        const uint64_t rom_bytes = stat(rom_path, &rom_st) == 0 ? (uint64_t)rom_st.st_size : (32u << 20);
        const uint64_t room = (uint64_t)(desc.rom_room_mb > 0 ? desc.rom_room_mb : 24) << 20;
        // The layout's test below (settings().read_core), before core 1 is
        // granted.
        const int cores_row = recomp3ds::settings_cores();
        const bool two_cores = !is_new_3ds || cores_row != 0;
        const bool game_on_0 = cores_row == 2 || (cores_row == 0 && desc.two_cores_game_on_core0);
        const bool reader = two_cores && game_on_0 && desc.two_cores_read_on_game_core;
        const uint64_t reader_room = reader ? (uint64_t)rt64_3ds::read_room_bytes(desc.render.read_room) : 0;
        const uint64_t need = rom_bytes + recomp::mem_size + room + reader_room;
        const uint64_t heap = envGetHeapSize();
        const bool heap_short = heap < need;
        using RomPlace = recomp3ds::GameDesc::RomPlace;
        const bool stream = mode == 2 || (mode == 0 && (place == RomPlace::Stream || (place == RomPlace::Auto && heap_short)));
        if (stream) recomp3ds::rom_stream_install((size_t)desc.rom_cache_mb << 20, (size_t)desc.rom_block_kb << 10);
        const char* why = mode != 0 ? ", settings.ini"
                        : place != RomPlace::Auto ? ", the game's choice"
                        : heap_short ? ", auto: the heap is short" : ", auto: it fits";
        char reader_part[48] = "";
        if (reader_room != 0) snprintf(reader_part, sizeof(reader_part), " + list reader %lu KB", (unsigned long)(reader_room >> 10));
        fprintf(stderr, "recomp3ds: ROM %s (rom_stream %d%s): heap %lu KB, ROM %lu MB + RDRAM %lu MB + room %lu MB%s = %lu KB\n",
                stream ? "read from the SD card as needed" : "held in memory", mode, why,
                (unsigned long)(heap >> 10), (unsigned long)(rom_bytes >> 20), (unsigned long)(recomp::mem_size >> 20),
                (unsigned long)(room >> 20), reader_part, (unsigned long)(need >> 10));
        if (!stream && heap_short)
            fprintf(stderr, "recomp3ds: the ROM held in a heap %lu MB short of the game's need: expect failed allocations\n",
                    (unsigned long)((need - heap + (1u << 20) - 1) >> 20));
    }
    u32 cpu_mhz = log_cpu("boot");
    g_clock_booted = true;
    if (is_new_3ds && g_speedup) {
        // The exheader asks for 804 MHz and the L2 cache, but on hardware the
        // CIA still starts at 268 MHz without L2 (measured: 271 MHz, 230 ns
        // loads; 816 MHz, 33 ns after this). libctru re-applies it after
        // every HOME Menu visit.
        osSetSpeedupEnable(true);
        cpu_mhz = log_cpu("after speedup request");
    }
    {
        char sub[160];
        snprintf(sub, sizeof(sub), "%s/saves", g_base_path);
        mkdir(sub, 0777);
    }
    recomp::register_config_path(std::filesystem::path(g_base_path));

    recomp3ds::audio_set_margin_frames(desc.audio_margin_frames);
    recomp3ds::audio_init();
    rt64_3ds::set_render_desc(desc.render);
    rt64_3ds::set_data_dir(g_base_path);   // the renderer's debug switches and captures

    // The runtime looks for <config>/<game_id>.z64; put the ROM there by that name.
    // The game's init runs after the runtime's last mod scan and just before
    // the mods load: the built-in mods' saved state goes in there first.
    {
        recomp::GameEntry entry = desc.entry;
        g_game_on_init = entry.on_init_callback;
        entry.on_init_callback = [](uint8_t* rdram, recomp_context* ctx) {
            g_rdram = rdram;
            recomp3ds::settings_apply_mods();
            if (g_game_on_init != nullptr) g_game_on_init(rdram, ctx);
        };
        recomp::register_game(entry);
    }
    if (desc.register_overlays) {
        desc.register_overlays();
    }
    if (desc.register_patches) {
        desc.register_patches();
    }
    // Hashes <config>/<game_id>.z64 and marks the game valid; is_rom_valid
    // only reads that set. (A ROM with the wrong hash stays on the 3DS, nmr 0036.)
    recomp::check_all_stored_roms();

    ultramodern::renderer::callbacks_t renderer_callbacks{};
    renderer_callbacks.create_render_context = make_render_context;

    ultramodern::audio_callbacks_t audio_callbacks{};
    audio_callbacks.queue_samples = recomp3ds::audio_queue_samples;
    audio_callbacks.get_frames_remaining = recomp3ds::audio_frames_remaining;
    audio_callbacks.set_frequency = recomp3ds::audio_set_frequency;

    ultramodern::input::callbacks_t input_callbacks{};
    input_callbacks.poll_input = recomp3ds::input_poll;
    input_callbacks.get_input = recomp3ds::input_get;
    input_callbacks.set_rumble = recomp3ds::input_set_rumble;
    input_callbacks.get_connected_device_info = recomp3ds::input_device_info;

    ultramodern::gfx_callbacks_t gfx_callbacks{};
    gfx_callbacks.create_gfx = create_gfx;
    gfx_callbacks.create_window = create_window;
    gfx_callbacks.update_gfx = update_gfx;

    ultramodern::events::callbacks_t events_callbacks{};
    ultramodern::error_handling::callbacks_t error_callbacks{};
    error_callbacks.message_box = message_box;
    ultramodern::threads::callbacks_t threads_callbacks{};
    threads_callbacks.get_game_thread_name = game_thread_name;

    recomp::Configuration cfg{};
    cfg.project_version = desc.project_version;
    cfg.rsp_callbacks = desc.rsp;
    // Time the audio microcode: the game's callback hands back the ucode
    // function and this trampoline runs it under the tick counter.
    g_game_get_ucode = desc.rsp.get_rsp_microcode;
    g_audio_hle = desc.audio_hle;
    ultramodern::set_async_audio_tasks(desc.audio_async);
    g_audio_hle_family = desc.audio_hle_family;
    recomp3ds::naudio_hle_set_variant(desc.audio_hle_variant);
    if (g_game_get_ucode != nullptr) {
        cfg.rsp_callbacks.get_rsp_microcode = timed_get_ucode;
    }
    cfg.renderer_callbacks = renderer_callbacks;
    cfg.audio_callbacks = audio_callbacks;
    cfg.input_callbacks = input_callbacks;
    cfg.gfx_callbacks = gfx_callbacks;
    cfg.events_callbacks = events_callbacks;
    cfg.error_handling_callbacks = error_callbacks;
    cfg.threads_callbacks = threads_callbacks;
    cfg.message_queue_control.requeue_timer = false;

    if (!recomp::is_rom_valid(desc.game_id)) {
        char rom_path[192];
        snprintf(rom_path, sizeof(rom_path), "%s/%s.z64", g_base_path, (const char*)desc.game_id.c_str());
        struct stat st;
        const bool present = stat(rom_path, &st) == 0;
        if (present) recomp3ds::screen_printf("\n%s is not the ROM this game needs (another version, or damaged).\n", rom_path);
        else recomp3ds::screen_printf("\nNo ROM: put it at %s\n", rom_path);
        if (desc.rom_hint != nullptr) recomp3ds::screen_printf("\n%s\n", desc.rom_hint);
        recomp3ds::screen_printf("\nPress START to exit.\n");
        fprintf(stderr, "recomp3ds: %s at %s\n", present ? "the wrong ROM (its hash)" : "no ROM", rom_path);
        while (recomp3ds::apt_main_loop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank();
        }
        gfxExit();
        return 1;
    }

    // The audio microcode interpreter shares core 2 with the renderer and
    // outranks it there, so every audio task stalls a frame. Core 1 (the
    // system core, time-limited for applications) takes it when available.
    // The game's N64 threads go to core 1 and the renderer, the audio task
    // and the DSP synthesizer to core 0 on an Old 3DS, which has no core 2:
    // the renderer is the larger load, and core 0 is the core the system
    // does not share. Goemon at the Old clock with two cores drew 17.5
    // frames a second with the renderer squeezed into core 1's share and
    // 24.4 swapped (three cores: 26.9; New 3DS, CPU speed Old 3DS,
    // 2026-10-03). The Cores row (settings.ini cores, read at start) picks
    // that layout on a New 3DS too, to test an Old 3DS on one.
    {
        (void)cpu_mhz;
        const int cores_row = recomp3ds::settings_cores();
        const bool two_cores = !is_new_3ds || cores_row != 0;
        const bool core2 = !two_cores;
        // With two cores, which one the game gets (GameDesc::two_cores_game_on_core0).
        const bool game_on_0 = cores_row == 2 || (cores_row == 0 && desc.two_cores_game_on_core0);
        g_sp_core = core2 ? 2 : 0;
        g_gfx_core = core2 ? 2 : 0;
        g_watch_cores = core2 ? 0x5 : 0x1;
        {
            // PM refuses a limit above the exheader's MaxCpu (low 7 bits):
            // take the highest it accepts. More than 80 is accepted and
            // ignored (a New 3DS, as a CIA and as a .3dsx). The kernel
            // reads 1-89 as a percentage (90 and up as other things); an
            // Old 3DS asks for GameDesc::old3ds_core1_limit first.
            hold_rosalina_menu_shut();
            u32 limit = 0;
            Result rc = -1;
            const u32 first = is_new_3ds ? 80u : (u32)std::clamp(desc.old3ds_core1_limit, 20, 89);
            static const u32 kTry[] = { 80, 70, 60, 50, 40, 30, 25, 20 };
            rc = APT_SetAppCpuTimeLimit(first);
            const Result first_rc = rc;
            for (u32 pct : kTry) {
                if (R_SUCCEEDED(rc)) break;
                if (pct < first) rc = APT_SetAppCpuTimeLimit(pct);
            }
            APT_GetAppCpuTimeLimit(&limit);
            if (first > 80) {
                // APT refuses more than 80 (e0e01bf4), whatever the
                // exheader's MaxCpu says; PM, which checks MaxCpu, gives it
                // (an Old 3DS, 2026-10-28: 89 took core 1 from 75% of core
                // 0's rate to 84.5%, and starved the system's modules).
                Result pm_rc = -1, pm_get = -1;
                s64 pm_limit = -1;
                if (limit < first && R_SUCCEEDED(pm_rc = pmAppInit())) {
                    pm_rc = PMAPP_SetAppResourceLimit(first);
                    pm_get = PMAPP_GetAppResourceLimit(&pm_limit);
                    pmAppExit();
                    if (R_SUCCEEDED(pm_rc)) rc = 0;
                }
                u32 apt_after = 0;
                APT_GetAppCpuTimeLimit(&apt_after);
                fprintf(stderr, "recomp3ds: core 1: asked APT for %lu%% (%08lx), APT says %lu%%; PM %08lx, PM says %lld%% (%08lx), APT then %lu%%\n",
                        (unsigned long)first, (unsigned long)first_rc, (unsigned long)limit, (unsigned long)pm_rc,
                        (long long)pm_limit, (unsigned long)pm_get, (unsigned long)apt_after);
                if (pm_limit > (s64)limit) limit = (u32)pm_limit;
            }
            Thread probe = R_SUCCEEDED(rc) ? threadCreate([](void*) {}, nullptr, 4096, 0x30, 1, false) : nullptr;
            if (probe != nullptr) {
                threadJoin(probe, UINT64_MAX);
                threadFree(probe);
                g_core1_granted = true;
                g_core1_limit = limit;
                g_watch_cores |= 0x2;
                if (core2) g_sp_core = 1;               // the audio task beside the renderer's core
                else if (game_on_0) g_gfx_core = g_sp_core = 1;   // two cores: the rest on core 1
                else g_game_core = 1;                   // two cores: the game on core 1
            }
            // No share above the menu's: nothing to hold it shut for.
            if (g_core1_limit <= kRosalinaLimit) {
                set_rosalina_menu_shut(false);
                g_rosalina_combo = 0;
            }
            // Without time on core 1 everything shares core 0. With the
            // game on core 1 the synthesizer stays on core 0: beside the
            // game (tried for Tooie on an Old 3DS, 2026-11-21) it ran above
            // the game's audio thread, and the audio underran in 22% of
            // seconds against 17.5% in the same demos, the frame rate the same.
            g_helper_core = (core2 || game_on_0) && g_core1_granted ? 1 : 0;
            fprintf(stderr, "recomp3ds: core 1 time limit %lu%% (rc %08lx); %s: game on core %d, audio task on core %d, renderer on core %d, synth on core %d\n",
                    (unsigned long)limit, (unsigned long)rc, core2 ? "three cores" : "two cores",
                    g_game_core, g_sp_core, g_gfx_core, g_helper_core);
        }
        // settings.ini's dbg_profile bit 1 (2 or 3): the game's functions sampled from the renderer's core.
        if ((rt64_3ds::settings().dbg_profile & 2) != 0) recomp3ds::game_profile_start(g_game_core, g_gfx_core);
        if (is_new_3ds) {
            // Core 3 is the system's (head tracking and other services): an
            // application's threads are refused there. Logged as evidence.
            // A .3dsx from the Homebrew Launcher was allowed (2026-10-03):
            // loadmon then watches it too, its calibration showing how much
            // of it the system leaves (against core 0's).
            Thread probe3 = threadCreate([](void*) {}, nullptr, 4096, 0x30, 3, false);
            fprintf(stderr, "recomp3ds: a thread on core 3: %s\n", probe3 != nullptr ? "created" : "refused");
            if (probe3 != nullptr) { threadJoin(probe3, UINT64_MAX); threadFree(probe3); g_core3 = true; g_watch_cores |= 0x8; }
        }
        // The renderer's own core-1 helper (the in-between builder) is a
        // New 3DS's extra: none when core 2 is left out.
        rt64_3ds::settings().no_core2 = two_cores;
        // GameDesc::two_cores_read_on_game_core: the lists' read on core 0
        // with the game, the renderer on core 1.
        rt64_3ds::settings().read_core = (two_cores && desc.two_cores_read_on_game_core && g_game_core == 0 && g_gfx_core == 1) ? 0 : -1;
        // Just below the game's threads (host_thread_spec): they go first.
        rt64_3ds::settings().read_priority = 0x31;
        ultramodern::set_host_thread_spec_callback(host_thread_spec);
    }
    // The DSP synthesizer's decoding thread wants core 1, granted just above.
    if (desc.synth.flavor != recomp3ds::SynthFlavor::None) recomp3ds::dsp_synth_init(desc.synth);
    // The game's own audio (GameDesc::on_audio_ready): the first ndsp channel
    // the platform leaves free, above the AI stream's (0) and the synth's.
    if (desc.on_audio_ready != nullptr) {
        const int first_free = desc.synth.flavor != recomp3ds::SynthFlavor::None ? 24 - desc.synth.reserve_channels : 1;
        desc.on_audio_ready(first_free);
    }
    {
        // Debug: the FPU control state threads start with (rounding mode in
        // bits 22-23, flush-to-zero in bit 24, default NaN in bit 25).
        u32 main_fpscr; __asm__ volatile("vmrs %0, fpscr" : "=r"(main_fpscr));
        static volatile u32 thread_fpscr = 0;
        Thread t = threadCreate([](void*) { u32 v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); thread_fpscr = v; }, nullptr, 4096, 0x30, 0, false);
        if (t) { threadJoin(t, UINT64_MAX); threadFree(t); }
        fprintf(stderr, "recomp3ds: FPSCR main %08lx, new thread %08lx\n", (unsigned long)main_fpscr, (unsigned long)thread_fpscr);
    }
    // The game or one of its game modes (with the mod system), and the
    // built-in mods whose binary the game's ROM carries.
    {
        char rom_path[192];
        snprintf(rom_path, sizeof(rom_path), "%s/%s.z64", g_base_path, (const char*)desc.game_id.c_str());
        recomp3ds::rom_mods_install(rom_path);
    }
#ifdef RECOMP_STATIC_MODS
    recomp::mods::set_create_mods_folder(desc.mods_folder);
#endif
    recomp3ds::game_modes_init(g_base_path, desc);
    const std::string game_mode = recomp3ds::pick_game_mode(desc);
    recomp3ds::game_mode_begin(desc, game_mode);
    if (!game_mode.empty() && recomp::get_rom_stream() == nullptr) {
        // The mode's ROM is streamed from the card; the game's needs no room either.
        recomp3ds::rom_stream_install((size_t)desc.rom_cache_mb << 20, (size_t)desc.rom_block_kb << 10);
    }
    recomp::start_game(desc.game_id, game_mode);
    recomp3ds::loadmon_start(g_watch_cores);
    recomp3ds::stall_watch_start(&g_rdram, &desc);
    log_memory("before start");
    recomp3ds::log_start_writer();
    recomp::start(cfg);        // returns when the game has quit
    log_memory("after exit");
    finish_exit();
}
