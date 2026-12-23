// The settings' pages, for the start screen and the game, and the menu in the game: F1, or Back + Start on a controller. The
// game stands still behind it (runtime/vk/guest.c waits while menu_is_open).
#include <SDL3/SDL.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>

#include "ui.h"
#include "../project.h"
extern "C" {
#include "../hle/game.h"
#include "../hle/skip.h"
#include "../input_bind.h"
#include "../log.h"
#include "../mods.h"
#include "../paths.h"
#include "../platform.h"
#include "../rt.h"
#include "../saveimport.h"
#include "../settings.h"
#include "../vk/signs.h"
#include "menu.h"
bool menu_is_open(void);
void menu_test_open(void);
bool menu_input_captured(void);
int menu_keyboard_run(const char *initial, int max_len, char *out, int cap);
SDL_Window *ui_window(void);
void input_pointer_event(const SDL_Event *e);  // runtime/hle/input.c
double vk_shown_rate(void);  // runtime/vk/guest.c: pictures a second, just now
}
using namespace ui;

// ================================================================== rows
static std::string num(double v, const char *unit = "") {
    char b[40];
    snprintf(b, sizeof b, "%g%s", v, unit);
    return b;
}
static void changed(void) { settings_save(); }

static Row heading(const char *name) {
    Row r;
    r.name = name, r.heading = true;
    return r;
}
static Row toggle(const char *name, const char *help, bool *v, std::function<void()> then = nullptr) {
    Row r;
    r.name = name, r.help = help;
    r.value = [v] { return std::string(*v ? "On" : "Off"); };
    r.step = [v, then](int) { *v = !*v; if (then) then(); changed(); };
    return r;
}
// one of several: their names, which one it is, and choosing another
static Row choice(const char *name, const char *help, std::vector<std::string> names, std::function<int()> get, std::function<void(int)> set) {
    Row r;
    r.name = name, r.help = help;
    r.value = [names, get] { int i = get(); return i >= 0 && i < (int)names.size() ? names[(size_t)i] : std::string("?"); };
    r.step = [names, get, set](int d) {
        int n = (int)names.size(), i = get();
        set(((i < 0 ? 0 : i + d) % n + n) % n);
        changed();
    };
    return r;
}
static Row slider(const char *name, const char *help, float *v, float lo, float hi, float by, std::function<std::string(float)> show) {
    Row r;
    r.name = name, r.help = help;
    r.value = [v, show] { return show(*v); };
    r.bar = [v, lo, hi] { return fminf(1, fmaxf(0, (*v - lo) / (hi - lo))); };
    r.step = [v, lo, hi, by](int d) { *v = fminf(hi, fmaxf(lo, roundf((*v + (float)d * by) / by) * by)); changed(); };
    return r;
}
static Row action(const char *name, const char *help, std::function<void()> go) {
    Row r;
    r.name = name, r.help = help, r.choose = go;
    return r;
}

// ================================================================== pages
static int display_rate(void) {
    SDL_DisplayID d = ui_window() ? SDL_GetDisplayForWindow(ui_window()) : 0;
    const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
    return m ? (int)lroundf(m->refresh_rate) : 0;
}
static std::atomic<bool> want_fullscreen{false};
static std::atomic<int> want_close{0}, want_restart{0};

