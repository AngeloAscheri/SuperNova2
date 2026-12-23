// Choosing a folder in our own window: in Steam's Game Mode (gamescope) there's no desktop to show the system's dialog, and
// a desktop may have none (no portal, no zenity). Places first - home, SD cards and drives - then folder by folder; the
// ones with a game's files or a save in them say so.
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>

#include "ui.h"
extern "C" {
#include "../log.h"
#include "../rt.h"
#include "../vk/signs.h"
}
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/stat.h>
using namespace ui;

static struct { void (*done)(void *, const char *); void *what_for; } asked;
static std::atomic<bool> wanted{false};  // (asked for on any thread: the system's dialog fails on its own)
static bool showing;
struct Folder { std::string path, name, mark; };
static std::string at;  // the folder shown, "" the places
static std::vector<Folder> inside, places;
static std::string mark, trouble;

bool folders_ours(void) {  // (test) LARECOMP_FOLDERS=1: as in Game Mode
    const char *g = getenv("GAMESCOPE_WAYLAND_DISPLAY");
    return (g && *g) || getenv("LARECOMP_FOLDERS");
}
void folders_open(void (*done)(void *, const char *), void *what_for) { asked = {done, what_for}, wanted = true; }

static bool there(const std::string &p, mode_t kind) {
    struct stat st;
    return !stat(p.c_str(), &st) && (st.st_mode & S_IFMT) == kind;
}
static std::string mark_of(const std::string &d) {
    if ((there(d + "/exefs/main", S_IFREG) && there(d + "/romfs", S_IFDIR)) || (there(d + "/main", S_IFREG) && there(d + "/sdk", S_IFREG))) return "Game files";
    if (there(d + "/MarioGalaxy/GameData.bin", S_IFREG) || there(d + "/GameData.bin", S_IFREG)) return "A save";
    return "";
}
static std::string last_part(const std::string &p) { return p.size() < 2 ? p : p.substr(p.find_last_of('/') + 1); }

static void find_places(void) {
    places.clear();
    const char *home = getenv("HOME");
    if (home && *home == '/') places.push_back({home, "Home", ""});
    FILE *f = fopen("/proc/self/mounts", "r");
    char line[4096], dir[4096];
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%*s %4095s", dir) != 1) continue;
        std::string p;
        for (const char *c = dir; *c; c++) {  // (a space is \040 there)
            if (c[0] == '\\' && c[1] && c[2] && c[3]) p += (char)strtol(std::string(c + 1, 3).c_str(), NULL, 8), c += 3;
            else p += *c;
        }
        bool known = true;
        for (const char *in : {"/run/media/", "/media/", "/mnt/", "/var/mnt/"}) known &= !!p.compare(0, strlen(in), in);  // (Bazzite's /mnt is /var/mnt)
        for (auto &q : places) known |= q.path == p;
        if (!known) places.push_back({p, last_part(p), "SD card or drive"});
    }
    if (f) fclose(f);
    places.push_back({"/", "The whole computer", ""});
}

static std::string row_id(const Folder &f);
static void go(const std::string to, const std::string from = "") {  // (copies: they may be at itself)
    at = to, trouble.clear(), inside.clear();
    if (at.empty()) find_places(), inside = places, mark.clear();
    else {
        mark = mark_of(at);
        if (!SDL_EnumerateDirectory(at.c_str(), [](void *, const char *d, const char *name) {
                const std::string p = std::string(d) + name;
                if (name[0] != '.' && there(p, S_IFDIR)) inside.push_back({p, name, ""});
                return inside.size() < 2000 ? SDL_ENUM_CONTINUE : SDL_ENUM_SUCCESS;
            }, NULL)) trouble = "This folder can't be read.";
        for (auto &f : inside) f.mark = mark_of(f.path);
        std::sort(inside.begin(), inside.end(), [](const Folder &a, const Folder &b) { return SDL_strcasecmp(a.name.c_str(), b.name.c_str()) < 0; });
    }
    const Folder *on = NULL;  // where it came from, a game's folder, or the first
    for (auto &f : inside) if (!on && !from.empty() && f.path == from) on = &f;
    for (const char *kind : {"Game files", "A save"}) for (auto &f : inside) if (!on && mark.empty() && f.mark == kind) on = &f;
    if (!on && !inside.empty() && mark.empty()) on = &inside[0];
    focus(on ? row_id(*on) : "folders" + at + "/choose" + "Choose this folder");
}
static void up(void) {
    for (auto &p : places) if (p.path == at) { go("", at); return; }
    const size_t i = at.find_last_of('/');
    go(i ? at.substr(0, i) : "/", at);
}

// (a name as long as its place allows, cut between its letters)
static std::string fit(const std::string &t, Font f, float size, float w, bool end) {
    if (text_width(f, size, t) <= w) return t;
    std::string s = t;
    while (!s.empty() && text_width(f, size, s + "...") > w) {
        if (end) { do s.erase(0, 1); while (!s.empty() && ((unsigned char)s[0] & 0xC0) == 0x80); }
        else { while (s.size() > 1 && ((unsigned char)s.back() & 0xC0) == 0x80) s.pop_back(); s.pop_back(); }
    }
    return end ? "..." + s : s + "...";
}
static std::string label(const Folder &f) { return fit(f.name, NORMAL, 31, 640, false); }
static std::string row_id(const Folder &f) { return "folders" + at + "/" + f.path + label(f); }

bool folders_draw(void) {
    if (wanted.exchange(false)) showing = true, go("");
    if (!showing) return false;
    Box b = {W / 2 - 600, H / 2 - 450, 1200, 860};
    panel(b, "Choose a folder");
    text(SMALL, 27, W / 2, b.y + 116, SOFT, at.empty() ? "Where is it?" : fit(at, SMALL, 27, b.w - 120, true), 0.5f);
    std::string to, chosen;
    bool back = false;
    std::vector<Row> list;
    if (!at.empty()) {
        Row r;
        r.id = "choose", r.name = "Choose this folder";
        r.help = !trouble.empty() ? trouble : "Takes the folder shown above, with everything in it.";
        r.value = [] { return mark; };
        r.choose = [&] { chosen = at; };
        list.push_back(r);
        r = Row();
        r.id = "up", r.name = "Up", r.help = "The folder this one is in.";
        r.choose = [&] { back = true; };
        list.push_back(r);
    }
    for (auto &f : inside) {
        Row r;
        r.id = f.path, r.name = label(f), r.help = f.path;
        if (!f.mark.empty()) r.value = [&f] { return f.mark; };
        r.choose = [&to, &f] { to = f.path; };
        list.push_back(r);
    }
    rows("folders" + at, {b.x + 50, b.y + 150, b.w - 112, b.h - 170}, list);
    hints(W / 2, H - 46, {{{SIGN_OK}, "Open"}, {{SIGN_BACK}, at.empty() ? "Cancel" : "Up"}});
    if (pressed(BACK)) back = true;
    if (!chosen.empty()) {
        LOG("[ui] folder: %s\n", chosen.c_str());
        showing = false;
        asked.done(asked.what_for, chosen.c_str());
    } else if (!to.empty()) go(to);
    else if (back && at.empty()) showing = false;
    else if (back) up();
    return true;
}
#else
bool folders_ours(void) { return false; }
void folders_open(void (*)(void *, const char *), void *) { LOG("[ui] no window to choose a folder in\n"); }
bool folders_draw(void) { return false; }
#endif
