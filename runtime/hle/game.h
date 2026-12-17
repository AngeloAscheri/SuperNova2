// The game being played (runtime/hle/game.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *id;        // its folder: extracted/<id>, save/<id>
    const char *name;
    uint64_t title;        // the console's program id
} GameInfo;

// A version of a game this port plays: where what the runtime uses is in its main (tools/patches.py MOVED has the code's)
typedef struct {
    const char *build_id;  // main's (its first 16 digits)
    int game;              // 0 Super Mario Galaxy, 1 Super Mario Galaxy 2
    const char *version;
    uint64_t system;                        // the game system's pointer
    uint64_t flg1, vle1, play, gala, sysc;  // the save chunks' class tables (galaxy.c)
    uint64_t pointer[2];                    // the controllers' update (pointer.c)
    uint64_t is_pointing;                   // StarPointerTarget::isPointing (yoshi_aim.c; Galaxy 2)
    uint64_t nerve[2];                      // the game scene's, the stage-clear demo's (galaxy.c, a test; Galaxy 2)
} GameBuild;

const GameInfo *game_info(void);
const GameBuild *game_build(void);  // the version being played (game_build_select)
const GameBuild *game_build_of(const char *main_path, bool *program);  // a main's version; NULL: none of them (*program: a program at all)
bool game_build_select(const char *exefs);  // the version in this exefs folder is the one played; false: not one of them
bool game_select(const char *id);  // "smg1" / "smg2" (before the boot); false: neither
int game_tilts(void);  // the stage has something steered by tilting the controller
// What's running: the scene ("Game" ...), the stage ("EggStarGalaxy", "FileSelect" ...) and the star chosen. False: not known yet
bool game_where(char scene[33], char stage[33], int *scenario);
