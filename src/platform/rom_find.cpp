// The game's ROM before the runtime's hash check (recomp::check_all_stored_roms
// reads <base>/<game_id>.z64 and nothing else), and what to tell a player
// whose ROM it rejects.
//
// Players put the ROM in place by hand, and the ones who wrote in had done
// one of a few things: a byte-swapped dump (.v64 or .n64) renamed to .z64,
// which the desktop's ROM picker converts but the 3DS hashed as it was; the
// right file under another name (its download name, or DK64.z64.z64 from a
// Windows that hides extensions); the folder one level too deep (an unzip's
// own folder) or the SD card's root; an archive renamed rather than
// extracted; another version. rom_prepare fixes the first three without a
// word from the player (the byte order converted in place, the file moved
// and renamed once its hash is the game's), and rom_explain says which of
// the rest it found.
#include <3ds.h>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "recomp3ds.h"
#include "recomp3ds_internal.h"
#include "xxHash/xxh3.h"

namespace {

// The byte order of an N64 ROM image, from its first word (0x80371240 in
// the cartridge's own order): the XOR that maps a byte's index in the file
// to its index in a .z64.
enum class Order : int { Z64 = 0, V64 = 1, N64 = 3, NotRom = -1 };

struct RomInfo {
    bool exists = false;
    bool is_dir = false;
    uint64_t size = 0;
    Order order = Order::NotRom;
    const char* archive = nullptr;   // "zip", "7z", "rar", "gzip": a packed file
    bool no_rom = false;             // a zip whose first file isn't a ROM (a release, a mod's package)
    char name[21] = "";              // the header's internal name, trailing spaces cut
    char code[5] = "";               // the header's game code (0x3B-0x3E), "NDOE"
    uint8_t version = 0;             // the header's revision (0x3F)
    uint8_t first[4] = {};
};

bool ends_with(const char* s, const char* end) {
    const size_t n = strlen(s), m = strlen(end);
    return n >= m && strcasecmp(s + n - m, end) == 0;
}

bool rom_extension(const char* name) { return ends_with(name, ".z64") || ends_with(name, ".v64") || ends_with(name, ".n64"); }

Order order_of(const uint8_t* b) {
    if (b[0] == 0x80 && b[1] == 0x37 && b[2] == 0x12 && b[3] == 0x40) return Order::Z64;
    if (b[0] == 0x37 && b[1] == 0x80 && b[2] == 0x40 && b[3] == 0x12) return Order::V64;
    if (b[0] == 0x40 && b[1] == 0x12 && b[2] == 0x37 && b[3] == 0x80) return Order::N64;
    return Order::NotRom;
}

const char* order_name(Order o) {
    switch (o) {
        case Order::Z64: return ".z64 (big-endian)";
        case Order::V64: return ".v64 (byte-swapped)";
        case Order::N64: return ".n64 (little-endian)";
        default: return "not an N64 ROM";
    }
}

// Puts a buffer read from a file of order `o` into .z64 order (its length a
// multiple of 4).
void to_z64(uint8_t* p, size_t n, Order o) {
    const size_t x = (size_t)o;
    if (x == 0) return;
    for (size_t i = 0; i + 4 <= n; i += 4) {
        const uint8_t t[4] = { p[i], p[i + 1], p[i + 2], p[i + 3] };
        for (size_t k = 0; k < 4; k++) p[i + (k ^ x)] = t[k];
    }
}

RomInfo inspect(const std::string& path) {
    RomInfo r;
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return r;
    r.exists = true;
    r.is_dir = S_ISDIR(st.st_mode);
    r.size = (uint64_t)st.st_size;
    if (r.is_dir) return r;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return r;
    uint8_t h[64] = {};
    const size_t got = fread(h, 1, sizeof(h), f);
    if (got == sizeof(h) && memcmp(h, "PK\x03\x04", 4) == 0) {
        // The first file's name, from its local header.
        char name[256] = "";
        const size_t len = (size_t)h[26] | (size_t)h[27] << 8;
        if (len < sizeof(name) && fseek(f, 30, SEEK_SET) == 0 && fread(name, 1, len, f) == len) r.no_rom = !rom_extension(name);
    }
    fclose(f);
    memcpy(r.first, h, 4);
    if (got >= 4 && memcmp(h, "PK\x03\x04", 4) == 0) r.archive = "zip";
    else if (got >= 6 && memcmp(h, "7z\xBC\xAF\x27\x1C", 6) == 0) r.archive = "7z";
    else if (got >= 4 && memcmp(h, "Rar!", 4) == 0) r.archive = "rar";
    else if (got >= 2 && h[0] == 0x1F && h[1] == 0x8B) r.archive = "gzip";
    if (got < sizeof(h)) return r;
    r.order = order_of(h);
    if (r.order == Order::NotRom) return r;
    to_z64(h, sizeof(h), r.order);
    memcpy(r.name, h + 0x20, 20);
    r.name[20] = '\0';
    for (int i = 19; i >= 0 && (r.name[i] == ' ' || r.name[i] == '\0'); i--) r.name[i] = '\0';
    memcpy(r.code, h + 0x3B, 4);
    r.code[4] = '\0';
    for (int i = 0; i < 4; i++) if (r.code[i] < 0x20 || r.code[i] > 0x7E) r.code[i] = '?';
    r.version = h[0x3F];
    return r;
}

const char* region_name(char c) {
    switch (c) {
        case 'E': return "USA";
        case 'J': return "Japan";
        case 'P': case 'X': case 'Y': return "Europe";
        case 'U': return "Australia";
        case 'D': return "Germany";
        case 'F': return "France";
        case 'I': return "Italy";
        case 'S': return "Spain";
        default: return "region ?";
    }
}

bool same_game(const RomInfo& r, const recomp3ds::GameDesc& desc) {
    return r.order != Order::NotRom && desc.entry.internal_name == r.name;
}

// Whether the header names another version than the game's
// (GameDesc::rom_code, rom_version): another region, or the same region's
// later revision, which has the same code.
bool other_version(const RomInfo& r, const recomp3ds::GameDesc& desc) {
    if (desc.rom_code != nullptr && strncmp(r.code, desc.rom_code, 4) != 0) return true;
    return desc.rom_version >= 0 && (int)r.version != desc.rom_version;
}

// Whether it is the ROM the game reads for something else
// (GameDesc::rom_extra_code).
bool extra_rom(const RomInfo& r, const recomp3ds::GameDesc& desc) {
    return desc.rom_extra_code != nullptr && desc.rom_extra_use != nullptr && strncmp(r.code, desc.rom_extra_code, 4) == 0;
}

// "USA v1.1 (NBKE)", as the header has it.
std::string version_text(const char* code, int version) {
    char text[48];
    if (version >= 0) snprintf(text, sizeof(text), "%s v1.%d (%.4s)", region_name(code[3]), version, code);
    else snprintf(text, sizeof(text), "%s (%.4s)", region_name(code[3]), code);
    return text;
}

// The file's XXH3 as a .z64, read in its own order (what the runtime's
// check would compute after the conversion).
bool hash_as_z64(const std::string& path, Order o, uint64_t* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    XXH3_state_t* state = XXH3_createState();
    XXH3_64bits_reset(state);
    std::vector<uint8_t> buf(256 * 1024);
    size_t got, total = 0;
    while ((got = fread(buf.data(), 1, buf.size(), f)) > 0) {
        to_z64(buf.data(), got & ~(size_t)3, o);
        XXH3_64bits_update(state, buf.data(), got);
        total += got;
    }
    fclose(f);
    *out = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return total != 0;
}

// Rewrites a file in .z64 order, in place.
bool convert_in_place(const std::string& path, Order o) {
    FILE* f = fopen(path.c_str(), "r+b");
    if (f == nullptr) return false;
    std::vector<uint8_t> buf(256 * 1024);
    long at = 0;
    bool ok = true;
    for (;;) {
        if (fseek(f, at, SEEK_SET) != 0) { ok = false; break; }
        const size_t got = fread(buf.data(), 1, buf.size(), f);
        if (got == 0) break;
        to_z64(buf.data(), got & ~(size_t)3, o);
        if (fseek(f, at, SEEK_SET) != 0 || fwrite(buf.data(), 1, got, f) != got) { ok = false; break; }
        at += (long)got;
        if (got < buf.size()) break;
    }
    if (fclose(f) != 0) ok = false;
    return ok;
}

// A progress line on the touch screen, shown at once (the console is
// single-buffered; the main loop that flushes it has not started).
#define SHOW(...) do { recomp3ds::screen_printf(__VA_ARGS__); gfxFlushBuffers(); } while (0)

std::string join(const std::string& dir, const char* name) {
    return dir.back() == '/' ? dir + name : dir + "/" + name;
}

// Folders searched for a ROM left elsewhere: the game's folder, folders in
// it (an unzip's own folder), sdmc:/3ds and the SD card's root.
std::vector<std::string> search_dirs(const std::string& base) {
    std::vector<std::string> dirs = { base };
    if (DIR* d = opendir(base.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            const std::string p = join(base, e->d_name);
            struct stat st;
            if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) dirs.push_back(p);
        }
        closedir(d);
    }
    dirs.push_back("sdmc:/3ds");
    dirs.push_back("sdmc:/");
    return dirs;
}

