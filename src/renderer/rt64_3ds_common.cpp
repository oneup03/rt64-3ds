// Settings, the per-game description, and the host-function hooks shared by
// every renderer implementation.
#include "rt64_3ds.h"

#include <3ds.h>
#include <atomic>
#include <cstdio>

namespace {
rt64_3ds::RenderDesc g_desc{};
rt64_3ds::Settings g_settings{};
rt64_3ds::FrameStats g_stats{};
volatile bool g_first_person = false;
volatile float g_scene_convergence = 0.0f;
volatile bool g_aim_textures = true;
std::atomic<u64> g_keep_frames_until{0};   // keep_frames' lease: its end, in system ticks
std::atomic<float> g_stereo_sep{0.0f};     // stereo_separation
std::atomic<float> g_stereo_reach{0.0f};   // stereo_near_reach
std::atomic<uint32_t> g_released[4];       // release_image's, not taken yet
char g_data_dir[160] = "sdmc:/3ds";
}

void rt64_3ds::set_data_dir(const char* dir) { snprintf(g_data_dir, sizeof(g_data_dir), "%s", dir); }
void rt64_3ds::data_path(char* out, size_t size, const char* name) { snprintf(out, size, "%s/%s", g_data_dir, name); }
FILE* rt64_3ds::data_fopen(const char* name, const char* mode) {
    char path[224];
    data_path(path, sizeof(path), name);
    return fopen(path, mode);
}

void rt64_3ds::set_render_desc(const RenderDesc& desc) { g_desc = desc; }
const rt64_3ds::RenderDesc& rt64_3ds::render_desc() { return g_desc; }
rt64_3ds::ScreenGeometry rt64_3ds::screen_geometry() { return ScreenGeometry::make((int)g_desc.vi_width, (int)g_desc.vi_height, g_desc.display_aspect); }
rt64_3ds::Settings& rt64_3ds::settings() { return g_settings; }
const rt64_3ds::FrameStats& rt64_3ds::stats() { return g_stats; }
rt64_3ds::FrameStats& rt64_3ds::mutable_stats() { return g_stats; }
void rt64_3ds::set_first_person(bool on) { g_first_person = on; }
bool rt64_3ds::first_person_scene() { return g_first_person; }
void rt64_3ds::set_scene_convergence(float units) {
    units = units > 0.0f ? units : 0.0f;
    if (units != g_scene_convergence) fprintf(stderr, "rt64-3ds: scene convergence %s %.1f\n", units > 0.0f ? "on" : "off", units > 0.0f ? units : (float)g_scene_convergence);
    g_scene_convergence = units;
}
float rt64_3ds::scene_convergence() { return g_scene_convergence; }
void rt64_3ds::set_aim_textures(bool on) { g_aim_textures = on; }
bool rt64_3ds::aim_textures_on() { return g_aim_textures; }
void rt64_3ds::set_stereo_separation(float sep) { g_stereo_sep.store(sep, std::memory_order_relaxed); }
float rt64_3ds::stereo_separation() { return g_stereo_sep.load(std::memory_order_relaxed); }
void rt64_3ds::set_stereo_near_reach(float reach) { g_stereo_reach.store(reach, std::memory_order_relaxed); }
float rt64_3ds::stereo_near_reach() { return g_stereo_reach.load(std::memory_order_relaxed); }
void rt64_3ds::release_image(uint32_t addr) {
    // With no place free it is left out: its texture then goes as any other's.
    for (std::atomic<uint32_t>& r : g_released) {
        uint32_t none = 0;
        if (r.compare_exchange_strong(none, addr)) return;
    }
}
uint32_t rt64_3ds::take_released_image() {
    for (std::atomic<uint32_t>& r : g_released) {
        if (const uint32_t addr = r.exchange(0)) return addr;
    }
    return 0;
}
void rt64_3ds::keep_frames(int ms) { g_keep_frames_until = svcGetSystemTick() + (u64)ms * (SYSCLOCK_ARM11 / 1000); }
bool rt64_3ds::keeping_frames() { return g_first_person || svcGetSystemTick() < g_keep_frames_until; }


