// The interface's own small toolkit, for the start screen (launcher.mm) and the menu in the game (menu.mm): Galaxy's menus
// on Dear ImGui's drawing. White pills with a cyan edge for buttons, blue when the star points at them; teal panels; the
// night sky behind. Everything that can be chosen is an item: the arrow keys, a controller or the mouse go to it alike.
#pragma once
#include <stdint.h>

#include <functional>
#include <string>
#include <vector>

#include "imgui.h"
typedef union SDL_Event SDL_Event;

namespace ui {
enum Key { NONE, UP, DOWN, LEFT, RIGHT, OK, BACK, TAB_LEFT, TAB_RIGHT, MENU };

// Input (any thread): what an event means here. False: nothing to the interface
bool event(const SDL_Event *e);
void press(Key k);       // (tests, and the keys above)
bool pressed(Key k);     // this frame, and nothing has used it yet: used now
void hold_input(bool on);  // on: items are drawn but take no keys or mouse (they're under a panel shown over them)
bool mouse_shown(void);  // (it hides after ten seconds without moving)
// Typing into a text (the RetroAchievements login): the keyboard's keys go to it until Enter or Esc (or it's stopped:
// nullptr). Only from the interface's own thread; the window's text input starts on the main thread (menu.mm)
void type_into(std::string *text, int max_len = 64);
bool typing(const std::string *text = nullptr);  // something is typed into (that text)

// A frame: begin, items and drawing, end (which draws it into the window's command buffer)
bool begin(float w, float h);
void end(void *cmd);
extern ImDrawList *dl;
extern float S;      // pixels in a unit: 1080 units are the window's height, or what keeps 4:3 in a narrow one
extern float W, H;   // the window in units
extern double now;   // seconds
inline ImVec2 P(float x, float y) { return ImVec2(x * S, y * S); }  // units -> pixels

enum Font { SMALL, NORMAL, LARGE };
float text_width(Font f, float size, const std::string &t);
// align: 0 left, 0.5 centered, 1 right of x; y: the line's middle
void text(Font f, float size, float x, float y, ImU32 color, const std::string &t, float align = 0, bool shadow = false);
float text_wrapped(Font f, float size, float x, float y, float width, ImU32 color, const std::string &t);  // y: its top; its height

struct Box { float x, y, w, h; };
// An item: whether it's the one pointed at; chosen: OK or a click on it this frame
struct Item { bool lit, chosen; int step; float glow; };  // step: left / right on it (sides), glow: 0..1, how lit it looks
Item item(const std::string &id, Box b, bool sides = false);
void focus(const std::string &id);
bool focused(const std::string &id);

void pill(Box b, float glow, bool enabled = true);  // a button's body
bool button(const std::string &id, Box b, const std::string &label, float size = 34, bool enabled = true);
void panel(Box b, const std::string &title = "");
void star(float x, float y, float r, ImU32 fill, ImU32 edge, float turn = 0);  // a Galaxy star, rounded
void sky(float dim = 0);                                                      // the background; dim: 0 as it is .. 1 black
uint64_t picture(const void *rgba, int w, int h);                             // a texture
void image(uint64_t tex, Box b, float alpha = 1);
// A button's sign, for what's being played with (runtime/vk/signs.h: SIGN_*, BIND_*), that high, its left at x and its
// middle at y: how wide it is. And a line of them with what they do, its middle (align 0.5) or its right end (1) at x
float sign(int what, float x, float y, float size);
struct Hint { std::vector<int> signs; std::string text; };
void hints(float x, float y, const std::vector<Hint> &list, float align = 0.5f, float size = 26, ImU32 color = IM_COL32(200, 232, 244, 255));

// A list of settings, the same in the game and at the start screen: rows with a name, a value that left and right (or the
// mouse) change, and a line on what it does for the one pointed at. Scrolls.
struct Row {
    std::string name, help, id;          // (id: where two have the same name)
    std::function<std::string()> value;  // none: a button
    std::function<int()> sign;           // a button's sign before its value (-1: none now)
    std::function<void(int)> step;       // -1, +1
    std::function<void()> choose;        // OK on it
    std::function<float()> bar;          // a slider's place, 0..1
    std::function<bool()> enabled;
    bool heading = false;
};
void rows(const std::string &id, Box b, const std::vector<Row> &list);

static const ImU32 INK = IM_COL32(40, 48, 66, 255), WHITE = IM_COL32(255, 255, 255, 255), CYAN = IM_COL32(0, 214, 240, 255),
                   YELLOW = IM_COL32(255, 222, 70, 255), SOFT = IM_COL32(200, 232, 244, 255), RED = IM_COL32(255, 140, 128, 255);
}  // namespace ui

// The settings, page by page (menu.mm), for both places
struct Page {
    std::string name;
    std::vector<ui::Row> rows;
    std::function<void(ui::Box)> over;  // drawn over the rows' box after them (the login's QR code)
    std::function<bool()> modal;        // true: over is up, and the rows and tabs under it take no input; Back calls dismiss
    std::function<void()> dismiss;
};
std::vector<Page> settings_pages(bool in_game);
// The system's window to choose a folder in; done (any thread): what was chosen. And a web page or a folder, shown in its
// program. Neither in a hidden test run
void choose_folder(void (*done)(void *what_for, const char *path), void *what_for);
void open_link(const char *url);
// The same in our own window, where the system has none to show, as in Steam's Game Mode (folders.mm)
bool folders_ours(void);
void folders_open(void (*done)(void *what_for, const char *path), void *what_for);
bool folders_draw(void);  // the start screen, each frame: whether it's up
// The tabs and the page under them, in a panel: both places' settings. False: back was pressed
bool settings_draw(ui::Box b, bool in_game);
std::vector<ui::Hint> settings_hints(void);  // the line under it