static Page video(bool) {
    static const int rates[] = {60, 90, 120, 144, 165, 240};
    static const int lines[] = {0, 720, 1080, 1440, 2160, 2880, 4320, -75, -50};
    std::vector<std::string> rate_names, line_names;
    for (int r : rates) rate_names.push_back(num(r) + (r == display_rate() && r > 60 ? " (your display)" : ""));
    for (int l : lines) line_names.push_back(l == 0 ? "Your window's" : l > 0 ? (l == 2160 ? "4K" : l == 4320 ? "8K" : num(l, "p")) : num(-l, "% of your window"));
    Page p;
    p.name = "Video";
    p.rows.push_back(choice("Frame rate", "The game moves 60 times a second; above that, the pictures in between are drawn from its own. Smoother, and shown up to "
                            "a 60th of a second later. Choose what your display can show.",
                            rate_names,
                            [] { for (int i = 0; i < 6; i++) if (rates[i] == g_settings.frame_rate) return i; return 0; },
                            [](int i) { g_settings.frame_rate = rates[i]; }));
    p.rows.push_back(choice("Resolution", "How finely the game is drawn. Your window's: a pixel for each of its own. More is smoother edges for more of the GPU's time.",
                            line_names,
                            [] {
                                int m = g_settings.res_mode;
                                if (m == RES_Q75) return 7;
                                if (m == RES_Q50) return 8;
                                if (m == RES_FIXED) for (int i = 1; i < 7; i++) if (lines[i] == g_settings.res_lines) return i;
                                return 0;
                            },
                            [](int i) {
                                g_settings.res_mode = i == 0 ? RES_MATCH : i == 7 ? RES_Q75 : i == 8 ? RES_Q50 : RES_FIXED;
                                if (lines[i] > 0) g_settings.res_lines = lines[i];
                            }));
    p.rows.push_back(choice("Picture shape", "The window's: you see more of the galaxy to the sides, up to 32:9, or above and below on a narrower screen. "
                            "16:10: as on the Steam Deck's screen, more above and below than 16:9, with bars in a window of another shape. 16:9: as on the Switch.",
                            {"The window's", "16:10", "16:9"},
                            [] { return g_settings.aspect == ASPECT_16_10 ? 1 : g_settings.aspect == ASPECT_ORIGINAL ? 2 : 0; },
                            [](int i) { g_settings.aspect = i == 1 ? ASPECT_16_10 : i == 2 ? ASPECT_ORIGINAL : ASPECT_UNLOCKED; }));
    p.rows.push_back(toggle("Fullscreen", "The whole screen, or a window.", &g_settings.fullscreen, [] { want_fullscreen = true; }));
    p.rows.push_back(choice("V-Sync", "On: no tearing, shown as soon as can be. Strict: each picture waits its turn, the evenest when the frame rate is just your "
                            "display's. Off: the least delay, but it may tear.",
                            {"On", "Strict", "Off"}, [] { return g_settings.vsync_mode == VSYNC_IMMEDIATE ? 2 : g_settings.vsync_mode == VSYNC_FIFO ? 1 : 0; },
                            [](int i) { g_settings.vsync_mode = i == 2 ? VSYNC_IMMEDIATE : i == 1 ? VSYNC_FIFO : VSYNC_MAILBOX; }));
    p.rows.push_back(slider("Gamma", "Lightens or darkens the picture's middle tones; black and white stay as they are. 1: as the game makes it.",
                            &g_settings.gamma, 0.5f, 1.5f, 0.05f, [](float v) { char b[16]; snprintf(b, sizeof b, "%.2f", v); return std::string(b); }));
    p.rows.push_back(toggle("Show the frame rate", "Pictures a second, in the corner.", &g_settings.show_fps));
    p.rows.push_back(heading("HDR"));
    p.rows.push_back(toggle("HDR", "Stars, fire and glows brighter than white, on a display that has HDR switched on in the system's settings. From the next start on.", &g_settings.hdr));
    auto nits = [](float v) { return num(roundf(v)); };
    Row peak = slider("The display's peak", "The brightest it can show, in nits.", &g_settings.hdr_peak, 400, 4000, 50, nits), white = slider("White", "How bright ordinary white is, the menus' too, in nits.", &g_settings.hdr_white, 80, 400, 10, nits),
        boost = slider("Bright parts", "How far what's near white goes towards the peak.", &g_settings.hdr_boost, 0, 1, 0.05f, [](float v) { return num(roundf(v * 100), "%"); });
    peak.enabled = white.enabled = boost.enabled = [] { return g_settings.hdr; };
    p.rows.push_back(peak), p.rows.push_back(white), p.rows.push_back(boost);
    Row back = action("These three as they were", "", [] { g_settings.hdr_peak = 1000, g_settings.hdr_white = 200, g_settings.hdr_boost = 0.4f, changed(); });
    back.enabled = boost.enabled;
    p.rows.push_back(back);
    return p;
}
static Page controls(bool) {
    auto percent = [](float v) { return num(roundf(v), "%"); };
    auto share = [](float v) { return num(roundf(v * 100), "%"); };
    Page p;
    p.name = "Controls";
    p.rows.push_back(heading("Star Pointer"));
    const std::string r = bind_pad_label(g_bind_pad[BIND_R]);
    p.rows.push_back(toggle("Pointer on the left stick", ("Hold " + r + " and the left stick moves the Star Pointer while Mario stands still; tap " + r + " to put it back in the middle. "
                            "A controller with a gyro points with it as well.").c_str(), &g_settings.stick_pointer));
    Row speed = slider("Pointer speed", "How fast the stick moves it.", &g_settings.stick_pointer_speed, 25, 400, 25, percent);
    speed.enabled = [] { return g_settings.stick_pointer; };
    p.rows.push_back(speed);
    if (PROJECT_GAME == 1)  // (Yoshi: Galaxy 2's)
        p.rows.push_back(choice("Yoshi's aim", "What Yoshi's tongue can grab counts as pointed at when the pointer is near it, the nearest first. "
                                "Light: close by. Strong: a third of the screen around the pointer.", {"Off", "Light", "Strong"},
                                [] { return g_settings.yoshi_aim; }, [](int i) { g_settings.yoshi_aim = i; }));
    p.rows.push_back(choice("Tilt with the left stick", "A ray, a star ball or a glider is steered by tilting the controller. The left stick does it instead: "
                            "by itself where the controller has no gyro, or always.", {"Without a gyro", "Always", "Never"},
                            [] { return g_settings.stick_tilt; }, [](int i) { g_settings.stick_tilt = i; }));
    p.rows.push_back(toggle("Motion controls", "The controller's gyro points, tilts and spins, as a Joy-Con's does. Off if it drifts or the controller lies on a table.", &g_settings.gyro));
    p.rows.push_back(heading("Controller"));
    p.rows.push_back(choice("Face buttons", "By their labels: A is A wherever it is. As on a Switch: by place, A on the right. Xbox: A at the bottom.",
                            {"By their labels", "As on a Switch"}, [] { return g_settings.face_buttons; }, [](int i) { g_settings.face_buttons = i; }));
    p.rows.push_back(choice("Buttons shown", "The button signs in the game and in these menus. Automatic: those of what you play with, a controller's or the keyboard's and mouse's, as you have them set on the Buttons page.",
                            {"Automatic", "Switch", "Xbox", "PlayStation", "Keyboard and mouse"}, [] { return g_settings.button_icons; }, [](int i) { g_settings.button_icons = i; }));
    p.rows.push_back(slider("Left stick's dead zone", "How far it has to move before anything does. More if Mario walks on his own.", &g_settings.deadzone[0], 0, DEADZONE_MAX, 0.01f, share));
    p.rows.push_back(slider("Right stick's dead zone", "The same for the camera.", &g_settings.deadzone[1], 0, DEADZONE_MAX, 0.01f, share));
    p.rows.push_back(toggle("Rumble", "The controller shakes when the game says so.", &g_settings.rumble));
    Row strength = slider("Rumble strength", "", &g_settings.rumble_strength, 0, RUMBLE_STRENGTH_MAX, 0.1f, share);
    strength.enabled = [] { return g_settings.rumble; };
    p.rows.push_back(strength);
    return p;
}
// Each of the Switch's buttons: what it does in Galaxy, and what it's on here. OK on one waits for the new button or key
static Page buttons(bool) {
    static const int pad[] = {BIND_A, BIND_B, BIND_Y, BIND_X, BIND_ZL, BIND_ZR, BIND_R, BIND_L, BIND_PLUS, BIND_MINUS};
    static const int keys[] = {BIND_A, BIND_B, BIND_Y, BIND_ZL, BIND_ZR, BIND_R, BIND_L, BIND_PLUS, BIND_MINUS, BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT,
                               BIND_RS_UP, BIND_RS_DOWN, BIND_RS_LEFT, BIND_RS_RIGHT};
    Page p;
    p.name = "Buttons";
    auto row = [](int dev, int slot) {
        Row r;
        std::string what = bind_input_action(slot), name = bind_input_name(slot);
        r.id = dev == BIND_DEV_PAD ? "pad " : "key ";
        r.name = what.empty() ? name : what;
        if (dev == BIND_DEV_KEY && slot >= BIND_LS_UP) r.name = name;
        else if (!what.empty()) r.name += "  (" + name + ")";
        r.help = dev == BIND_DEV_PAD ? "OK, then press the controller's button for it. One that's taken changes places with it."
                                     : "OK, then press the key or mouse button for it. One that's taken changes places with it.";
        r.value = [dev, slot] {
            int d, s, ms;
            char b[120];
            if (bind_capture_active(&d, &s, &ms) && d == dev && s == slot) return std::string("Press it now ") + num((ms + 999) / 1000);
            return std::string(dev == BIND_DEV_PAD ? bind_pad_label(g_bind_pad[slot]) : bind_key_label(g_bind_key[slot]));
        };
        r.sign = [dev, slot] {
            int d, s, ms;
            const bool now_set = bind_capture_active(&d, &s, &ms) && d == dev && s == slot;
            return now_set || (dev == BIND_DEV_KEY && !g_bind_key[slot]) ? -1 : (dev == BIND_DEV_PAD ? SIGN_PAD : SIGN_KEY) + slot;
        };
        r.choose = [dev, slot] { bind_capture_begin(dev, slot); };
        return r;
    };
    p.rows.push_back(heading("Controller"));
    for (int s : pad) p.rows.push_back(row(BIND_DEV_PAD, s));
    p.rows.push_back(action("The controller's as they were", "All its buttons back to where " PROJECT_NAME " has them.", [] { bind_reset(BIND_DEV_PAD), changed(); }));
    p.rows.push_back(heading("Keyboard and mouse"));
    for (int s : keys) p.rows.push_back(row(BIND_DEV_KEY, s));
    p.rows.push_back(action("The keyboard's as they were", "All its keys back to where " PROJECT_NAME " has them.", [] { bind_reset(BIND_DEV_KEY), changed(); }));
    return p;
}
static Page sound(bool) {
    Page p;
    p.name = "Sound";
    p.rows.push_back(slider("Volume", "", &g_settings.volume, 0, 1, 0.05f, [](float v) { return num(roundf(v * 100), "%"); }));
    p.rows.push_back(choice("Speakers", "The game's sound is made for six speakers. Automatic: what your sound device has.", {"Automatic", "Stereo", "5.1", "7.1"},
                            [] { return g_settings.speakers; }, [](int i) { g_settings.speakers = i; }));
    return p;
}
static Page game_page(bool in_game) {
    std::vector<std::string> names(g_language_names, g_language_names + N_LANGUAGES);
    Page p;
    p.name = "Game";
    p.rows.push_back(choice("Language", in_game ? "The game's text. From the next start on." : "The game's text. Automatic: your computer's language.", names,
                            [] { return g_settings.language; }, [](int i) { g_settings.language = i; }));
    const std::string on_pad = std::string(bind_pad_label(SDL_GAMEPAD_BUTTON_BACK)) + " and " + bind_pad_label(PADB_RTRIGGER);
    p.rows.push_back(choice("Fast-forward", ("How fast the game runs while F4 is held, or " + on_pad + " on a controller. " + bind_pad_label(g_bind_pad[BIND_PLUS]) + ", or " +
                                             bind_key_label(g_bind_key[BIND_PLUS]) + " on the keyboard, skips a cutscene.").c_str(),
                            {"2 times", "3 times", "4 times"}, [] { return g_settings.fast_forward - 2; }, [](int i) { g_settings.fast_forward = i + 2; }));
    if (PROJECT_GAME == 1)
        p.rows.push_back(toggle("Yoshi's tongue aims itself", "Riding Yoshi, his tongue goes for the nearest thing on the screen it can grab, and the "
                                "pointer is hidden until you get off. Off: the pointer aims it, with the Controls page's Yoshi's aim.", &g_settings.yoshi_auto));
    if (!in_game) p.rows.push_back(toggle("Look for updates", "The start screen asks GitHub for a newer " PROJECT_NAME ".", &g_settings.check_updates));
    if (in_game) {
        p.rows.push_back(heading("Leave"));
        p.rows.push_back(action("Back to the start screen", "Ends the game. It keeps what it last saved; anything since then is lost.", [] { want_restart = 1; }));
        p.rows.push_back(action("Quit", "Closes " PROJECT_NAME ". The game keeps what it last saved; anything since then is lost.", [] { want_restart = 2; }));
    }
    return p;
}
static Page cheats(bool) {
    Page p;
    p.name = "Cheats";
    p.rows.push_back(toggle("Health never goes down", "Enemies still knock Mario about. What ends a life at once still does: a fall, a black hole.", &g_settings.cheat_health));
    p.rows.push_back(toggle("Lives never run out", "Losing one costs nothing.", &g_settings.cheat_lives));
    p.rows.push_back(toggle("Star Bits never run out", "Shoot them and feed hungry Lumas, and keep them all.", &g_settings.cheat_star_bits));
    return p;
}
// What the player brings along: saves from an emulator or a Switch, and mods. Only before a game runs (the start screen)
static const char *const game_names[2] = {"Super Mario Galaxy", "Super Mario Galaxy 2"};
static std::vector<FoundSave> found;
static std::string files_note, armed;       // what an import said; the save whose OK has to be pressed again
static std::atomic<int> picked_for{-1};     // a folder was chosen, for this game (the dialog's own thread)
static std::string picked;
static void look_for_files(void) {
    static FoundSave some[24];
    found.clear();
    for (int i = 0, n = saves_find(PROJECT_GAME, some, 24); i < n; i++) found.push_back(some[i]);
    mods_scan();
}
static struct { void (*done)(void *, const char *); void *what_for; } choosing;
static void SDLCALL on_choice(void *, const char *const *list, int) {
    if (list && list[0]) choosing.done(choosing.what_for, list[0]);
    else if (!list) LOG("[ui] no dialog of the system's: %s\n", SDL_GetError()), folders_open(choosing.done, choosing.what_for);
}
void choose_folder(void (*done)(void *, const char *), void *what_for) {
    choosing = {done, what_for};
    if (folders_ours()) folders_open(done, what_for);
    else if (SDL_getenv("LARECOMP_HIDDEN")) LOG("[ui] a folder would be chosen here\n");
    else SDL_ShowOpenFolderDialog(on_choice, NULL, ui_window(), NULL, false);
}
void open_link(const char *url) {
    if (SDL_getenv("LARECOMP_HIDDEN")) LOG("[ui] would open %s\n", url);
    else SDL_OpenURL(url);
}
static void on_folder(void *g, const char *path) { picked = path, picked_for = (int)(intptr_t)g; }
static void import(const FoundSave &s) {
    char backup[1200], msg[400];
    const bool ok = saves_import(&s, backup, sizeof backup, msg, sizeof msg);
    files_note = std::string(game_names[s.game]) + ": " + msg + (ok && backup[0] ? " Yours is kept, as a backup in the list." : "");
    armed.clear();
    look_for_files();
}
static Page files(void) {
    static bool looked;
    if (!looked) looked = true, look_for_files();
    if (picked_for >= 0) {
        FoundSave s;
        const int g = picked_for.exchange(-1);
        if (saves_from_folder(g, picked.c_str(), &s)) import(s);
        else files_note = std::string(game_names[g]) + ": there's no save of it in that folder (MarioGalaxy/GameData.bin).";
    }
    Page p;
    p.name = "Files";
    p.rows.push_back(heading("Bring a save over"));
    for (const FoundSave &s : found) {
        Row r;
        char when[40];
        const time_t t = (time_t)s.mtime;
        strftime(when, sizeof when, "%b %d, %Y", localtime(&t));
        r.id = s.dir;
        r.name = (strcmp(s.from, "Backup") ? std::string("From ") + s.from : std::string("Your earlier save")) +
                 (s.user[0] ? std::string(" (") + s.user + ")" : "");
        r.help = !files_note.empty() ? files_note : "Copies this save into " PROJECT_NAME ". The one you have now is kept as a backup.";
        r.value = [s, w = std::string(when)] { return armed == s.dir ? std::string("OK again: use it") : w; };
        r.choose = [s] { if (armed == s.dir) import(s); else armed = s.dir, files_note.clear(); };
        p.rows.push_back(r);
    }
    p.rows.push_back(action("From a folder", !files_note.empty() ? files_note.c_str() : "A backup's folder, or a portable emulator's. The save you have now is kept as a backup.",
                            [] { files_note.clear(); choose_folder(on_folder, (void *)(intptr_t)PROJECT_GAME); }));
    const int n = mods_count();
    for (int i = 0, shown = 0; i < n; i++) {
            ModInfo m;
            if (!mods_info(i, &m) || m.game != PROJECT_GAME) continue;
            if (!shown++) p.rows.push_back(heading("Mods"));
            Row r;
            r.id = "mod ", r.name = m.name;
            r.help = (m.files && m.textures ? num(m.files, " game files and ") + num(m.textures, " textures made for Dolphin")
                      : m.textures ? num(m.textures, " textures made for Dolphin (a texture pack)") : num(m.files, " game files")) +
                     ". OK: on or off. Left and right: up and down in the list; where two have the same file, the upper one's is used.";
            r.value = [m] { return std::string(m.on ? "On" : "Off"); };
            r.choose = [i, m] { mods_set_on(i, !m.on), changed(); };
            r.step = [i](int d) { mods_move(i, d), changed(); };
            p.rows.push_back(r);
        }
    if (!n) p.rows.push_back(heading("Mods"));
    p.rows.push_back(toggle("Load texture packs at start", "Texture packs made for Dolphin: every picture is loaded as the game starts, so none shows the "
                                                          "original first. Off: each is loaded the first time it's needed, after a moment.",
                            &g_settings.texpack_prefetch));
    p.rows.push_back(action("Open the mods folder", "A mod goes into its " PROJECT_GAME_ID " folder: its own folder, with its romfs folder "
                                                    "or a texture pack in it, or its zip as downloaded.", [] {
        std::string at = "file://";
        if (rt_data_root()[0] != '/') at += '/';
        for (const char *c = rt_data_root(); *c; c++) at += *c == '\\' ? std::string("/") : *c == ' ' ? std::string("%20") : std::string(1, *c);
        open_link((at + "/mods").c_str());
    }));
    p.rows.push_back(action("Look again", "For new saves and mods.", [] { files_note.clear(), look_for_files(); }));
    return p;
}
Page achievements_page(bool in_game);  // (achievements_ui.mm)
std::vector<Page> settings_pages(bool in_game) {
    std::vector<Page> p = {game_page(in_game), video(in_game), controls(in_game), buttons(in_game), sound(in_game), cheats(in_game),
                           achievements_page(in_game)};
    if (!in_game) p.push_back(files());
    return p;
}

