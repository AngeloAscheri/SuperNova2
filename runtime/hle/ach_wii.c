// The Wii game's memory as the RetroAchievements sets' conditions read it (runtime/hle/ach_ra.c), answered from the
// Switch game. The sets were written for the Wii games: they walk pointer chains from a few fixed addresses down to
// the fields they test. The Switch games are the same games built anew for 64 bits, so the same objects exist with
// other layouts. Here each object such a chain reaches is a "kind" with its Wii fields, each answered from the Switch
// object's own (the offsets found in the decompilations' layouts and checked in the running game) or from what
// runtime/hle/galaxy.c knows. A pointer field answers a made-up address: a window for the object it points to, so
// the next step of the chain lands in it. Nothing is written; anything not mapped reads 0 and is logged once.
//
// Galaxy (RMGE01, Petari's names):
//   0x806A1228 GameSystem* -> +0x0C GameSequenceDirector (-> +0x00 GameDataTemporaryInGalaxy, +0x08 the save data
//   sequence -> +0x0C UserFile -> +0x00 GameDataHolder -> +0x08 GameDataPlayerStatus) and +0x24 the scene controller
//   (its SceneControlInfo: scene and stage names, scenario; +0xAC Scene -> +0x10 its objects, +0x08 its object lists
//   -> +0x08 the movement list -> +0x00 its categories (each actor's list) and +0x314 -> +0x04 MarioActor (a neighbor
//   in the heap the set's authors found), -> +0x230 Mario).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "ach_wii.h"
#include "galaxy.h"
#include "game.h"
#include "../achievements.h"

static bool in_guest(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI - 0x1000; }
static uint64_t rd64(uint64_t a) { return in_guest(a) ? *(const uint64_t *)(uintptr_t)a : 0; }  // (any alignment: x86-64)
static uint64_t ptr(uint64_t a) { const uint64_t p = rd64(a); return in_guest(p) ? p : 0; }

// ------------------------------------------------------------------ kinds and their fields
enum { T_PTR, T_U8, T_U16, T_U32, T_BYTES, T_FN, T_BYTES32 };  // (T_BYTES32: 32-bit values, each turned big-endian)
typedef struct Kind Kind;
typedef struct {
    uint32_t off;   // Wii
    uint8_t size;   // bytes on the Wii (T_BYTES: how many)
    uint8_t type;
    uint32_t sw;    // the Switch object's offset (T_PTR: where the pointer is)
    const Kind *to; // T_PTR: what it points to
    uint64_t (*fn)(uint64_t obj);  // T_FN: the value; T_PTR (if set): the object pointed to; from the Switch object
} Field;
struct Kind {
    const char *name;
    uint32_t span;              // how far the Wii fields go (its window's size)
    const Field *fields;
    int nfields;
    uint32_t wstride, sstride;  // an array: its fields repeat every wstride bytes on the Wii, sstride on the Switch
};
#define KIND(n, span, f) {n, span, f, (int)(sizeof f / sizeof *f), 0, 0}
#define ARRAY(n, span, f, ws, ss) {n, span, f, (int)(sizeof f / sizeof *f), ws, ss}
#define PTR(o, s, k) {o, 4, T_PTR, s, &k, NULL}
#define PTRF(o, fn, k) {o, 4, T_PTR, 0, &k, fn}
#define U8(o, s) {o, 1, T_U8, s, NULL, NULL}
#define U16(o, s) {o, 2, T_U16, s, NULL, NULL}
#define U32(o, s) {o, 4, T_U32, s, NULL, NULL}
#define BYTES(o, n, s) {o, n, T_BYTES, s, NULL, NULL}
#define WORDS(o, n, s) {o, n, T_BYTES32, s, NULL, NULL}
#define FN(o, n, f) {o, n, T_FN, 0, NULL, f}

