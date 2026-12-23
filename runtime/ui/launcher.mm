// The start screen: the game (runtime/project.h) with its own logo (from the player's files), ready to play or to be set up
// from a folder with its extracted files, and the settings. Setting up copies the files into extracted/<game> and builds
// the game's code from them (runtime/gamebuild.c), a few minutes, once.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <atomic>

#include "ui.h"
extern "C" {
#include "../gamebuild.h"
#include "../gamelib.h"
#include "../hle/game.h"
#include "../input_bind.h"
#include "../launcher_cli.h"
#include "../log.h"
#include "../project.h"
#include "../paths.h"
#include "../platform.h"
#include "../romfs_build.h"
#include "../rt.h"
#include "../settings.h"
#include "../update.h"
#include "menu.h"
void ui_window_init(void);
SDL_Window *ui_window(void);
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
void input_handle_event(const SDL_Event *e);
void input_pointer_event(const SDL_Event *e);
bool input_user_blocked(const SDL_Event *e);
void menu_apply_window_requests(void *sdl_window);
const char *rt_version(void);
void launcher_run(const char *root);
}
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define REALPATH(p, o) (_fullpath(o, p, sizeof o) != NULL)
#else
#include <dirent.h>
#include <unistd.h>
#define REALPATH(p, o) (realpath(p, o) != NULL)
#endif
using namespace ui;

#define LARECOMP_VERSION "v0.0.3"
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (the log's first line: runtime/main.c)
void ui_test_keys(void);  // menu.mm

// ================================================================== the games
enum State { NO_FILES, NO_CODE, READY };  // none of its files; its files but not their code (or another version's); all there
static struct Game {
    const char *id, *name;
    uint64_t logo_hash;  // its title's HD picture in its texture pack
    State state;
    uint64_t logo;
    int lw, lh;
    bool logo_tried;
} games[2] = {{"smg1", "Super Mario Galaxy", 8472366435085999328ull, NO_FILES, 0, 0, 0, false},
              {"smg2", "Super Mario Galaxy 2", 15472205790031554950ull, NO_FILES, 0, 0, 0, false}};

static std::string root_of(const char *id) { return std::string("extracted/") + id; }
static bool is_file(const std::string &p) {
    struct stat st;
    return !stat(p.c_str(), &st) && (st.st_mode & S_IFMT) == S_IFREG;
}
static bool is_dir(const std::string &p) {
    struct stat st;
    return !stat(p.c_str(), &st) && (st.st_mode & S_IFMT) == S_IFDIR;
}
static bool files_there(const std::string &root) {
    return is_file(root + "/exefs/main") && is_file(root + "/exefs/sdk") && is_file(root + "/romfs/hagi.config") && is_dir(root + "/romfs/StageData");
}
static State state_of(const char *id) {
    std::string r = root_of(id);
    return !files_there(r) ? NO_FILES : gamelib_present(r.c_str()) ? READY : NO_CODE;
}
extern "C" bool prime_game_ready(const char *root) { return files_there(root) && gamelib_present(root); }

// Its logo: the texture pack is an index (HIDX: hash, level, place, size) and PNGs one after another (HARC)
static void load_logo(Game &g) {
    if (g.logo_tried || g.state == NO_FILES) return;
    g.logo_tried = true;
    std::string base = root_of(g.id) + "/romfs/data/texture_replace/MarioGalaxy";
    FILE *ix = fopen((base + ".hix").c_str(), "rb"), *ar = fopen((base + ".har").c_str(), "rb");
    uint8_t h[8], e[17];
    if (ix && ar && fread(h, 1, 8, ix) == 8 && !memcmp(h, "HIDX", 4)) {
        while (fread(e, 1, 17, ix) == 17) {
            uint64_t hash;
            uint32_t at, size;
            memcpy(&hash, e, 8), memcpy(&at, e + 9, 4), memcpy(&size, e + 13, 4);
            if (hash != g.logo_hash || e[8] || size > 16u << 20) continue;
            std::vector<uint8_t> png(size);
            if (fseek(ar, (long)at + 12, SEEK_SET) || fread(png.data(), 1, size, ar) != size) break;
            SDL_Surface *s = SDL_LoadPNG_IO(SDL_IOFromConstMem(png.data(), size), true), *c = s ? SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32) : NULL;
            if (c) {
                std::vector<uint8_t> px((size_t)c->w * (size_t)c->h * 4);
                for (int y = 0; y < c->h; y++) memcpy(&px[(size_t)y * (size_t)c->w * 4], (uint8_t *)c->pixels + y * c->pitch, (size_t)c->w * 4);
                g.logo = picture(px.data(), g.lw = c->w, g.lh = c->h);
            }
            SDL_DestroySurface(c), SDL_DestroySurface(s);
            break;
        }
    }
    if (ix) fclose(ix);
    if (ar) fclose(ar);
    if (!g.logo) LOG("[ui] no logo for %s in its files\n", g.name);
}

