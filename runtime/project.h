// Which project this is. SuperNova1 plays Super Mario Galaxy, SuperNova2 Super Mario Galaxy 2: the same code in two repos
// (github.com/gminustwo/SuperNova1 and SuperNova2), this file and the docs apart. The Makefile reads these lines too.
#pragma once
#define PROJECT_NAME "SuperNova2"           // its name, shown to players
#define PROJECT_ID "supernova2"             // in file and folder names: the logs, ~/.local/share/<id>
#define PROJECT_EXE "nova2recomp"           // the program (nova2recomp.exe on Windows)
#define PROJECT_REPO "gminustwo/SuperNova2"  // its releases: the start screen's updates
#define PROJECT_GAME_ID "smg2"              // the game: smg1 (Super Mario Galaxy) or smg2 (Super Mario Galaxy 2)
#define PROJECT_GAME 1                      // the same as an index into the games' tables: 0 smg1, 1 smg2
#define PROJECT_GAME_NAME "Super Mario Galaxy 2"
#define PROJECT_GAME_VERSIONS "1.2.0, 1.3.1 or 1.4.0"  // the versions of it this port plays (runtime/hle/game.c k_builds)