// Bitfields: the Wii's compiler gave the first one the word's top bit, the Switch's its lowest - the same word reversed
static uint32_t rev32(uint32_t v) {
    v = (v >> 1 & 0x55555555u) | (v & 0x55555555u) << 1;
    v = (v >> 2 & 0x33333333u) | (v & 0x33333333u) << 2;
    v = (v >> 4 & 0x0F0F0F0Fu) | (v & 0x0F0F0F0Fu) << 4;
    v = (v >> 8 & 0x00FF00FFu) | (v & 0x00FF00FFu) << 8;
    return v >> 16 | v << 16;
}
static uint64_t bits10(uint64_t o) { return rev32(*(const uint32_t *)(uintptr_t)(o + 0x10)); }
static uint64_t bits14(uint64_t o) { return rev32(*(const uint32_t *)(uintptr_t)(o + 0x14)); }
static uint64_t bits18(uint64_t o) { return rev32(*(const uint32_t *)(uintptr_t)(o + 0x18)); }
static uint64_t bits1c(uint64_t o) { return rev32(*(const uint32_t *)(uintptr_t)(o + 0x1c)); }

// An actor's name: the Wii's NameObj points its name at a string that's always at the same place, in the program or in
// the object name table (StageData/ObjNameTable.arc, loaded at 0x91ED9140), and the sets compare that pointer. The
// Switch's names are the same words in UTF-8: these are the ones the sets look for, at their Wii addresses
static const struct { uint32_t wii; const char *name; } k_names1[] = {
    {0x8056aae4u, "カメックビーム用ジェット亀"}, {0x8056e118u, "陸ノコ用ジェット亀"}, {0x80588e00u, "ワンワン"},
    {0x805cd26bu, "１ＵＰキノコ(create)"}, {0x91edd56du, "新１ＵＰキノコ"}, {0x91eddc58u, "ボスベーゴマン"},
    {0x91eddc8bu, "ボスカメック"}, {0x91eddca4u, "ボスカメック2"}, {0x91edeb83u, "チコ集め"},
    {0x91edeceeu, "動くクリスタルケージ"}, {0x91edf628u, "砂漠UPスイッチ"}, {0x91edf7bfu, "ドドリュウ"},
    {0x91edf998u, "エレクトリックバズーカ"}, {0x91edfa60u, "クリボー全滅チェッカー"}, {0x91ee00e9u, "フリップパネル監視者"},
    {0x91ee01eeu, "フロターオタキングフローター"}, {0x91ee3624u, "クッパ大王（ＶＳ１）"}, {0x91ee3642u, "クッパ大王（ＶＳ２）"},
    {0x91ee3660u, "クッパ大王（ＶＳ３）"}, {0x91ee6a8cu, "オタキング"}, {0x91ee6cf0u, "ペタリ"}, {0x91ee7e28u, "逃げウサギ集め"},
    {0x91ee8dccu, "付着点[クモの巣]"}, {0x91eeba95u, "ウォーターバズーカ"}, {0x91eebafbu, "ウォーターバズーカ塔リフトＢ"},
};
static uint64_t name1(uint64_t obj) {  // (NameObj's mName: the Switch's +8)
    const uint64_t p = rd64(obj + 8);
    if (!in_guest(p)) return 0;
    const char *s = (const char *)(uintptr_t)p;
    for (size_t i = 0; i < sizeof k_names1 / sizeof *k_names1; i++)
        if (!strcmp(s, k_names1[i].name)) return k_names1[i].wii;
    uint32_t h = 2166136261u;  // (another name: an address of its own, never one of those)
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return 0x8E000000u | (h & 0xFFFFFu);
}

// ------------------------------------------------------------------ Galaxy
#define SYS1 (game_build()->system)
static uint64_t g1_sys(uint64_t p) { (void)p; return ptr(SYS1); }
static uint64_t f_mario(uint64_t p) { (void)p; return gx_mario(); }

extern const Kind k1_sys, k1_gsd, k1_temp, k1_seq, k1_user, k1_holder, k1_play, k1_ctl, k1_scene, k1_objs, k1_result, k1_lists,
    k1_moves, k1_cats, k1_elems, k1_actor, k1_mref, k1_mactor, k1_mario;