// ================================================================== setting up
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { bool busy, failed, done; std::string step, why, from; double frac; int game; } job;
static uint64_t copy_before, copy_all;

static void tell(const std::string &step, double frac) {
    pthread_mutex_lock(&lock);
    if (!step.empty()) job.step = step;
    if (frac >= 0) job.frac = frac;
    pthread_mutex_unlock(&lock);
}
static void fail(const std::string &what, const std::string &why) {
    LOG("[setup] %s: %s\n", what.c_str(), why.c_str());
    pthread_mutex_lock(&lock);
    job.failed = true, job.step = what, job.why = why;
    pthread_mutex_unlock(&lock);
}
// Which game a main program is (runtime/hle/game.c has the versions)
static int game_of(const std::string &main_path) {
    bool program = false;
    const GameBuild *b = game_build_of(main_path.c_str(), &program);
    if (b) LOG("[setup] %s: v%s\n", games[b->game].name, b->version);
    return b ? b->game : program ? -2 : -1;  // (-2: another program, or version)
}
struct Found { std::string exefs, romfs; int game; };
static void find_games(const std::string &dir, int depth, std::vector<Found> &out, bool *other, bool *packed) {
    std::string exefs, romfs;
    if (is_file(dir + "/exefs/main")) exefs = dir + "/exefs";
    else if (is_file(dir + "/main") && is_file(dir + "/sdk")) exefs = dir;
    if (is_file(dir + "/romfs/hagi.config")) romfs = dir + "/romfs";
    else if (is_file(dir + "/hagi.config")) romfs = dir;
    if (!exefs.empty() && !romfs.empty()) {
        int g = game_of(exefs + "/main");
        if (g >= 0) out.push_back({exefs, romfs, g});
        else *other = true;
        return;
    }
    if (depth >= 4) return;
    struct Walk { std::vector<std::string> dirs; bool packed; } w = {{}, false};
    SDL_EnumerateDirectory(dir.c_str(), [](void *u, const char *d, const char *name) {
        Walk *w = (Walk *)u;
        if (name[0] == '.') return SDL_ENUM_CONTINUE;
        std::string p = std::string(d) + name;
        const char *x = strrchr(name, '.');
        if (is_dir(p)) w->dirs.push_back(p);
        else if (x && (!SDL_strcasecmp(x, ".nsp") || !SDL_strcasecmp(x, ".xci") || !SDL_strcasecmp(x, ".nca"))) w->packed = true;
        return w->dirs.size() < 400 ? SDL_ENUM_CONTINUE : SDL_ENUM_SUCCESS;
    }, &w);
    *packed |= w.packed;
    for (auto &d : w.dirs) find_games(d, depth + 1, out, other, packed);
}
static std::string parent(const std::string &p) {
    size_t i = p.find_last_of("/\\");
    return i == std::string::npos || i < 3 ? p : p.substr(0, i);
}
static void copied(uint64_t done, uint64_t) { if (copy_all) tell("", 0.02 + 0.28 * (double)(copy_before + done) / (double)copy_all); }
static void built(double f, const char *step) {
    (void)step;
    tell("", 0.30 + 0.70 * f);
}
static bool set_up(const Found &f) {
    const Game &g = games[f.game];
    std::string root = root_of(g.id);
    char a[4096], b[4096];
    mkdir("extracted", 0755);
    const bool own = !f.exefs.empty() && REALPATH(f.exefs.c_str(), a) && REALPATH((root + "/exefs").c_str(), b) && !strcmp(a, b);
    if (!f.exefs.empty() && !own) {
        LOG("[setup] %s from %s and %s\n", g.name, f.exefs.c_str(), f.romfs.c_str());
        tell(std::string("Copying ") + g.name, 0.02);
        rt_remove_game_files(root.c_str());  // (an earlier setup's, or one cut short)
        mkdir(root.c_str(), 0755);
        copy_before = 0, copy_all = romfs_dir_bytes(f.romfs.c_str());
        if (!romfs_copy_tree(f.exefs.c_str(), (root + "/exefs").c_str(), NULL) || !romfs_copy_tree(f.romfs.c_str(), (root + "/romfs").c_str(), copied)) {
            fail("The files couldn't be copied", std::string("Is there room for them? The game takes ") + (PROJECT_GAME ? "3" : "4") +
                                                     " GB. It goes into the extracted folder next to " PROJECT_NAME ".");
            return false;
        }
    }
    if (!files_there(root)) {
        fail(std::string(g.name) + " isn't complete", "Some of its files are missing. Extract the game again, its update (" PROJECT_GAME_VERSIONS ") included, and choose that folder.");
        return false;
    }
    if (gamelib_present(root.c_str())) return true;
    tell(std::string("Preparing ") + g.name + " for this computer", 0.30);
    GameBuildOpts o = {};
    o.progress = built;
    int cores = SDL_GetNumLogicalCPUCores();
    o.jobs = cores > 4 ? cores * 3 / 4 : cores;  // (the computer stays usable)
    char why[400] = "";
    if (!gamebuild_run(root.c_str(), &o, why, sizeof why)) {
        fail(std::string(g.name) + " couldn't be prepared", std::string(why) + ". The log says more: user/logs, next to " PROJECT_NAME ".");
        return false;
    }
    return true;
}
static void *setup_main(void *) {
    std::string from;
    int only;
    pthread_mutex_lock(&lock);
    from = job.from, only = job.game;
    pthread_mutex_unlock(&lock);
    bool ok = true;
    if (from.empty()) ok = set_up({"", "", only});  // (its files are there: only the code)
    else {
        std::vector<Found> found;
        bool other = false, packed = false;
        tell("Looking for the game", 0.01);
        find_games(from, 0, found, &other, &packed);
        if (found.empty()) find_games(parent(from), 3, found, &other, &packed);  // (its exefs or romfs chosen: the other beside it)
        if (found.empty()) {
            ok = false;
            if (other) fail("This version isn't supported", PROJECT_NAME " needs " PROJECT_GAME_NAME " for Switch with its update " PROJECT_GAME_VERSIONS ".");
            else if (packed) fail("The game is still packed", "Choose a folder with its extracted files: an exefs folder and a romfs folder.");
            else fail("No game found there", "Choose a folder with a game's extracted files: an exefs folder and a romfs folder.");
        }
        const Found *mine = NULL;  // (the other Galaxy is the other project's)
        for (auto &f : found) if (!mine && f.game == PROJECT_GAME) mine = &f;
        if (mine) ok = set_up(*mine);
        else if (!found.empty()) {
            ok = false;
            fail(std::string("That's ") + games[found[0].game].name, PROJECT_NAME " plays " PROJECT_GAME_NAME ". Choose a folder with its files.");
        }
    }
    pthread_mutex_lock(&lock);
    job.busy = false, job.done = ok;
    pthread_mutex_unlock(&lock);
    return NULL;
}
static void setup_start(const std::string &from, int game) {
    pthread_mutex_lock(&lock);
    if (job.busy) { pthread_mutex_unlock(&lock); return; }
    job = {true, false, false, "Starting", "", from, 0, game};
    pthread_mutex_unlock(&lock);
    pthread_t t;
    pthread_create(&t, NULL, setup_main, NULL);
    pthread_detach(t);
}

