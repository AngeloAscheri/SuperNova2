// Yoshi's aim (Super Mario Galaxy 2). The Controls page's Light, Strong: what the tongue can grab counts as pointed at
// when the pointer is near it, not only when it's on it - the one nearest the pointer. The Game page's "Yoshi's tongue
// aims itself" (off unless chosen; it outranks those): the nearest thing on the screen it can grab, and the Star Pointer
// hidden while he's ridden.
//
// Each frame, all the game's lickable things (fruit, enemies, the flowers he swings from, the ones he pulls) ask whether
// the pointer is on them: YoshiFunction's tryYoshiEat, Lick, Capture, Pull and Projectile, which go on to tell Yoshi
// when it is. The question ends in StarPointerTarget::isPointing(pointer, depth, leeway): is the pointer within the
// thing's size on the screen, plus a leeway (screen units, 456 to the picture's height), and the thing no deeper than
// what the pointer is on. tools/patches.py YOSHI_AIM marks the five. Automatic answers their question whole
// (rt_yoshi_aim_ask): the pointer's hidden, and the game's own question would stop at that. Light and Strong answer
// isPointing (rt_yoshi_aim_point): how much more leeway each thing would need. Either way the best of those that asked
// in the last few frames is the one pointed at; Yoshi's own check still holds (nothing 1250 or more from him).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../settings.h"
#include "galaxy.h"
#include "game.h"

uint64_t renderer_present_count(void);
uint64_t input_buttons(void);                // runtime/hle/input.c
uint32_t rt_screen_width(uint32_t w);        // runtime/hle/picture.c: the game's screen width, as the window has it

#define IS_POINTING (game_build()->is_pointing)  // StarPointerTarget::isPointing
#define MAX_THINGS 64
#define TONGUE 1250.0f                      // YoshiLockOnManager: nothing this far from Yoshi or farther
#define MODE_YOSHI 10                       // MarioActor's PlayerMode riding Yoshi (MR::isPlayerElementModeYoshi)

static __thread uint64_t asking;  // the YoshiLockOnTarget whose question this is (the game's thread), else 0

void rt_yoshi_aim_in(uint64_t target) { asking = target; }

static bool automatic(void) { return g_settings.yoshi_auto && !strcmp(game_info()->id, "smg2"); }

// What a thing may need and still count: more leeway than the game's own (Light, Strong), or its distance from Yoshi
static float reach(void) {
    if (automatic()) return TONGUE;
    switch (g_settings.yoshi_aim) {
    case YOSHI_AIM_LIGHT: return 56;   // an eighth of the picture's height
    case YOSHI_AIM_STRONG: return 150; // a third
    default: return 0;
    }
}

// runtime/hle/pointer.c: no pointer while Yoshi is ridden, when his tongue aims itself
bool yoshi_aim_hides_pointer(void) { return automatic() && gx_mode() == MODE_YOSHI; }

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float rdf(uint64_t a) { float f; memcpy(&f, (const void *)(uintptr_t)a, 4); return f; }

// The game's answer with this leeway
static bool pointing(Cpu *c, uint64_t thing, uint64_t at, uint32_t depth, float leeway) {
    c->x[0] = thing, c->x[1] = at;
    c->v[0] = depth, c->v[1] = f2u(leeway);
    guest_call(c, IS_POINTING);
    return c->x[0] & 1;
}

// The things that asked lately, each with what it needed: some ask only every other frame, or every few
static struct { uint64_t thing, frame; float need; } seen[MAX_THINGS];
static int n_seen;
static uint64_t chosen_frame, chosen;  // the one pointed at now (the best of those that asked in the last frames)
#define KEPT 4                         // frames a thing's last answer counts

// Aiming itself: the one the tongue went for, while its button is held; once it's let go, passed over for a moment - the
// flower he swung from is still the nearest when he lets go of it, the next one is what's wanted
static uint64_t grabbed, passed_over, passed_until;
#define PASS_FRAMES 45

static int log_on = -1;  // (test) LARECOMP_LOG_YOSHI_AIM=1: the things in reach and the one chosen, as that changes; 2, 3: more

// The best, kept as long as nothing is clearly better (no flicker between two about as near)
static void choose(uint64_t frame) {
    if (automatic()) {
        static bool held;
        const bool now = (input_buttons() >> BIND_ZR) & 1;  // (the tongue's button, as the game sees it)
        if (now && !held) grabbed = chosen;
        if (!now && held && grabbed) passed_over = grabbed, passed_until = frame + PASS_FRAMES, grabbed = 0;
        held = now;
    }
    uint64_t best = 0, kept = 0;
    float best_need = INFINITY, kept_need = INFINITY;
    int n = 0;
    for (int i = 0; i < n_seen; i++) {
        if (seen[i].frame + KEPT < frame) continue;  // (gone, or no longer asking)
        seen[n++] = seen[i];
        if (seen[i].thing == passed_over && frame < passed_until) continue;
        if (seen[i].need < best_need) best = seen[i].thing, best_need = seen[i].need;
        if (seen[i].thing == chosen) kept = chosen, kept_need = seen[i].need;
    }
    n_seen = n;
    const uint64_t was = chosen;
    const float margin = automatic() ? best_need * 0.15f + 60 : reach() * 0.15f;
    chosen = kept && kept_need <= best_need + margin ? kept : best;
    if (log_on && chosen != was) {
        char list[400] = "";
        for (int i = 0, k = 0; i < n_seen && k + 24 < (int)sizeof list; i++)
            k += snprintf(list + k, sizeof list - k, " %llx:%.0f", (unsigned long long)seen[i].thing, seen[i].need);
        LOG("[yoshi aim] frame %llu: %d in reach (%s), pointed at: %llx\n", (unsigned long long)frame, n_seen, list, (unsigned long long)chosen);
    }
}