static const Field f1_abs[] = {PTRF(0x6a1228, g1_sys, k1_sys)};
static const Field f1_sys[] = {PTR(0x0C, 0x18, k1_gsd), PTR(0x24, 0x48, k1_ctl)};
static const Field f1_gsd[] = {PTR(0x00, 0x00, k1_temp), PTR(0x08, 0x10, k1_seq)};
// GameDataTemporaryInGalaxy: mStageClearStatus, mPowerStarId, mStarPieceNum, mLast1upStarPieceNum, mCoinNum
static const Field f1_temp[] = {U32(0x08, 0x0C), U16(0x0C, 0x10), U32(0x40, 0x44), U32(0x44, 0x48), U32(0x48, 0x4C)};
static const Field f1_seq[] = {PTR(0x0C, 0x18, k1_user)};
static const Field f1_user[] = {PTR(0x00, 0x00, k1_holder), U8(0x08, 0x10)};  // (mIsPlayerMario)
static const Field f1_holder[] = {PTR(0x08, 0x10, k1_play)};
// GameDataPlayerStatus: mPlayerLeft, mStockedStarPiece, mStoryProgress, mPlayerLeftSupply (seen in a file: 4 lives,
// 1220 Star Bits, 60)
static const Field f1_play[] = {U16(0x04, 0x08), U32(0x08, 0x0C), U8(0x0C, 0x10), U16(0x0E, 0x12)};
// SceneControlInfo (current): mScene[32], mStage[32], mScenarioNo; then the scene
static const Field f1_ctl[] = {BYTES(0x00, 32, 0x00), BYTES(0x20, 32, 0x20), U32(0x40, 0x40), PTR(0xAC, 0xc8, k1_scene)};
static const Field f1_scene[] = {PTR(0x08, 0x10, k1_lists), PTR(0x10, 0x20, k1_objs)};
// SceneObjHolder: its objects by number; 0x24 the ScenePlayingResult (mCoinNum, mPurpleCoinNum)
static const Field f1_objs[] = {PTR(0x24 * 4, 0x24 * 8, k1_result)};
static const Field f1_result[] = {U32(0x0C, 0x14), U32(0x10, 0x18)};
// The object lists: the movement list (NameObjCategoryList: its categories' array; on the Switch 0x28 bytes each, the
// count at +0x10, seen), and MarioActor through the heap neighbor the set walks
static const Field f1_lists[] = {PTR(0x08, 0x10, k1_moves)};
static const Field f1_moves[] = {PTR(0x00, 0x00, k1_cats), PTRF(0x314, f_mario, k1_mref)};
static const Field f1_cats[] = {PTR(0x00, 0x00, k1_elems), U32(0x08, 0x10)};
static const Field f1_elems[] = {PTR(0x00, 0x00, k1_actor)};
// A LiveActor: its name, mPosition ... mGravity, its flags (mIsDead ...; the Switch's +0x90, seen)
static const Field f1_actor[] = {FN(0x04, 4, name1), WORDS(0x0C, 0x3C, 0x14), BYTES(0x68, 9, 0x90)};
static const Field f1_mref[] = {PTRF(0x04, f_mario, k1_mactor)};
// MarioActor: LiveActor's (as above; Mario's last flag is set, seen), mMario (+0x3c0: the module pointing back at it),
// _37C (frames since he took control: +0x524, seen counting), mHealth, mPlayerMode
static const Field f1_mactor[] = {FN(0x04, 4, name1), WORDS(0x0C, 0x3C, 0x14), BYTES(0x68, 9, 0x90), PTR(0x230, 0x3c0, k1_mario),
                                  U32(0x37C, 0x524), U32(0x380, 0x528), U16(0x3D4, 0x57c)};
// Mario (the module; Switch: 0x10 bytes of MarioModule, then as the Wii's): mMovementStates and _10 (bitfields, seen:
// "jumping" is the Switch word's lowest bit while he's in the air), mPosition (+0x140, seen to be the actor's),
// mVelocity
static const Field f1_mario[] = {FN(0x08, 4, bits10), FN(0x0C, 4, bits14), FN(0x10, 4, bits18), FN(0x14, 4, bits1c), WORDS(0x130, 12, 0x140),
                                 WORDS(0x160, 12, 0x170)};