// --prepare (RecompLauncher, scripts): the same without a window; "progress <0..1> <step>" lines
extern "C" int prime_prepare(const char *source) {
    settings_load();
    setup_start(source ? source : "", PROJECT_GAME);
    double last = -1;
    std::string was;
    for (;;) {
        pthread_mutex_lock(&lock);
        auto j = job;
        pthread_mutex_unlock(&lock);
        if (j.frac > last + 0.001 || j.step != was || !j.busy) {
            if (printf("progress %.4f %s\n", j.done ? 1.0 : j.frac, j.done ? "Game files ready." : j.step.c_str()) < 0 || fflush(stdout)) exit(130);
            last = j.frac, was = j.step;
        }
        if (!j.busy) {
            if (j.failed) fprintf(stderr, "[setup] %s: %s\n", j.step.c_str(), j.why.c_str());
            if (j.done) settings_save();
            return j.done ? 0 : 1;
        }
        plat_sleep_until_ns(plat_now_ns() + 100000000ull);
    }
}

// ================================================================== the screen
static std::string picked;
static std::atomic<bool> has_picked{false};
static void on_pick(void *, const char *path) {
    pthread_mutex_lock(&lock);
    picked = path;
    pthread_mutex_unlock(&lock);
    has_picked = true;
}

static enum { MAIN, SETTINGS, HELP } screen;
static int help_game;

