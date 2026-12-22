// What the runtime knows about the game being played, and its hooks into the game's code. Two games: Super Mario Galaxy
// and Super Mario Galaxy 2, each its own program (main) over the same SDK, so every address here is per game.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../achievements.h"
#include "../settings.h"
#include "game.h"
#include "pointer.h"
#include "skip.h"

static const GameInfo k_games[] = {
    {"smg1", "Super Mario Galaxy", 0x010099C022B96000ull},
    {"smg2", "Super Mario Galaxy 2", 0x0100FD8022DAA000ull},
};
static int g_game;

// Each version's main has its own addresses, even where nothing a player sees changed
static const GameBuild k_builds[] = {
    {"0b4724e22d51a00b", 0, "1.2.0", MAIN_BASE + 0xaa455178ull, MAIN_BASE + 0x7fcd88, MAIN_BASE + 0x7fcdc0, MAIN_BASE + 0x7fcf88,
     MAIN_BASE + 0x7fcd50, MAIN_BASE + 0x806ba0, {MAIN_BASE + 0x4cd154, MAIN_BASE + 0x4cd2e4}, 0, {0, 0}},
    {"9d08cadcbcc1cea4", 0, "1.3.1", MAIN_BASE + 0xaa456178ull, MAIN_BASE + 0x7fdda8, MAIN_BASE + 0x7fdde0, MAIN_BASE + 0x7fdfb8,
     MAIN_BASE + 0x7fdd70, MAIN_BASE + 0x807bd0, {MAIN_BASE + 0x4cd074, MAIN_BASE + 0x4cd204}, 0, {0, 0}},
    {"c3225b609ad4f3ba", 1, "1.2.0", MAIN_BASE + 0x98a80178ull, MAIN_BASE + 0x903248, MAIN_BASE + 0x903280, MAIN_BASE + 0x903530,
     MAIN_BASE + 0x9034f8, MAIN_BASE + 0x905038, {MAIN_BASE + 0x5ba0b4, MAIN_BASE + 0x5ba244}, MAIN_BASE + 0x25b684, {MAIN_BASE + 0xa16a80, MAIN_BASE + 0xa16a88}},
    {"7ff9f6fe1d509c76", 1, "1.3.1", MAIN_BASE + 0x98a81178ull, MAIN_BASE + 0x904268, MAIN_BASE + 0x9042a0, MAIN_BASE + 0x904550,
     MAIN_BASE + 0x904518, MAIN_BASE + 0x906058, {MAIN_BASE + 0x5b9f94, MAIN_BASE + 0x5ba124}, MAIN_BASE + 0x25b3a4, {MAIN_BASE + 0xa17ab8, MAIN_BASE + 0xa17ac0}},
    {"4c4513d976582b4a", 1, "1.4.0", MAIN_BASE + 0x98a85178ull, MAIN_BASE + 0x906278, MAIN_BASE + 0x9062b0, MAIN_BASE + 0x906560,
     MAIN_BASE + 0x906528, MAIN_BASE + 0x908080, {MAIN_BASE + 0x5bb454, MAIN_BASE + 0x5bb5e4}, MAIN_BASE + 0x25c154, {MAIN_BASE + 0xa1b320, MAIN_BASE + 0xa1b328}},
};
static const GameBuild *g_build;

const GameInfo *game_info(void) { return &k_games[g_game]; }
bool game_select(const char *id) {
    for (int i = 0; i < (int)(sizeof k_games / sizeof k_games[0]); i++)
        if (id && !strcmp(id, k_games[i].id)) { g_game = i; return true; }
    return false;
}

const GameBuild *game_build(void) {
    if (g_build && g_build->game == g_game) return g_build;
    for (size_t i = 0; i < sizeof k_builds / sizeof *k_builds; i++) if (k_builds[i].game == g_game) return &k_builds[i];  // (before the boot)
    return NULL;
}
const GameBuild *game_build_of(const char *main_path, bool *program) {
    uint8_t h[0x60];
    FILE *f = fopen(main_path, "rb");
    const bool ok = f && fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    if (f) fclose(f);
    if (program) *program = ok;
    char id[17];
    for (int i = 0; ok && i < 8; i++) snprintf(id + i * 2, 3, "%02x", h[0x40 + i]);  // (its build id, 64 bytes in)
    for (size_t i = 0; ok && i < sizeof k_builds / sizeof *k_builds; i++) if (!strcmp(id, k_builds[i].build_id)) return &k_builds[i];
    return NULL;
}
bool game_build_select(const char *exefs) {
    char path[1100];
    snprintf(path, sizeof path, "%s/main", exefs);
    const GameBuild *b = game_build_of(path, NULL);
    if (!b || b->game != g_game) return false;
    g_build = b;
    LOG("[boot] %s v%s (main %s)\n", game_info()->name, b->version, b->build_id);
    return true;
}