static const Kind k1_abs = KIND("Galaxy", 0, f1_abs);
const Kind k1_sys = KIND("GameSystem", 0x40, f1_sys);
const Kind k1_gsd = KIND("GameSequenceDirector", 0x10, f1_gsd);
const Kind k1_temp = KIND("GameDataTemporaryInGalaxy", 0x60, f1_temp);
const Kind k1_seq = KIND("SaveDataHandleSequence", 0x20, f1_seq);
const Kind k1_user = KIND("UserFile", 0x10, f1_user);
const Kind k1_holder = KIND("GameDataHolder", 0x40, f1_holder);
const Kind k1_play = KIND("GameDataPlayerStatus", 0x20, f1_play);
const Kind k1_ctl = KIND("GameSystemSceneController", 0xC0, f1_ctl);
const Kind k1_scene = KIND("Scene", 0x20, f1_scene);
const Kind k1_objs = KIND("SceneObjHolder", 0x200, f1_objs);
const Kind k1_result = KIND("ScenePlayingResult", 0x20, f1_result);
const Kind k1_lists = KIND("SceneNameObjListExecutor", 0x20, f1_lists);
const Kind k1_moves = KIND("NameObjCategoryList", 0x400, f1_moves);
const Kind k1_cats = ARRAY("its categories", 0x400, f1_cats, 0x14, 0x28);
const Kind k1_elems = ARRAY("a category's NameObjs", 0x400, f1_elems, 4, 8);
const Kind k1_actor = KIND("LiveActor", 0x400, f1_actor);
const Kind k1_mref = KIND("(MarioActor's neighbor)", 0x10, f1_mref);
const Kind k1_mactor = KIND("MarioActor", 0x1000, f1_mactor);
const Kind k1_mario = KIND("Mario", 0x1000, f1_mario);

// ------------------------------------------------------------------ Galaxy 2
// (SB4E01; found by reading the Wii game's memory as it ran in Dolphin, private/ra/dolmem.py and wiiobj.py: the
// objects at the set's addresses named by their vtables through Garigari's symbols, their fields by the Wii code's
// own accessors.) The set's fixed addresses are in Wii heap blocks that are always at the same place:
//   0x80A75CAC PlayResultInStageHolder (the stage being played; the Switch's gx_run_record, its fields 8 further on):
//     +0x48 the star collected (-1: none yet), +0x4C Star Bits, +0x54 coins, +0x5C purple coins, +0x64 the time
//     (frames; the best time's), +0x70 the lives lost there
//   0x80A755F8 PlayResultWorldMapHolder +0x14 and 0x80A770A7: the galaxy's number and world on the world map,
//     answered from the stage being played (the set's own rich presence: world * 256 + number)
//   0x80A74C50 -> ScenarioSelectLayout, +0x2C the star chosen: answered with the scenario being played
//   0x80A76730 -> (SaveDataHandleSequence +0xC) the user file: +0x1D70 GameDataPlayerStatus's lives, Star Bits,
//     coins (the Switch's PLAY chunk +0x10); +0x64 the galaxies' records, sorted by name, each 12-byte star entry's
//     flags at +8 (bit 0: collected)
//   0x807D0E1C (JAIStreamMgr) -> ... -> Mario's sound object -> his place -> MarioActor + 0x60C: his position just
//     before it (-0x48; Galaxy 2's LiveActor keeps it at +0x14 on the Wii, +0x1C on the Switch), health (+0xA4 =
//     MarioActor +0x6B0; the Switch's +0x890), power-up (+0xEC = +0x6F8: +0x8d8)
static const char *const k_records2[] = {  // (the user file's galaxy records, in the Wii's order)
    "AbekobeGalaxy", "AncientExcavationGalaxy", "BigGalaxy", "BigTree2Galaxy", "BigWaterFallGalaxy", "ChallengeGliderGalaxy",
    "ChaosGravityGalaxy", "CloudGardenGalaxy", "DigMineGalaxy", "DimensionBigCastleGalaxy", "FlowerHighlandGalaxy", "GhostConveyorGalaxy",
    "GoroRockGalaxy", "HomeCenterGalaxy", "HoneyBeeVillageGalaxy", "IslandFleetGalaxy", "JungleGliderGalaxy", "KachikochiLavaGalaxy",
    "KingOfKingsGalaxy", "KoopaJrLv2Galaxy", "LongForCastleGalaxy", "MadnessOnimasuGalaxy", "MagicGalaxy", "MarioOnMarioGalaxy",
    "MemoryRoadGalaxy", "MokumokuValleyGalaxy", "MysteryCandyGalaxy", "OmoteuLandGalaxy", "QuicksandGalaxy", "RedBlueExGalaxy",
    "SecretAthleticGalaxy", "StarCreekGalaxy", "SwitchMoveBlockGalaxy", "TamakoroPlanetGalaxy", "TamakoroSliderGalaxy",
    "TeresaLabyrinthGalaxy", "ThunderFleetGalaxy", "TimerSwitchingPlatformGalaxy", "TropicalResortGalaxy", "TwisterTowerGalaxy",
    "UnderGroundDangeonGalaxy", "VsKoopaGravityGalaxy", "VsKoopaJrLv1Galaxy", "VsKoopaJrLv3Galaxy", "VsKoopaLv1Galaxy", "VsKoopaLv3Galaxy",
    "WanwanFactoryGalaxy", "WhiteSnowGalaxy", "YosshiHomeGalaxy"};