static bool card(int i, float x, float y, float w, float h, bool *play) {  // true: the setup's page
    Game &g = games[i];
    load_logo(g);
    Box b = {x, y, w, h};
    const std::string id = std::string("game/") + g.id;
    Item it = item(id, b);
    float bob = sinf((float)now * 0.9f + (float)i * 1.7f) * 7 * (0.35f + it.glow), grow = it.glow * 10;
    ImVec2 a = P(x - grow, y - grow), z = P(x + w + grow, y + h + grow);
    float r = 46 * S;
    for (int k = 3; k > 0 && it.glow > 0.02f; k--) {
        float o = (float)k * 6 * S;
        dl->AddRectFilled(ImVec2(a.x - o, a.y - o), ImVec2(z.x + o, z.y + o), IM_COL32(60, 225, 255, (int)(26 * it.glow)), r + o);
    }
    dl->AddRectFilled(a, z, IM_COL32(90, 150, 255, (int)(20 + 26 * it.glow)), r);
    dl->AddRect(a, z, it.glow > 0.5f ? IM_COL32(70, 236, 255, 255) : IM_COL32(150, 200, 255, 90), r, 0, (2.5f + 2.5f * it.glow) * S);
    float art = h - 190, ly = y + 30 + bob;
    if (g.logo) {
        float k = fminf((w - 110) / (float)g.lw, art / (float)g.lh), lw = (float)g.lw * k, lh = (float)g.lh * k;
        image(g.logo, {x + (w - lw) / 2, ly + (art - lh) / 2, lw, lh}, g.state == NO_FILES ? 0.5f : 1);
    } else {
        star(x + w / 2, ly + art * 0.38f, 70 + 8 * it.glow, i ? IM_COL32(110, 190, 255, 255) : YELLOW, IM_COL32(255, 255, 255, 210), sinf((float)now * 0.6f) * 0.15f);
        text(LARGE, 50, x + w / 2, ly + art * 0.80f, WHITE, g.name, 0.5f, true);
    }
    const char *label = g.state == READY ? "Play" : g.state == NO_CODE ? "Prepare" : "Set up";
    Box p = {x + w / 2 - 150, y + h - 128, 300, 78};
    pill(p, it.glow);
    text(NORMAL, 38, x + w / 2, p.y + p.h / 2, INK, label, 0.5f);
    if (it.chosen) {
        if (g.state == READY) *play = true;
        else if (g.state == NO_CODE) setup_start("", i);
        else return true;
    }
    return false;
}

static void progress_panel(void) {
    pthread_mutex_lock(&lock);
    auto j = job;
    pthread_mutex_unlock(&lock);
    static double shown;
    shown += (j.frac - shown) * 0.12;
    if (j.frac < shown - 0.2) shown = j.frac;
    Box b = {W / 2 - 560, H / 2 - 190, 1120, 380};
    panel(b);
    text(LARGE, 44, W / 2, b.y + 74, WHITE, j.step, 0.5f, true);
    float x0 = b.x + 90, x1 = b.x + b.w - 90, y = b.y + 178, x = x0 + (x1 - x0) * (float)shown;
    dl->AddRectFilled(P(x0, y - 15), P(x1, y + 15), IM_COL32(0, 50, 70, 190), 15 * S);
    if (x > x0 + 30) dl->AddRectFilled(P(x0, y - 15), P(x, y + 15), CYAN, 15 * S);
    star(x, y, 32, YELLOW, WHITE, (float)now * 1.5f);
    char t[16];
    snprintf(t, sizeof t, "%d%%", (int)(shown * 100));
    text(NORMAL, 32, W / 2, y + 58, WHITE, t, 0.5f);
    text(SMALL, 26, W / 2, b.y + b.h - 56, SOFT, "This is done once and takes a few minutes. The game's code is built from your own files.", 0.5f);
}