static bool signs_keys(void) {
    SignsState s;
    signs_state(&s);
    return s.icons == SIGNS_KEYS;
}
std::vector<Hint> settings_hints(void) { return {{{SIGN_OK}, "Choose"}, {{SIGN_BACK}, "Back"}, {{SIGN_TAB_LEFT, SIGN_TAB_RIGHT}, "Pages"}}; }
static int tab;
bool settings_draw(Box b, bool in_game) {
    std::vector<Page> pages = settings_pages(in_game);
    panel(b);
    int n = (int)pages.size();
    if (tab >= n) tab = 0;
    // (a panel over the page, the login's QR code: nothing under it takes a click or a key, and Back closes it. Taps on
    // it went through to the rows: Achievements and its popups switched off, and a new code made, 2026-12-14)
    const bool modal = pages[(size_t)tab].modal && pages[(size_t)tab].modal();
    if (modal && pressed(BACK)) {
        if (pages[(size_t)tab].dismiss) pages[(size_t)tab].dismiss();
        return true;
    }
    hold_input(modal);
    if (modal) for (Key k : {UP, DOWN, LEFT, RIGHT}) while (pressed(k)) {}  // (the focus stays where it was under it)
    if (!modal && pressed(TAB_LEFT)) tab = (tab + n - 1) % n, focus(""), type_into(nullptr);
    if (!modal && pressed(TAB_RIGHT)) tab = (tab + 1) % n, focus(""), type_into(nullptr);
    float w = (b.w - 88 - (float)(n - 1) * 18) / (float)n;
    for (int i = 0; i < n; i++) {
        Box t = {b.x + 44 + (float)i * (w + 18), b.y + 32, w, 62};
        Item it = item("tab/" + pages[(size_t)i].name, t);
        if (it.chosen) tab = i;
        pill(t, i == tab ? fmaxf(0.85f, it.glow) : it.glow * 0.6f);
        const float fits = (t.w - 24) / fmaxf(1, text_width(NORMAL, 31, pages[(size_t)i].name)) * 31;  // (a long name: smaller)
        text(NORMAL, fminf(31, fits), t.x + t.w / 2, t.y + t.h / 2, INK, pages[(size_t)i].name, 0.5f);
    }
    const Page &p = pages[(size_t)tab];
    rows("page/" + p.name, {b.x + 50, b.y + 118, b.w - 112, b.h - 138}, p.rows);
    hold_input(false);
    if (p.over) p.over({b.x + 50, b.y + 118, b.w - 112, b.h - 138});
    if (focused(""))  // (a new page: its first row)
        for (auto &r : p.rows) if (!r.heading) { focus("page/" + p.name + "/" + r.id + r.name); break; }
    {   // (a button set: kept)
        static int last;
        int d, s, o, serial;
        int r = bind_last_result(&d, &s, &o, &serial);
        if (serial != last && (r == 1 || r == 2)) changed();
        last = serial;
        int ms;
        if (bind_capture_active(&d, &s, &ms)) return true;
    }
    return !pressed(BACK);
}