static const struct { const char *name; uint16_t code; } k_code2[] = {  // (world * 256 + its number there)
    {"AbekobeGalaxy", 0x10d}, {"AncientExcavationGalaxy", 0x60c}, {"BigGalaxy", 0x402}, {"BigTree2Galaxy", 0x302}, {"BigWaterFallGalaxy", 0x205},
    {"ChallengeGliderGalaxy", 0x505}, {"ChaosGravityGalaxy", 0x508}, {"CloudGardenGalaxy", 0x307}, {"DigMineGalaxy", 0x106},
    {"FlowerHighlandGalaxy", 0x20a}, {"GhostConveyorGalaxy", 0x304}, {"GoroRockGalaxy", 0x204}, {"HomeCenterGalaxy", 0x201},
    {"HoneyBeeVillageGalaxy", 0x407}, {"IslandFleetGalaxy", 0x101}, {"JungleGliderGalaxy", 0x208}, {"KachikochiLavaGalaxy", 0x50a},
    {"KingOfKingsGalaxy", 0x709}, {"KoopaJrLv2Galaxy", 0x30f}, {"LongForCastleGalaxy", 0x60e}, {"MadnessOnimasuGalaxy", 0x707},
    {"MagicGalaxy", 0x604}, {"MarioOnMarioGalaxy", 0x701}, {"MemoryRoadGalaxy", 0x608}, {"MokumokuValleyGalaxy", 0x10a},
    {"MysteryCandyGalaxy", 0x40a}, {"OmoteuLandGalaxy", 0x403}, {"QuicksandGalaxy", 0x504}, {"RedBlueExGalaxy", 0x108},
    {"SecretAthleticGalaxy", 0x705}, {"StarCreekGalaxy", 0x209}, {"SwitchMoveBlockGalaxy", 0x70c}, {"TamakoroPlanetGalaxy", 0x30b},
    {"TamakoroSliderGalaxy", 0x703}, {"TeresaLabyrinthGalaxy", 0x503}, {"ThunderFleetGalaxy", 0x501}, {"TimerSwitchingPlatformGalaxy", 0x306},
    {"TropicalResortGalaxy", 0x408}, {"TwisterTowerGalaxy", 0x601}, {"UnderGroundDangeonGalaxy", 0x609}, {"VsKoopaGravityGalaxy", 0x40d},
    {"VsKoopaJrLv1Galaxy", 0x10e}, {"VsKoopaJrLv3Galaxy", 0x50c}, {"VsKoopaLv1Galaxy", 0x20e}, {"VsKoopaLv3Galaxy", 0x606},
    {"WanwanFactoryGalaxy", 0x40b}, {"WhiteSnowGalaxy", 0x309}, {"YosshiHomeGalaxy", 0x102}, {"DimensionBigCastleGalaxy", 0x70d}};