static bool frame(int *play) {  // false: quit
    sky(screen == MAIN ? 0 : 0.35f);
    pthread_mutex_lock(&lock);
    const bool busy = job.busy, failed = job.failed;
    const std::string what = job.step, why = job.why;
    pthread_mutex_unlock(&lock);
    static bool was_busy;
    if (was_busy && !busy) for (auto &g : games) g.state = state_of(g.id);
    was_busy = busy;
    if (has_picked.exchange(false)) {
        pthread_mutex_lock(&lock);
        std::string p = picked;
        pthread_mutex_unlock(&lock);
        screen = MAIN;
        setup_start(p, help_game);
    }
    if (busy) { progress_panel(); pressed(BACK); return true; }
    if (failed) {
        Box b = {W / 2 - 560, H / 2 - 220, 1120, 440};
        panel(b);
        text(LARGE, 44, W / 2, b.y + 80, WHITE, what, 0.5f, true);
        text_wrapped(NORMAL, 30, b.x + 80, b.y + 150, b.w - 160, SOFT, why);
        if (button("failed/ok", {W / 2 - 150, b.y + b.h - 116, 300, 76}, "OK", 38) | pressed(BACK)) {
            pthread_mutex_lock(&lock);
            job.failed = false;
            pthread_mutex_unlock(&lock);
        }
        return true;
    }
    static bool choosing;
    const bool was_choosing = choosing;
    if ((choosing = folders_draw())) return true;
    if (was_choosing) focus(screen == HELP ? "help/choose" : "");
    if (screen == SETTINGS) {
        float pw = 1240, ph = 900;
        if (!settings_draw({(W - pw) / 2, (H - ph) / 2 - 20, pw, ph}, false)) screen = MAIN, focus("settings");
        hints(W / 2, H - 46, settings_hints());
        return true;
    }
    if (screen == HELP) {
        Box b = {W / 2 - 600, H / 2 - 330, 1200, 660};
        panel(b, std::string("Set up ") + games[help_game].name);
        text_wrapped(NORMAL, 30, b.x + 60, b.y + 120, b.w - 120, WHITE,
                     PROJECT_NAME " plays your own copy of the game. Take its files out of it with a tool of your choice, with its update (" PROJECT_GAME_VERSIONS ") applied, "
                     "so that you have a folder with two folders in it:");
        text(NORMAL, 32, b.x + 100, b.y + 300, YELLOW, "exefs");
        text(SMALL, 28, b.x + 250, b.y + 300, SOFT, "the program: main, sdk and a few more");
        text(NORMAL, 32, b.x + 100, b.y + 352, YELLOW, "romfs");
        text(SMALL, 28, b.x + 250, b.y + 352, SOFT, "everything else: StageData, ObjectData, AudioRes ...");
        text_wrapped(NORMAL, 30, b.x + 60, b.y + 406, b.w - 120, WHITE, "Choose that folder. The files are copied next to " PROJECT_NAME "; yours stay as they are.");
        if (button("help/choose", {b.x + b.w / 2 - 20, b.y + b.h - 112, 420, 78}, "Choose the folder", 35)) choose_folder(on_pick, NULL);
        if (button("help/back", {b.x + b.w / 2 - 340, b.y + b.h - 112, 280, 78}, "Back", 35) | pressed(BACK)) screen = MAIN, focus(std::string("game/") + games[help_game].id);
        return true;
    }
    // the game
    text(LARGE, 60, W / 2, 84, WHITE, PROJECT_NAME, 0.5f, true);
    float w = fminf(760, W - 200), h = 620, x = W / 2 - w / 2, y = 170;
    bool go = false;
    if (card(PROJECT_GAME, x, y, w, h, &go)) help_game = PROJECT_GAME, screen = HELP, focus("help/choose");
    if (go) *play = PROJECT_GAME;
    UpdateInfo u = {};
    char msg[200] = "";
    float part = 0;
    int us = update_state(&u, &part, msg, sizeof msg);
    const bool offer = us == UPD_AVAILABLE || us == UPD_DOWNLOADING || us == UPD_INSTALLING || us == UPD_DONE || us == UPD_FAILED;
    const float bw = 300, by = y + h + 60;
    float bx = W / 2 - (offer ? 1.5f : 1) * bw - (offer ? 30 : 15);
    if (button("settings", {bx, by, bw, 74}, "Settings")) screen = SETTINGS, focus("");
    bx += bw + 30;
    if (offer) {
        char t[60];
        if (us == UPD_DOWNLOADING) snprintf(t, sizeof t, "Updating %d%%", (int)(part * 100));
        else snprintf(t, sizeof t, "%s", us == UPD_INSTALLING ? "Installing" : us == UPD_DONE ? "Restart" : us == UPD_FAILED ? "Try again" : (std::string("Get ") + u.tag).c_str());
        if (button("update", {bx, by, bw, 74}, t)) {
            if (us == UPD_DONE) update_restart();
            else if (us == UPD_FAILED) update_check_start(true);
            else if (us == UPD_AVAILABLE && u.installs) update_install_start();
            else if (us == UPD_AVAILABLE) open_link(u.page);
        }
        bx += bw + 30;
    }
    if (button("quit", {bx, by, bw, 74}, "Quit")) return false;
    if (us == UPD_FAILED && msg[0]) text(SMALL, 25, W / 2, by + 108, RED, msg, 0.5f);
    text(SMALL, 24, W - 28, H - 30, IM_COL32(200, 225, 255, 170), LARECOMP_VERSION, 1);
    return true;
}