// A file worth a header read: not ours, and the size of a cartridge
// (4-128 MB; an archive of one is smaller, so archives from 1 MB).
bool worth_reading(const char* name, uint64_t size) {
    const char* dot = strrchr(name, '.');
    if (dot != nullptr && (strcasecmp(dot, ".3dsx") == 0 || strcasecmp(dot, ".cia") == 0 || strcasecmp(dot, ".ini") == 0 ||
                           strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".bin") == 0 || strcasecmp(dot, ".bak") == 0 ||
                           strcasecmp(dot, ".cdc") == 0 || strcasecmp(dot, ".nrm") == 0)) return false;
    return size >= (1u << 20) && size <= (128u << 20);
}

// The touch screen's console is 40 columns: printf'd text broken at the
// last space before the edge rather than mid-word.
void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char* fmt, ...) {
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    constexpr int kCols = 40;
    std::string out;
    int col = 0;
    for (const char* p = text; *p != '\0';) {
        if (*p == '\n') {
            // Not after a line that filled the row: the console has gone
            // to the next one already.
            if (col != 0 || out.empty() || out.back() == '\n') out += '\n';
            col = 0;
            p++;
            continue;
        }
        // The next word and the spaces before it.
        const char* w = p;
        while (*w == ' ') w++;
        const char* e = w;
        while (*e != '\0' && *e != ' ' && *e != '\n') e++;
        const int spaces = (int)(w - p), len = (int)(e - w);
        if (col > 0 && col + spaces + len > kCols) { out += '\n'; col = 0; }
        else { out.append(p, (size_t)spaces); col += spaces; }
        out.append(w, (size_t)len);
        col = (col + len) % kCols;     // a word wider than the screen wraps by itself
        p = e;
    }
    recomp3ds::screen_printf("%s", out.c_str());
}