// ================================================================== in the game
static std::atomic<bool> open_now{false};
static std::atomic<uint64_t> closed_at{0};
static void set_open(bool on) {
    if (open_now == on) return;
    open_now = on;
    if (on) focus("");
    else closed_at = plat_now_ns();
    LOG("[menu] %s\n", on ? "opened" : "closed");
}
extern "C" bool menu_is_open(void) { return open_now; }
// (the buttons that close it aren't the game's: not until they're let go, at most a quarter of a second)
extern "C" bool menu_input_captured(void) { return open_now || (closed_at && plat_now_ns() - closed_at < 250000000ull); }
extern "C" void menu_test_open(void) { set_open(true); }

extern "C" bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F1 && !e->key.repeat) { set_open(!open_now); return true; }
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        const bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        int cd, cs, cm;
        if (bind_capture_active(&cd, &cs, &cm)) return bind_capture_event(e);
        if (down && back_down && start_down) { set_open(!open_now); return open_now; }
        if (open_now && down && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) { set_open(false); return true; }
    }
    if (!open_now) return false;
    if (bind_capture_event(e)) return true;
    if (ui::event(e)) {
        // (what's let go reaches the game too: it would hold the button else)
        return e->type != SDL_EVENT_KEY_UP && e->type != SDL_EVENT_GAMEPAD_BUTTON_UP && e->type != SDL_EVENT_GAMEPAD_AXIS_MOTION;
    }
    return e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
}
extern "C" void menu_apply_window_requests(void *w) {
    if (want_fullscreen.exchange(false)) SDL_SetWindowFullscreen((SDL_Window *)w, g_settings.fullscreen);
    static bool text_on;  // (a text typed into: the window's text input, for every keyboard layout)
    if (ui::typing() != text_on) {
        text_on = ui::typing();
        if (text_on) SDL_StartTextInput((SDL_Window *)w);
        else SDL_StopTextInput((SDL_Window *)w);
    }
    switch (want_restart.exchange(0)) {
    case 1:
        SDL_setenv_unsafe("LARECOMP_START_SCREEN", "1", 1);
#ifdef _WIN32
        _putenv_s("LARECOMP_START_SCREEN", "1");
#endif
        log_finish("back to the start screen");
        fflush(stderr);
        plat_exec(NULL);
        break;
    case 2: LOG("[menu] quit\n"); app_quit();
    default: break;
    }
}