void game_hooks_init(void) {  // (each boot, after dispatch_init)
    pointer_hooks_init();
}

// ---- where the player is. The GameSystem's scene controller keeps what's running: the scene ("Logo", "Title", "Game"
// ...), the stage as its files are named ("FileSelect", "EggStarGalaxy" ...) and the scenario (the star chosen)
static const struct { const char *game; int name; } k_system[] = {{"smg1", 0x20}, {"smg2", 0x40}};  // (name: how long one is)
static bool name_at(uint64_t a, char out[33]) {
    for (int i = 0; i < 32; i++) {
        char ch = *(const char *)(uintptr_t)(a + (uint64_t)i);
        out[i] = ch;
        if (!ch) return i > 0;
        if (ch < 0x20 || ch > 0x7E) return false;
    }
    return false;
}
bool game_where(char scene[33], char stage[33], int *scenario) {
    scene[0] = stage[0] = 0, *scenario = 0;
    for (size_t i = 0; i < sizeof k_system / sizeof k_system[0]; i++) {
        if (strcmp(k_system[i].game, game_info()->id)) continue;
        uint64_t sys = *(const uint64_t *)(uintptr_t)game_build()->system;
        if (sys < GUEST_LO || sys > GUEST_HI - 0x100) return false;
        uint64_t ctl = *(const uint64_t *)(uintptr_t)(sys + 0x48);
        if (ctl < GUEST_LO || ctl > GUEST_HI - 0x100) return false;
        if (!name_at(ctl, scene)) return false;
        if (!name_at(ctl + (uint64_t)k_system[i].name, stage)) stage[0] = 0;
        *scenario = *(const int *)(uintptr_t)(ctl + (uint64_t)k_system[i].name * 2);
        return true;
    }
    return false;
}
// (test) LARECOMP_WARP=<stage>:<star>: that galaxy in place of the first one the game goes to from a file. What's next
// stands behind what's running in the scene controller for some frames, as it's about to be loaded
static void warp(void) {
    static int state;  // 0: not read yet, 1: waiting, 2: done or none
    static char to[40];
    static int star = 1;
    if (!state) {
        const char *e = getenv("LARECOMP_WARP");
        state = e && sscanf(e, "%39[^:]:%d", to, &star) >= 1 ? 1 : 2;
    }
    if (state != 1) return;
    for (size_t i = 0; i < sizeof k_system / sizeof k_system[0]; i++) {
        if (strcmp(k_system[i].game, game_info()->id)) continue;
        uint64_t sys = *(const uint64_t *)(uintptr_t)game_build()->system, ctl = sys > GUEST_LO && sys < GUEST_HI - 0x100 ? *(const uint64_t *)(uintptr_t)(sys + 0x48) : 0;
        if (ctl < GUEST_LO || ctl > GUEST_HI - 0x400) return;
        const uint64_t len = (uint64_t)k_system[i].name;
        for (uint64_t o = len * 2; o < 0x200; o += 8) {
            char s[33];
            if (!name_at(ctl + o, s) || strlen(s) < 8 || strcmp(s + strlen(s) - 6, "Galaxy")) continue;
            if (!strcmp(s, "MarioFaceShipGalaxy")) {  // (Galaxy 2 runs the Starship's own sequence then, with what only that stage has)
                LOG("[state] warp: not from a file that goes on at the Starship; take a new one\n"), state = 2;
                return;
            }
            LOG("[state] warp: %s (next, at +%llx, star %d) -> %s star %d\n", s, (unsigned long long)o, *(int *)(uintptr_t)(ctl + o + len), to, star);
            snprintf((char *)(uintptr_t)(ctl + o), len, "%s", to);
            ((int *)(uintptr_t)(ctl + o + len))[0] = star;
            ((int *)(uintptr_t)(ctl + o + len))[1] = star;
            state = 2;
            return;
        }
    }
}
// (test) LARECOMP_TELEPORT=<frame>:<x>,<y>,<z>[:<frames>][;...]: Mario put there (Galaxy 2's MarioActor, +0x1c) from that
// presented frame on, for a few frames - a stage's far part without walking there. Up to 4, in order; after the first, where
// he is goes in the log twice a second
static void teleport(void) {
    static int count = -1, next;
    static struct { unsigned long at, n; float to[3]; } t[4];
    if (count < 0) {
        count = 0;
        for (const char *e = getenv("LARECOMP_TELEPORT"); e && *e && count < 4;) {
            t[count].n = 8;
            if (sscanf(e, "%lu:%f,%f,%f:%lu", &t[count].at, &t[count].to[0], &t[count].to[1], &t[count].to[2], &t[count].n) >= 4) count++;
            e = strchr(e, ';');
            if (e) e++;
        }
    }
    if (!count || strcmp(game_info()->id, "smg2")) return;
    extern uint64_t renderer_present_count(void);
    extern uint64_t gx_mario(void);
    const uint64_t f = renderer_present_count(), m = gx_mario();
    if (f > t[0].at && f % 30 == 0 && m) {
        float p[3];
        memcpy(p, (const void *)(uintptr_t)(m + 0x1c), sizeof p);
        LOG("[state] frame %llu: Mario at %.0f %.0f %.0f\n", (unsigned long long)f, p[0], p[1], p[2]);
    }
    if (next >= count || f < t[next].at) return;
    if (m) memcpy((void *)(uintptr_t)(m + 0x1c), t[next].to, sizeof t[next].to);
    if (f == t[next].at || f + 1 == t[next].at + t[next].n)
        LOG("[state] teleport: Mario at %.0f %.0f %.0f (frame %llu)\n", t[next].to[0], t[next].to[1], t[next].to[2], (unsigned long long)f);
    if (f + 1 >= t[next].at + t[next].n) next++;
}
// (tools/patches.py: the storybook a new file starts with is only in the castle's garden)
uint32_t rt_no_prologue(void) { return getenv("LARECOMP_WARP") != NULL; }
void game_note_place(void) {  // (each presented frame: the log says where the player goes)
    static char was[80];
    char scene[33], stage[33], now[80];
    int n;
    warp();
    teleport();
    skip_frame();
    achievements_frame();
    if (!game_where(scene, stage, &n)) return;
    snprintf(now, sizeof now, "%s%s%s", scene, stage[0] ? ", " : "", stage);
    if (n > 0 && n < 20) snprintf(now + strlen(now), sizeof now - strlen(now), ", star %d", n);
    if (!strcmp(now, was)) return;
    snprintf(was, sizeof was, "%s", now);
    LOG("[state] %s\n", now);
}
const char *game_level_name(void);
// Whether the stage has a glider, steered by tilting the controller (motion.c; star balls and rays are known by their code)
int game_tilts(void) {
    static const char *const stages[] = {"JungleGliderGalaxy", "ChallengeGliderGalaxy"};
    const char *at = game_level_name();
    for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++) if (!strcmp(at, stages[i])) return 1;
    return 0;
}
const char *game_level_name(void) {
    static _Thread_local char stage[33];
    char scene[33];
    int n;
    return game_where(scene, stage, &n) && stage[0] ? stage : "?";
}