struct Found { std::string path; RomInfo info; };
std::vector<Found> g_found;     // what rom_prepare saw, for rom_explain

}   // namespace

void recomp3ds::rom_prepare(const char* base_path, const GameDesc& desc) {
    g_found.clear();
    const std::string base = base_path;
    const std::string want = base + "/" + (const char*)desc.game_id.c_str() + ".z64";
    const RomInfo here = inspect(want);
    if (here.exists && !here.is_dir) {
        if (same_game(here, desc) && here.order != Order::Z64) {
            fprintf(stderr, "recomp3ds: ROM %s is %s: converting it to .z64 in place\n", want.c_str(), order_name(here.order));
            SHOW("\nConverting the ROM to .z64\n(%s)...\n", order_name(here.order));
            const bool ok = convert_in_place(want, here.order);
            fprintf(stderr, "recomp3ds: ROM conversion %s\n", ok ? "done" : "FAILED");
        }
        return;
    }

    // Not there: look nearby for a file of this game, and take the first
    // whose hash is the game's.
    bool announced = false;
    for (const std::string& dir : search_dirs(base)) {
        DIR* d = opendir(dir.c_str());
        if (d == nullptr) continue;
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') names.emplace_back(e->d_name);
        }
        closedir(d);
        for (const std::string& n : names) {
            const std::string p = join(dir, n.c_str());
            struct stat st;
            if (stat(p.c_str(), &st) != 0 || S_ISDIR(st.st_mode) || !worth_reading(n.c_str(), (uint64_t)st.st_size)) continue;
            // A game mode's ROM (game_modes.cpp: <mod id>.z64 with its .ok
            // in mods/) has the game's header and 64 MB to hash.
            struct stat ok;
            if (stat((p + ".ok").c_str(), &ok) == 0) continue;
            const RomInfo info = inspect(p);
            if (info.order == Order::NotRom && (info.archive == nullptr || info.no_rom)) continue;
            if (info.order != Order::NotRom && !same_game(info, desc)) continue;
            g_found.push_back({ p, info });
            if (info.archive != nullptr) continue;
            if (other_version(info, desc)) {
                fprintf(stderr, "recomp3ds: ROM candidate %s: %s, another version\n", p.c_str(), version_text(info.code, info.version).c_str());
                continue;
            }
            if (!announced) {
                SHOW("\nLooking for the ROM...\n");
                announced = true;
            }
            SHOW("  checking %s\n", p.c_str());
            uint64_t hash = 0;
            if (!hash_as_z64(p, info.order, &hash) || hash != desc.entry.rom_hash) {
                fprintf(stderr, "recomp3ds: ROM candidate %s: %s, %s %s v%u, %llu bytes, hash %016llx (not the game's)\n", p.c_str(),
                        order_name(info.order), info.name, info.code, (unsigned)info.version, (unsigned long long)info.size,
                        (unsigned long long)hash);
                continue;
            }
            if (rename(p.c_str(), want.c_str()) != 0) {
                fprintf(stderr, "recomp3ds: ROM found at %s, but moving it to %s failed\n", p.c_str(), want.c_str());
                continue;
            }
            fprintf(stderr, "recomp3ds: ROM found at %s (%s): moved to %s\n", p.c_str(), order_name(info.order), want.c_str());
            SHOW("  found: moved to %s\n", want.c_str());
            if (info.order != Order::Z64) {
                SHOW("Converting the ROM to .z64\n(%s)...\n", order_name(info.order));
                const bool ok = convert_in_place(want, info.order);
                fprintf(stderr, "recomp3ds: ROM conversion %s\n", ok ? "done" : "FAILED");
            }
            g_found.clear();
            return;
        }
    }
}