static int where2(int *scenario) {  // the galaxy's code (0: none)
    char scene[33], stage[33];
    int n = 0;
    if (!game_where(scene, stage, &n)) return 0;
    if (scenario) *scenario = n;
    for (size_t i = 0; i < sizeof k_code2 / sizeof *k_code2; i++)
        if (!strcmp(stage, k_code2[i].name)) return k_code2[i].code;
    return 0;
}
static uint32_t rr32(uint32_t off) { const uint64_t t = gx_run_record(); return t ? *(const uint32_t *)(uintptr_t)(t + off) : 0; }
static uint64_t v2_id(uint64_t o) { (void)o; return 0x53423445; }  // ("SB4E": the region's letter, which the set checks)
static uint64_t v2_star(uint64_t o) { (void)o; return gx_run_record() ? rr32(0x50) : 0xFFFFFFFFu; }
static uint64_t v2_bits(uint64_t o) { (void)o; return rr32(0x54); }
static uint64_t v2_coins(uint64_t o) { (void)o; return rr32(0x5C); }
static uint64_t v2_purple(uint64_t o) { (void)o; return rr32(0x64); }
static uint64_t v2_time(uint64_t o) { (void)o; return rr32(0x6C); }
static uint64_t v2_misses(uint64_t o) { (void)o; return rr32(0x80); }
static uint64_t v2_galaxy_no(uint64_t o) { (void)o; return (uint32_t)(where2(NULL) & 0xFF); }
static uint64_t v2_world(uint64_t o) { (void)o; return (uint32_t)(where2(NULL) >> 8); }
static uint64_t v2_scenario(uint64_t o) { (void)o; int n = 0; where2(&n); return (uint32_t)n; }
static uint64_t v2_lives(uint64_t o) { (void)o; return (uint32_t)gx_play_u16(0x10); }
static uint64_t v2_pbits(uint64_t o) { (void)o; return (uint32_t)gx_play_u16(0x12); }
static uint64_t v2_pcoins(uint64_t o) { (void)o; return (uint32_t)gx_play_u16(0x14); }
static uint64_t f_one(uint64_t p) { (void)p; return 1; }  // (an object that's always there: its fields are answered by functions)
static uint64_t f_records(uint64_t p) { (void)p; return 0x1000; }  // (the records: 0x1000 + the Wii's index)
static uint64_t f_self2(uint64_t p) { return p; }
static uint64_t rec_star(uint64_t o, int star) {
    const uint64_t i = o - 0x1000;
    return i < sizeof k_records2 / sizeof *k_records2 ? (uint32_t)(gx_star_flags(k_records2[i], star) & 0xFF) : 0;
}
static uint64_t rec_star1(uint64_t o) { return rec_star(o, 1); }
static uint64_t rec_star2(uint64_t o) { return rec_star(o, 2); }
static uint64_t rec_star3(uint64_t o) { return rec_star(o, 3); }
static uint64_t f_mario_on(uint64_t p) { (void)p; return gx_mario() ? 1 : 0; }
// StarPointerOnOffController (the Wii's GameSystem +0xC -> +0xC; the Switch's +0x18 -> +0x18: its class table, 18
// pointers, then a request count per pointer mode, the Wii's +0x4C being the Switch's +0x98). The set reads mode 11's,
// which is on while the game holds the pointer off for a scene (a boss's start)
static uint64_t v2_pointer_mode11(uint64_t o) {
    (void)o;
    const uint64_t sys = ptr(game_build()->system), spc = sys ? ptr(ptr(sys + 0x18) + 0x18) : 0;
    return spc ? *(const uint32_t *)(uintptr_t)(spc + 0x98 + 11 * 4) : 0;
}
// Mario's action flags, seen in the Switch's MarioActor as the buttons were pressed: +0x1729 rises with every spin
// and nothing else (19 of 19, jumps and ground pounds among them), +0x4385 bit 3 with every ground pound (bit 3 of a
// byte being the Wii's bit 4 with the bitfields' order turned round) - the set counts how often each rises
static uint64_t v2_spin(uint64_t m) { return *(const uint8_t *)(uintptr_t)(m + 0x1729) & 1; }
static uint64_t v2_ground_pound(uint64_t m) { return *(const uint8_t *)(uintptr_t)(m + 0x4385) & 0x08 ? 0x10 : 0; }
static uint64_t f_mario2(uint64_t p) { (void)p; return gx_mario(); }

extern const Kind k2_scensel, k2_user, k2_records, k2_record, k2_sd1, k2_sd2, k2_sd3, k2_sd4, k2_sd5, k2_mario;
static const Field f2_abs[] = {FN(0x00, 4, v2_id), PTRF(0x7d0e1c, f_mario_on, k2_sd1), FN(0xa755f8, 4, v2_galaxy_no), PTRF(0xa74c50, f_one, k2_scensel),
                               FN(0xa75cf4, 4, v2_star), FN(0xa75cf8, 4, v2_bits), FN(0xa75d00, 4, v2_coins), FN(0xa75d08, 4, v2_purple),
                               FN(0xa75d10, 4, v2_time), FN(0xa75d1c, 4, v2_misses), PTRF(0xa76730, f_one, k2_user), FN(0xa770a7, 1, v2_world),
                               FN(0xa777ac, 4, v2_pointer_mode11)};