extern "C" void launcher_run(const char *) {
    ui_window_init();
    for (auto &g : games) g.state = state_of(g.id);
    if (g_settings.check_updates) update_check_start(false);
    update_cleanup();
    screen = MAIN;
    focus(std::string("game/") + games[PROJECT_GAME].id);
    int play = -1;
    long n = 0;
    // (test) LARECOMP_UI_SHOT=<picture>:<file>,...: the start screen at those pictures
    for (uint64_t next = plat_now_ns(); play < 0;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); exit(0); }
            if (input_user_blocked(&e)) continue;
            input_pointer_event(&e);  // (what's being played with: the signs shown)
            if (bind_capture_event(&e)) continue;
            if (!ui::event(&e) || e.type == SDL_EVENT_KEY_UP || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP || e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) input_handle_event(&e);
        }
        menu_apply_window_requests(ui_window());
        if (mouse_shown()) SDL_ShowCursor();
        else SDL_HideCursor();
        static const float night[4] = {0.02f, 0.03f, 0.12f, 1};
        if (vk_frame_begin(night)) {
            n++;
            ui_test_keys();
            int w, h;
            SDL_GetWindowSizeInPixels(ui_window(), &w, &h);
            if (begin((float)w, (float)h)) {
                if (!frame(&play)) { LOG("[ui] quit\n"); exit(0); }
                end(vk_frame_cmd());
            }
            static char path[512];
            const char *shot = NULL;
            for (const char *s = getenv("LARECOMP_UI_SHOT"); s && *s;) {
                char *end;
                long at = strtol(s, &end, 10);
                const char *f = *end == ':' ? end + 1 : end, *stop = strchr(f, ',');
                if (at == n) snprintf(path, sizeof path, "%.*s", stop ? (int)(stop - f) : (int)strlen(f), f), shot = path;
                s = stop ? stop + 1 : NULL;
            }
            vk_frame_end(shot);
        }
        next += 8333333;  // (120 a second)
        uint64_t t = plat_now_ns();
        if (next < t) next = t;
        plat_sleep_until_ns(next);
    }
    game_select(games[play].id);
    g_settings.last_game = play;
    settings_save();
    LOG("[ui] %s\n", games[play].name);
}