// (test) LARECOMP_UI_KEYS=<picture>:<key>,...: keys pressed at those pictures of the interface's own; "pad" and "keyboard":
// a button of each, as any event says what's being played with
void ui_test_keys(void) {
    static const char *const names[] = {"", "up", "down", "left", "right", "ok", "back", "tableft", "tabright", "menu"};
    static long n;
    n++;
    const char *e = getenv("LARECOMP_UI_KEYS");
    while (e && *e) {
        char *end;
        long at = strtol(e, &end, 10);
        if (*end != ':') break;
        const char *k = end + 1, *stop = strchr(k, ',');
        size_t l = stop ? (size_t)(stop - k) : strlen(k);
        if (at == n)
        {
            for (int i = 1; i < 10; i++) if (strlen(names[i]) == l && !strncmp(k, names[i], l)) press((Key)i);
            SDL_Event d = {};
            d.type = !strncmp(k, "pad", 3) ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_KEY_DOWN, d.key.scancode = SDL_SCANCODE_A;
            if (!strncmp(k, "pad", 3) || !strncmp(k, "keyboard", 8)) input_pointer_event(&d);
        }
        e = stop ? stop + 1 : NULL;
    }
}

bool achievements_popup_wanted(void);  // (achievements_ui.mm)
void achievements_popup_draw(void);
extern "C" void menu_render(void *cmd, uint32_t w, uint32_t h) {
    const bool show = open_now;
    const bool dark = skip_running(), hint = skip_hint(), fast = !dark && game_speed() > 1, popup = achievements_popup_wanted();
    if (!show && !g_settings.show_fps && !dark && !hint && !fast && !popup) return;
    if (show) ui_test_keys();
    if (!begin((float)w, (float)h)) return;
    if (show) {
        dl->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h), IM_COL32(0, 8, 30, 120));
        float pw = 1240, ph = 900;
        if (!settings_draw({(W - pw) / 2, (H - ph) / 2 - 20, pw, ph}, true)) set_open(false);
        std::vector<Hint> line = settings_hints();
        line.push_back({signs_keys() ? std::vector<int>{SIGN_MENU} : std::vector<int>{SIGN_MENU_HELD, SIGN_MENU}, "Close"});
        hints(W / 2, H - 46, line);
    }
    if (!show && (dark || hint)) {
        if (dark) star(W - 70, H - 64, 30, YELLOW, WHITE, (float)(now * 3));
        else hints(W - 40, H - 36, {{{BIND_PLUS}, "Skip"}}, 1, 30, WHITE);  // (whatever Plus is on: skip.c; below the game's own button there)
    }
    if (!show && fast)  // two arrows
        for (int i = 0; i < 2; i++) {
            const float x = W - 96 + (float)i * 28, y = 48;
            dl->AddTriangleFilled(P(x, y - 18), P(x + 26, y), P(x, y + 18), IM_COL32(255, 222, 70, 230));
        }
    if (popup) achievements_popup_draw();
    if (g_settings.show_fps) {
        char t[40];
        snprintf(t, sizeof t, "%.0f", vk_shown_rate());
        text(NORMAL, 32, 28, 36, IM_COL32(255, 236, 120, 255), t, 0, true);
    }
    end(cmd);
}

// ---- the system keyboard the game may ask for (swkbd.c): neither Galaxy names anything with it
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    (void)initial, (void)max_len;
    if (cap) out[0] = 0;
    return 0;
}