static const Field f2_scensel[] = {FN(0x2c, 4, v2_scenario)};
static const Field f2_user[] = {PTRF(0x64, f_records, k2_records), FN(0x1d70, 2, v2_lives), FN(0x1d72, 2, v2_pbits), FN(0x1d74, 2, v2_pcoins)};
static const Field f2_records[] = {PTRF(0x00, f_self2, k2_record)};
static const Field f2_record[] = {FN(0x38, 1, rec_star1), FN(0x44, 1, rec_star2), FN(0x50, 1, rec_star3)};
static const Field f2_sd1[] = {PTRF(0x1c0, f_mario_on, k2_sd2)};
static const Field f2_sd2[] = {PTRF(0x1c, f_mario_on, k2_sd3)};
static const Field f2_sd3[] = {PTRF(0x14, f_mario_on, k2_sd4)};
static const Field f2_sd4[] = {PTRF(0x4c, f_mario_on, k2_sd5)};
static const Field f2_sd5[] = {PTRF(0x20, f_mario2, k2_mario)};
static const Field f2_mario[] = {WORDS(0xffffffb8u, 12, 0x1c), U32(0xa4, 0x890), U16(0xec, 0x8d8), FN(0xf8, 1, v2_spin), FN(0x3dd0, 1, v2_ground_pound)};
static const Kind k2_abs = KIND("Galaxy 2", 0, f2_abs);
const Kind k2_scensel = KIND("ScenarioSelectLayout", 0x40, f2_scensel);
const Kind k2_user = KIND("(the user file)", 0x1e00, f2_user);
const Kind k2_records = ARRAY("its galaxies' records", 0x100, f2_records, 4, 1);
const Kind k2_record = KIND("a galaxy's record", 0x60, f2_record);
const Kind k2_sd1 = KIND("JAIStreamMgr", 0x200, f2_sd1);
const Kind k2_sd2 = KIND("(the stream manager's)", 0x20, f2_sd2);
const Kind k2_sd3 = KIND("(Mario's sound object)", 0x20, f2_sd3);
const Kind k2_sd4 = KIND("(MarioActor's place)", 0x60, f2_sd4);
const Kind k2_sd5 = KIND("(MarioActor +0x60)", 0x30, f2_sd5);
const Kind k2_mario = KIND("MarioActor (+0x60C)", 0x3e00, f2_mario);

// ------------------------------------------------------------------ the made-up addresses
// The fixed addresses (each game's root kind) live below FAKE; each object reached through a pointer gets a window
// from FAKE up, the same one for the same path while the game runs (rcheevos keeps a read's last values by address).
#define FAKE 0x00B00000u
#define FAKE_END 0x01000000u
#define NEG 0x100u  // (a window starts this far below its object: some sets read just before a pointer)
typedef struct {
    const Kind *kind;
    int parent;       // the node it was reached from (-1: the root)
    uint32_t off;     // the field there (its Wii offset in the parent)
    const Field *via; // that field
    uint32_t sw_add;  // and where in the parent's Switch object (an array's element)
    uint32_t base;    // its address (the window: base - NEG .. base + span)
    uint64_t sw;      // the Switch object this frame (0: none)
    uint32_t seen;    // the frame sw is from
} Node;
static Node nodes[1024];
static int nnodes;
static uint32_t next_free = FAKE + NEG, frame_no = 1;
static int unmapped;

static const Kind *root_kind(void) { return ach_game_now() == 0 ? &k1_abs : &k2_abs; }
void ach_wii_frame(void) { frame_no++; }
int ach_wii_unmapped(void) { return unmapped; }