static void note(uint64_t thing, uint64_t frame, float need) {
    int i = 0;
    while (i < n_seen && seen[i].thing != thing) i++;
    if (!(need < reach())) {  // (out of reach now: forgotten)
        if (i < n_seen) seen[i] = seen[--n_seen];
        return;
    }
    if (i == n_seen) {
        if (n_seen == MAX_THINGS) return;
        n_seen++;
    }
    seen[i].thing = thing, seen[i].frame = frame, seen[i].need = need;
}

static void new_frame(void) {
    if (log_on < 0) log_on = getenv("LARECOMP_LOG_YOSHI_AIM") ? atoi(getenv("LARECOMP_LOG_YOSHI_AIM")) : 0;
    const uint64_t frame = renderer_present_count();
    if (frame != chosen_frame) chosen_frame = frame, choose(frame);  // (once a frame, from what was asked before)
}

// Where a StarPointerTarget is, as isPointing has it: its offset turned by its matrix, from its position (else the matrix's)
static bool place(uint64_t t, float out[3]) {
    const uint64_t pos = LD64(t + 0x18), mtx = LD64(t + 0x20);
    const float off[3] = {rdf(t + 4), rdf(t + 8), rdf(t + 0xc)};
    if (!mtx && !pos) return false;
    for (int r = 0; r < 3; r++) {
        const float from = pos ? rdf(pos + 4u * (uint64_t)r) : rdf(mtx + 16u * (uint64_t)r + 12);
        out[r] = from + off[r];
        if (mtx) {
            out[r] = from;
            for (int k = 0; k < 3; k++) out[r] += rdf(mtx + 16u * (uint64_t)r + 4u * (uint64_t)k) * off[k];
        }
    }
    return true;
}

// tools/patches.py, aiming itself: in place of a tryYoshi*'s question (MR::isStarPointerPointing1P(actor, ...)). The things on
// the screen or close to its sides, the nearest to Yoshi. 1: answered (x0), 0: the game asks itself
uint32_t rt_yoshi_aim_ask(Cpu *c, uint64_t lockon) {
    if (!automatic()) return 0;
    new_frame();
    const uint64_t frame = renderer_present_count(), lr = c->x[30];
    const uint64_t actor = lockon ? LD64(lockon) : 0, thing = actor ? LD64(actor + 0xc0) : 0, mario = gx_mario();
    static uint64_t middle;  // the screen's middle, where the hidden pointer would be
    if (!middle) middle = (uint64_t)(uintptr_t)hle_alloc(16);
    const float half_w = (float)rt_screen_width(0x32c) / 2;
    memcpy((void *)(uintptr_t)middle, &half_w, 4);
    const float half_h = 228;
    memcpy((void *)(uintptr_t)(middle + 4), &half_h, 4);
    float at[3], d = INFINITY;
    if (thing && mario && place(thing, at) && pointing(c, thing, middle, f2u(1e6f), half_w + 40)) {
        float dx = at[0] - rdf(mario + 0x1c), dy = at[1] - rdf(mario + 0x20), dz = at[2] - rdf(mario + 0x24);
        d = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    note(thing, frame, d);
    static int n_logged;
    if (log_on >= 2 && (d < INFINITY || log_on >= 3) && n_logged++ < 400)
        LOG("[yoshi aim] frame %llu: %llx asks (lock-on %llx): %.0f from Yoshi%s\n", (unsigned long long)frame, (unsigned long long)thing,
            (unsigned long long)lockon, d, thing == chosen && d < TONGUE ? " (pointed at)" : "");
    c->x[0] = thing && thing == chosen && d < TONGUE;
    c->x[30] = lr;
    return 1;
}

// tools/patches.py, Light and Strong: in place of the call to isPointing, while a tryYoshi* asks. 1: answered (x0), 0: the
// game asks itself
uint32_t rt_yoshi_aim_point(Cpu *c) {
    const float most = reach();
    if (!asking || most <= 0 || automatic()) return 0;
    new_frame();
    const uint64_t frame = renderer_present_count();
    const uint64_t thing = c->x[0], at = c->x[1], lr = c->x[30];
    const uint32_t depth = (uint32_t)c->v[0];
    const float leeway = u2f((uint32_t)c->v[1]);
    float need = INFINITY;
    bool on = pointing(c, thing, at, depth, leeway);
    // Near it, not on it: the depth the pointer reaches (the ground or wall it's on, as far as the camera's concerned) says
    // nothing about the thing, which is beside that line. How far the tongue reaches is Yoshi's own check
    const uint32_t deep = f2u(1e6f);
    if (on) need = 0;
    else if (pointing(c, thing, at, deep, leeway + most)) {
        float lo = 0, hi = most;  // (the game's answer only changes once as the leeway grows)
        for (int i = 0; i < 7; i++) {
            const float mid = (lo + hi) / 2;
            if (pointing(c, thing, at, deep, leeway + mid)) hi = mid;
            else lo = mid;
        }
        need = hi;
    }
    note(thing, frame, need);
    static int n_logged;  // (LARECOMP_LOG_YOSHI_AIM=2: each answer in reach, 3: each answer; the first 400)
    if (log_on >= 2 && (need < INFINITY || log_on >= 3) && n_logged++ < 400)
        LOG("[yoshi aim] frame %llu: %llx asks (lock-on %llx), leeway %.1f: needs %.1f more%s\n", (unsigned long long)frame, (unsigned long long)thing,
            (unsigned long long)asking, leeway, need, on ? " (on it)" : thing == chosen && need <= most ? " (pointed at)" : "");
    c->x[0] = on || (thing == chosen && need <= most);
    c->x[30] = lr;
    return 1;
}