// ---- changes to the game
int rt_mod(int id) { (void)id; return 0; }

int g_start_screen;  // the start screen is up: nothing of the game is loaded
void game_crash_note(void) {  // (runtime/dispatch.c: the crash report)
    char scene[33] = "", stage[33] = "";
    int n = 0;
    const bool there = !g_start_screen && game_where(scene, stage, &n);
    LOG("[crash] playing %s: %s %s, star %d\n", game_info()->name, there ? scene : "not started", stage, n);
}
static const char *const k_galaxy_names[][2] = {  // (the games' own English names)
    {"MarioFaceShipGalaxy", "Starship Mario"},    {"AbekobeGalaxy", "Rightside Down Galaxy"}, {"AncientExcavationGalaxy", "Clockwork Ruins Galaxy"},
    {"AstroGalaxy", "the Comet Observatory"}, {"BattleShipGalaxy", "Battlerock Galaxy"}, {"BeltConveyerExGalaxy", "Sweet Sweet Galaxy"},
    {"BigGalaxy", "Supermassive Galaxy"}, {"BigTree2Galaxy", "Tall Trunk Galaxy"}, {"BigWaterFallGalaxy", "Hightail Falls Galaxy"},
    {"BreakDownPlanetGalaxy", "Hurry-Scurry Galaxy"}, {"CannonFleetGalaxy", "Dreadnought Galaxy"},
    {"ChallengeGliderGalaxy", "Fleet Glide Galaxy"}, {"ChaosGravityGalaxy", "Upside Dizzy Galaxy"},
    {"CloudGardenGalaxy", "Cloudy Court Galaxy"}, {"CocoonExGalaxy", "Sling Pod Galaxy"}, {"CosmosGardenGalaxy", "Gusty Garden Galaxy"},
    {"CubeBubbleExLv1Galaxy", "Bubble Breeze Galaxy"}, {"CubeBubbleExLv2Galaxy", "Bubble Blast Galaxy"},
    {"DarkRoomGalaxy", "Matter Splatter Galaxy"}, {"DigMineGalaxy", "Spin-Dig Galaxy"}, {"DimensionBigCastleGalaxy", "Grandmaster Galaxy"},
    {"EggStarGalaxy", "Good Egg Galaxy"}, {"FactoryGalaxy", "Toy Time Galaxy"}, {"FishTunnelGalaxy", "Bigmouth Galaxy"},
    {"FlipPanelExGalaxy", "Flipswitch Galaxy"}, {"FloaterOtaKingGalaxy", "Bowser Jr.'s Lava Reactor"},
    {"FlowerHighlandGalaxy", "Honeybloom Galaxy"}, {"GhostConveyorGalaxy", "Haunty Halls Galaxy"},
    {"GoroRockGalaxy", "Boulder Bowl Galaxy"}, {"HeavenlyBeachGalaxy", "Beach Bowl Galaxy"}, {"HeavensDoorGalaxy", "Gateway Galaxy"},
    {"HellProminenceGalaxy", "Melty Molten Galaxy"}, {"HomeCenterGalaxy", "Puzzle Plank Galaxy"}, {"HoneyBeeExGalaxy", "Honeyclimb Galaxy"},
    {"HoneyBeeKingdomGalaxy", "Honeyhive Galaxy"}, {"HoneyBeeVillageGalaxy", "Honeyhop Galaxy"}, {"IceVolcanoGalaxy", "Freezeflame Galaxy"},
    {"IslandFleetGalaxy", "Sky Station Galaxy"}, {"JungleGliderGalaxy", "Wild Glide Galaxy"}, {"KachikochiLavaGalaxy", "Shiverburn Galaxy"},
    {"KingOfKingsGalaxy", "Boss Blitz Galaxy"}, {"KoopaBattleVs1Galaxy", "Bowser's Star Reactor"},
    {"KoopaBattleVs2Galaxy", "Bowser's Dark Matter Plant"}, {"KoopaBattleVs3Galaxy", "Bowser's Galaxy Reactor"},
    {"KoopaJrLv2Galaxy", "Bowser Jr.'s Fearsome Fleet"}, {"KoopaJrShipLv1Galaxy", "Bowser Jr.'s Airship Armada"},
    {"LongForCastleGalaxy", "Throwback Galaxy"}, {"MadnessOnimasuGalaxy", "Stone Cyclone Galaxy"}, {"MagicGalaxy", "Battle Belt Galaxy"},
    {"MarioOnMarioGalaxy", "Mario Squared Galaxy"}, {"MemoryRoadGalaxy", "Flash Black Galaxy"},
    {"MokumokuValleyGalaxy", "Fluffy Bluff Galaxy"}, {"MysteryCandyGalaxy", "Sweet Mystery Galaxy"},
    {"OceanFloaterLandGalaxy", "Buoy Base Galaxy"}, {"OceanPhantomCaveGalaxy", "Deep Dark Galaxy"}, {"OceanRingGalaxy", "Sea Slide Galaxy"},
    {"OmoteuLandGalaxy", "Flipsville Galaxy"}, {"PeachCastleFinalGalaxy", "Grand Finale Galaxy"},
    {"PeachCastleGardenGalaxy", "Castle Gardens"}, {"PhantomGalaxy", "Ghostly Galaxy"}, {"QuicksandGalaxy", "Slipsand Galaxy"},
    {"RedBlueExGalaxy", "Flip-Swap Galaxy"}, {"ReverseKingdomGalaxy", "Gold Leaf Galaxy"}, {"SandClockGalaxy", "Dusty Dune Galaxy"},
    {"SecretAthleticGalaxy", "Twisty Trials Galaxy"}, {"SkullSharkGalaxy", "Bonefin Galaxy"}, {"SnowCapsuleGalaxy", "Snow Cap Galaxy"},
    {"StarCreekGalaxy", "Cosmic Cove Galaxy"}, {"StarDustGalaxy", "Space Junk Galaxy"}, {"SurfingLv1Galaxy", "Loopdeeloop Galaxy"},
    {"SurfingLv2Galaxy", "Loopdeeswoop Galaxy"}, {"SwitchMoveBlockGalaxy", "Flip-Out Galaxy"},
    {"TamakoroExLv1Galaxy", "Rolling Green Galaxy"}, {"TamakoroExLv2Galaxy", "Rolling Gizmo Galaxy"},
    {"TamakoroPlanetGalaxy", "Rolling Masterpiece Galaxy"}, {"TamakoroSliderGalaxy", "Rolling Coaster Galaxy"},
    {"TearDropGalaxy", "Drip Drop Galaxy"}, {"TeresaLabyrinthGalaxy", "Boo Moon Galaxy"}, {"TeresaMario2DGalaxy", "Boo's Boneyard Galaxy"},
    {"ThunderFleetGalaxy", "Space Storm Galaxy"}, {"TimerSwitchingPlatformGalaxy", "Beat Block Galaxy"},
    {"TransformationExGalaxy", "Sand Spiral Galaxy"}, {"TriLegLv1Galaxy", "Bowser Jr.'s Robot Reactor"},
    {"TropicalResortGalaxy", "Starshine Beach Galaxy"}, {"TwisterTowerGalaxy", "Melty Monster Galaxy"},
    {"UnderGroundDangeonGalaxy", "Slimy Spring Galaxy"}, {"VsKoopaGravityGalaxy", "Bowser's Gravity Gauntlet"},
    {"VsKoopaJrLv1Galaxy", "Bowser Jr.'s Fiery Flotilla"}, {"VsKoopaJrLv3Galaxy", "Bowser Jr.'s Boom Bunker"},
    {"VsKoopaLv1Galaxy", "Bowser's Lava Lair"}, {"VsKoopaLv3Galaxy", "Bowser's Galaxy Generator"},
    {"WanwanFactoryGalaxy", "Chompworks Galaxy"}, {"WhiteSnowGalaxy", "Freezy Flake Galaxy"}, {"YosshiHomeGalaxy", "Yoshi Star Galaxy"},
};
// Where the player is, for RetroAchievements' "now playing" (runtime/retroach.c): the galaxy and the star. False: not in
// a galaxy (the start screen, the title, the file menu)
bool game_presence(char *out, size_t cap) {
    char scene[33], stage[33];
    int n;
    if (g_start_screen || !game_where(scene, stage, &n) || strcmp(scene, "Game") || !strstr(stage, "Galaxy")) return false;
    const char *name = stage;
    for (size_t i = 0; i < sizeof k_galaxy_names / sizeof *k_galaxy_names; i++)
        if (!strcmp(k_galaxy_names[i][0], stage)) name = k_galaxy_names[i][1];
    const bool hub = !strcmp(stage, "AstroGalaxy") || !strcmp(stage, "MarioFaceShipGalaxy") || !strncmp(stage, "WorldMap", 8);
    if (!strncmp(stage, "WorldMap0", 9) && stage[9] >= '1' && stage[9] <= '7')  // (Galaxy 2's maps: World 1 to 6, S)
        snprintf(out, cap, "On the map of World %c", stage[9] == '7' ? 'S' : stage[9]);
    else if (hub || n < 1 || n > 9) snprintf(out, cap, "In %s", name);
    else snprintf(out, cap, "In %s, star %d", name, n);
    return true;
}