static uint64_t node_sw(int n) {
    Node *d = &nodes[n];
    if (d->seen != frame_no) {
        const uint64_t parent = d->parent < 0 ? 0 : node_sw(d->parent);
        if (d->via->fn) d->sw = d->parent < 0 || parent ? d->via->fn(parent + d->sw_add) : 0;
        else d->sw = parent ? ptr(parent + d->via->sw + d->sw_add) : 0;
        d->seen = frame_no;
    }
    return d->sw;
}
static int child(int parent, uint32_t off, const Field *via, uint32_t sw_add) {
    for (int i = 0; i < nnodes; i++)
        if (nodes[i].parent == parent && nodes[i].off == off && nodes[i].via == via) return i;
    const Kind *k = via->to;
    const uint32_t size = (k->span + NEG + 0xFF) & ~0xFFu;
    if (nnodes == (int)(sizeof nodes / sizeof *nodes) || next_free + size > FAKE_END) return -1;
    nodes[nnodes] = (Node){k, parent, off, via, sw_add, next_free, 0, 0};
    next_free += size;
    return nnodes++;
}
static void miss(const Kind *k, uint32_t off) {
    static struct { const Kind *k; uint32_t off; } seen[256];
    static int n;
    for (int i = 0; i < n; i++) if (seen[i].k == k && seen[i].off == off) return;
    if (n < 256) seen[n].k = k, seen[n].off = off, n++;
    unmapped++;
    LOG("[achievement] the set reads %s +%#x: not mapped (read as 0)\n", k->name, off);
}
static void put_be(uint8_t *out, uint32_t v, int size) {
    for (int i = 0; i < size; i++) out[i] = (uint8_t)(v >> (8 * (size - 1 - i)));
}
// One byte of a node's Wii memory
static uint8_t byte_at(int n, uint32_t off) {
    const Kind *k = n < 0 ? root_kind() : nodes[n].kind;
    if (!k) return 0;
    uint32_t sub = off, add = 0;  // (an array: the field within the element, the element's place on the Switch)
    if (k->wstride) sub = off % k->wstride, add = off / k->wstride * k->sstride;
    for (int i = 0; i < k->nfields; i++) {
        const Field *f = &k->fields[i];
        if (sub < f->off || sub >= f->off + f->size) continue;
        const uint64_t obj = n < 0 ? 0 : node_sw(n);
        uint8_t v[64] = {0};
        if (f->type == T_PTR) {
            const int c = child(n, off - (sub - f->off), f, add);
            if (c >= 0 && node_sw(c)) put_be(v, 0x80000000u | nodes[c].base, 4);
        } else if (obj && f->type == T_BYTES) {
            memcpy(v, (const void *)(uintptr_t)(obj + add + f->sw), f->size);
        } else if (obj && f->type == T_BYTES32) {
            for (uint32_t j = 0; j + 4 <= f->size; j += 4) put_be(v + j, *(const uint32_t *)(uintptr_t)(obj + add + f->sw + j), 4);
        } else if (obj || (n < 0 && f->type == T_FN)) {  // (the root's own fields: functions)
            uint32_t x = 0;
            switch (f->type) {
            case T_U8: x = *(const uint8_t *)(uintptr_t)(obj + add + f->sw); break;
            case T_U16: x = *(const uint16_t *)(uintptr_t)(obj + add + f->sw); break;
            case T_U32: x = *(const uint32_t *)(uintptr_t)(obj + add + f->sw); break;
            case T_FN: x = (uint32_t)f->fn(obj + add); break;
            }
            put_be(v, x, f->size);
        }
        return v[sub - f->off];
    }
    for (int i = 0; i < k->nfields; i++)  // (a 24-bit read one byte into a pointer: rcheevos reads 4 bytes, uses 3)
        if (k->fields[i].type == T_PTR && sub == k->fields[i].off + 4) return 0;
    miss(k, sub);
    return 0;
}
uint32_t ach_wii_read(uint32_t address, uint8_t *buffer, uint32_t num_bytes, void *ud) {
    (void)ud;
    for (uint32_t i = 0; i < num_bytes; i++) {
        buffer[i] = 0;
        const uint32_t a = address + i;
        int n = -1;
        uint32_t off = a;
        if (a >= FAKE) {
            n = -2;
            for (int k = 0; k < nnodes; k++)
                if (a + NEG >= nodes[k].base && a < nodes[k].base + nodes[k].kind->span) { n = k, off = a - nodes[k].base; break; }
            if (n == -2) continue;  // (no window there: 0)
        } else if (a < 0x10000 && (a >= 8 || ach_game_now() == 0)) {
            continue;  // (the Wii's low memory: where a chain through a null pointer lands, as before Mario's there; its
                       // first bytes are the game's id, which Galaxy 2's set reads for the region: answered)
        }
        buffer[i] = byte_at(n, off);
    }
    return num_bytes;
}
