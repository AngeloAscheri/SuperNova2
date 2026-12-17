// The Star Pointer moved with a stick: R held, the left stick moves it and Mario stands still; R tapped brings it up or
// puts it back in the middle, as in the game (3DNewWorld's stick pointer, for Galaxy). With a gyro or without one.
//
// The console's pointer is the controller's gyro. Each frame the game's controller object fills a status block, the Wii
// Remote's as Galaxy knew it (0x76404cd154 in Super Mario Galaxy, the same code in Super Mario Galaxy 2): where it
// points, whether there's a sensor to tell, and whether it was put back in the middle just now - by R, held or not (and
// by ZR, Star Bits, with no sensor). What the stick adds goes on top there, so the gyro keeps working and the pointer
// stops at the screen's sides. Without a gyro the game sees a controller held level (motion.c), whose pointer rests in
// the middle, and the stick does all of it. With the mouse, or a Wii Remote that sees its sensor bar, the pointer is simply
// where that points.
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "game.h"
#include "pointer.h"
#include "wiimote.h"

uint64_t renderer_present_count(void);

// The status block: the pointer, -1..1 from the middle to the sides, y down; a sensor there; put back in the middle
#define S_X 0x24
#define S_Y 0x28
#define S_SENSOR 0x2c
#define S_RESET 0x2d

// The update of the game's Pro Controller object, and of its Joy-Con pair's (which goes on into the same code). There are
// more - a Joy-Con alone, handheld - which no controller here is.
// (Where: GameBuild's pointer, runtime/hle/game.c.)

static _Atomic uint32_t stick_bits[2];  // the left stick while it moves the pointer (-1..1, y up), else 0

void pointer_stick(float x, float y) {
    uint32_t b[2];
    memcpy(&b[0], &x, 4), memcpy(&b[1], &y, 4);
    stick_bits[0] = b[0], stick_bits[1] = b[1];
}

static float rdf(uint64_t a) { float f; memcpy(&f, (const void *)(uintptr_t)a, 4); return f; }
static void wrf(uint64_t a, float f) { memcpy((void *)(uintptr_t)a, &f, 4); }

// One axis: the stick's move on top of the game's own pointer, pushing on no further than the side
static float move(float at, float *add, float by) {
    float to = at + *add;
    if (by > 0 && to < 1) to = fminf(1, to + by);
    if (by < 0 && to > -1) to = fmaxf(-1, to + by);
    *add = to - at;
    return to;
}

static GuestFn g_update;
static float g_add[2];  // what the stick has added
static void rt_pointer_update(Cpu *c) {
    uint64_t st = c->x[1];
    g_update(c);
    extern bool yoshi_aim_hides_pointer(void);  // runtime/hle/yoshi_aim.c: Yoshi's tongue aims by itself, no pointer then
    if (yoshi_aim_hides_pointer()) {
        *(uint8_t *)(uintptr_t)(st + S_SENSOR) = 0;
        wrf(st + S_X, 0), wrf(st + S_Y, 0);
        g_add[0] = g_add[1] = 0;
        return;
    }
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    float dt = last_ns ? (float)((double)(now - last_ns) * 1e-9) : 0;
    last_ns = now;
    if (dt > 0.05f) dt = 0.05f;  // (a pause: no jump)
    extern bool motion_tilting(void);  // runtime/hle/motion.c: the left stick tilts the controller, which would move the pointer
    if (motion_tilting() && LD8(st + S_SENSOR)) wrf(st + S_X, 0), wrf(st + S_Y, 0);
    if (LD8(st + S_RESET) || !g_settings.stick_pointer) g_add[0] = g_add[1] = 0;
    float mx, my, r[4];
    extern bool input_mouse_points(float *x, float *y);  // runtime/hle/input.c
    extern void vk_game_rect(float r[4]);                // runtime/vk/guest.c: the picture in the window
    if (LD8(st + S_SENSOR) && input_mouse_points(&mx, &my)) {  // the mouse: just where it is
        vk_game_rect(r);
        g_add[0] = g_add[1] = 0;
        wrf(st + S_X, fmaxf(-1, fminf(1, (mx - r[0]) / r[2] * 2 - 1)));
        wrf(st + S_Y, fmaxf(-1, fminf(1, (my - r[1]) / r[3] * 2 - 1)));
        return;
    }
    if (g_settings.wiimote && LD8(st + S_SENSOR)) {
        static float at[2];
        WiimoteState w;
        wiimote_state(&w);
        if (w.connected) {  // (the sensor bar out of its sight: where it last pointed)
            const float k = 1 - powf(g_settings.wiimote_smooth, dt * 60);
            if (w.pointer_valid) at[0] += (w.pointer[0] - at[0]) * k, at[1] += (-w.pointer[1] - at[1]) * k;
            g_add[0] = g_add[1] = 0;
            wrf(st + S_X, fmaxf(-1, fminf(1, at[0]))), wrf(st + S_Y, fmaxf(-1, fminf(1, at[1])));
            return;
        }
    }
    if (!LD8(st + S_SENSOR) || !g_settings.stick_pointer) return;
    float s[2];
    for (int i = 0; i < 2; i++) {
        uint32_t b = stick_bits[i];
        memcpy(&s[i], &b, 4);
    }
    // a little curve: small pushes for fine aim, full tilt fast - the picture's width in 3/4 s at 100%
    float n = sqrtf(s[0] * s[0] + s[1] * s[1]);
    float k = n > 0 ? powf(fminf(n, 1), 1.5f) / n * (2 / 0.75f) * g_settings.stick_pointer_speed / 100 * dt : 0;
    wrf(st + S_X, move(rdf(st + S_X), &g_add[0], s[0] * k));
    wrf(st + S_Y, move(rdf(st + S_Y), &g_add[1], -s[1] * k * (16.0f / 9)));
    static int log_on = -1;  // (debug) LARECOMP_LOG_POINTER=1: where it is, six times a second
    if (log_on < 0) log_on = getenv("LARECOMP_LOG_POINTER") != NULL;
    if (log_on && renderer_present_count() % 10 == 0)
        LOG("[pointer] frame %llu: %.3f %.3f (the stick's part %.3f %.3f)%s\n", (unsigned long long)renderer_present_count(),
            rdf(st + S_X), rdf(st + S_Y), g_add[0], g_add[1], LD8(st + S_RESET) ? ", put back in the middle" : "");
}

void pointer_hooks_init(void) {  // (each boot: game.c game_hooks_init. Called through the object's table: an override sees it)
    static bool hooked;
    if (hooked) return;
    const uint64_t *update = game_build()->pointer;
    g_update = dispatch_lookup(update[0]);
    if (!g_update) { LOG("[pointer] the game's pointer code isn't at %llx: no stick pointer\n", (unsigned long long)update[0]); return; }
    for (int k = 0; k < 2; k++) hle_override(update[k], rt_pointer_update, "the game's pointer");
    hooked = true;
}