void recomp3ds::rom_explain(const char* base_path, const GameDesc& desc) {
    const std::string base = base_path;
    const std::string want = base + "/" + (const char*)desc.game_id.c_str() + ".z64";
    const RomInfo r = inspect(want);
    const char* want_code = desc.rom_code;
    recomp3ds::screen_printf("\x1b[2J");
    if (!r.exists) {
        say("\nNo ROM: put it at\n%s\n", want.c_str());
        fprintf(stderr, "recomp3ds: no ROM at %s\n", want.c_str());
    }
    else if (r.is_dir) {
        say("\n%s\nis a folder: the ROM goes there as a file of that name.\n", want.c_str());
        fprintf(stderr, "recomp3ds: %s is a folder\n", want.c_str());
    }
    else {
        say("\n%s\nis not the ROM this game needs:\n", want.c_str());
        char why[160];
        if (r.archive != nullptr) snprintf(why, sizeof(why), "it is a %s archive. Extract the ROM from it on a PC.", r.archive);
        else if (r.order == Order::NotRom) snprintf(why, sizeof(why), "it is not an N64 ROM (it starts %02X %02X %02X %02X).", r.first[0], r.first[1], r.first[2], r.first[3]);
        else if (!same_game(r, desc)) snprintf(why, sizeof(why), "it is another game, \"%s\".", r.name);
        else if (extra_rom(r, desc))
            snprintf(why, sizeof(why), "it is the %s version, %s. The game itself needs the %s one.", region_name(r.code[3]), desc.rom_extra_use,
                     want_code != nullptr ? region_name(want_code[3]) : "other");
        else if (other_version(r, desc))
            snprintf(why, sizeof(why), "it is another version: %s, not %s.", version_text(r.code, r.version).c_str(),
                     version_text(want_code != nullptr ? want_code : r.code, desc.rom_version).c_str());
        else if (r.size % (1u << 20) != 0)
            snprintf(why, sizeof(why), "it is %llu bytes, not whole megabytes: an incomplete copy. Copy it again.", (unsigned long long)r.size);
        else
            snprintf(why, sizeof(why), "it is the %s version (%s, v1.%u, %llu MB), but its contents differ: damaged in the copy, or patched (a hack, a translation). Copy it again from a clean dump.",
                     region_name(r.code[3]), r.code, (unsigned)r.version, (unsigned long long)(r.size >> 20));
        say("%s\n", why);
        fprintf(stderr, "recomp3ds: the wrong ROM at %s: %s; %s, \"%s\" %s v%u, %llu bytes\n", want.c_str(), why, order_name(r.order), r.name, r.code,
                (unsigned)r.version, (unsigned long long)r.size);
    }
    // What the search saw (only when the ROM was missing), then the other
    // files in the game's folder: a "DK64.z64.z64" or a "DK64.zip" says
    // what went wrong.
    for (const Found& f : g_found) {
        const RomInfo& i = f.info;
        if (i.archive != nullptr) say("\n%s: a %s archive; extract the ROM from it.\n", f.path.c_str(), i.archive);
        else if (extra_rom(i, desc))
            say("\n%s: the %s version, %s. The game itself needs the %s one.\n", f.path.c_str(), region_name(i.code[3]), desc.rom_extra_use,
                want_code != nullptr ? region_name(want_code[3]) : "other");
        else if (other_version(i, desc))
            say("\n%s: %s, not the version this game needs.\n", f.path.c_str(), version_text(i.code, i.version).c_str());
        else say("\n%s: this game, but damaged or patched.\n", f.path.c_str());
    }
    if (DIR* d = opendir(base.c_str())) {
        int shown = 0;
        while (dirent* e = readdir(d)) {
            const char* n = e->d_name;
            if (n[0] == '.') continue;
            const std::string p = base + "/" + n;
            struct stat st;
            if (stat(p.c_str(), &st) != 0 || S_ISDIR(st.st_mode) || p == want) continue;
            const char* dot = strrchr(n, '.');
            if (dot != nullptr && (strcasecmp(dot, ".3dsx") == 0 || strcasecmp(dot, ".ini") == 0 || strcasecmp(dot, ".txt") == 0 ||
                                   strcasecmp(dot, ".md") == 0 || strcasecmp(dot, ".bin") == 0 || strcasecmp(dot, ".ppm") == 0 ||
                                   strcasecmp(dot, ".bmp") == 0 || strcasecmp(dot, ".bak") == 0)) continue;
            bool listed = false;
            for (const Found& f : g_found) listed = listed || f.path == p;
            if (listed) continue;
            if (shown++ == 0) say("\nAlso in %s:\n", base.c_str());
            if (shown > 5) continue;
            const RomInfo i = inspect(p);
            say("  %s (%llu KB)%s\n", n, (unsigned long long)(st.st_size >> 10),
                i.archive != nullptr && !i.no_rom ? ": an archive, extract the ROM from it" : "");
            fprintf(stderr, "recomp3ds: also in the folder: %s (%llu bytes)\n", n, (unsigned long long)st.st_size);
        }
        closedir(d);
        if (shown > 5) say("  and %d more\n", shown - 5);
    }
    if (desc.rom_hint != nullptr) say("\n%s\n", desc.rom_hint);
    gfxFlushBuffers();
}
