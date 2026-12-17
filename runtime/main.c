// The entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include <SDL3/SDL_main.h>  // (main is SDL_main: SDL's Java activity calls it in libmain.so)
#endif
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "gamelib.h"
#include "project.h"
#include "paths.h"
#include "launcher_cli.h"
#include "log.h"
#include <signal.h>
#include "settings.h"
#include "hle.h"
#include "hle/game.h"
#include "kernel.h"

const char *g_romfs_dir;

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

// Every module but main, last loaded first (the SDK before any subsdk linking against it)
static void rtld_init_sdk(Cpu *c) {
    for (int i = g_nmodules - 1; i > 0; i--) module_init(c, &g_modules[i]);
}
static void rtld_init_main(Cpu *c) { module_init(c, &g_modules[0]); }
static void rtld_fini(Cpu *c) { (void)c; }  // after nnMain returns: the process ends (finalizers not run)

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
// Android: the app's process is forked from the zygote with its libraries already mapped, and can't re-exec - the
// range is claimed as this library loads, and a collision is reported by main (what holds the range: the log).
static bool g_guest_reserved __attribute__((unused));  // (read on Android only)
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    if (plat_reserve_guest(GUEST_LO, GUEST_HI)) { g_guest_reserved = true; return; }
#ifdef __ANDROID__
    return;
#endif
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    LOG("[boot] the game code\n");
    if (!game_build_select(exefs)) FATAL("%s: not a version of " PROJECT_GAME_NAME " this port plays (" PROJECT_GAME_VERSIONS ")\n", exefs);
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    { extern void settings_load(void); settings_load(); }
    kernel_init();
    dispatch_init();
    { extern void game_hooks_init(void); game_hooks_init(); }

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
            g_system_resource_size = *(uint32_t *)(meta + 0x14);  // (runtime/kernel.c: GetInfo 16)
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x, system resource size 0x%llx\n", prio, stack_size,
        (unsigned long long)g_system_resource_size);

    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) FATAL("nn::init::Start not found\n");
    // SDK 12 nn::init::Start(thread_handle, args_region, init_sdk, init_main, fini): the SDK modules' constructors
    // run after nnosInitialize, main's just before nnMain, fini after nnMain returns
    uint64_t init_sdk = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t init_main = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t fini = hle_register("<rtld_fini>", rtld_fini);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_sdk, init_main, fini);
}

void rt_log(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n < (int)sizeof buf) { fwrite(buf, 1, (size_t)n, stderr); return; }
    char *big = malloc((size_t)n + 1);  // (rare: a long line)
    if (!big) return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    fwrite(big, 1, (size_t)n, stderr);
    free(big);
}

int main(int argc, char **argv) {
    AppLaunchOptions options;
    int parsed = app_cli_parse(argc, argv, &options);
    if (parsed) return parsed;
    if (options.help) { app_cli_help(); return 0; }
    prime_headless = options.prepare;
    if (options.data_root[0]) {
#ifdef _WIN32
        _putenv_s("LARECOMP_DATA_ROOT", options.data_root);
#else
        setenv("LARECOMP_DATA_ROOT", options.data_root, 1);
#endif
    }
#ifndef _WIN32
    if (prime_headless) signal(SIGPIPE, SIG_IGN);
#endif
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    // The game: this project's (runtime/project.h; LARECOMP_GAME=smg1 | smg2 in tests); its files are extracted/<id> in the
    // data root
    if (!game_select(getenv("LARECOMP_GAME") ? getenv("LARECOMP_GAME") : PROJECT_GAME_ID)) FATAL("LARECOMP_GAME: smg1 or smg2\n");
    if (options.title[0] && strcmp(options.title, PROJECT_GAME_ID))
        FATAL(PROJECT_NAME " plays " PROJECT_GAME_NAME ": --play or --play=" PROJECT_GAME_ID ", not --play=%s\n", options.title);
    char game_root[64];
    snprintf(game_root, sizeof game_root, "extracted/%s", game_info()->id);
    const char *root = game_root;
    bool skip_launcher = getenv("LARECOMP_NO_LAUNCHER") || getenv("LARECOMP_INPUT");  // tests boot straight in
    if (options.root[0]) root = options.root;
    skip_launcher |= options.play;
    if (getenv("LARECOMP_START_SCREEN")) skip_launcher = false;  // (the menu's "Back to the start screen": runtime/ui/menu.mm)
    extern const char *rt_version(void);  // runtime/ui/launcher.mm
#if defined(_WIN32)
    const char *os = "Windows";
#elif defined(__APPLE__)
    const char *os = "macOS";
#elif defined(__ANDROID__)
    const char *os = "Android";
#else
    const char *os = "Linux";
#endif
#if defined(__aarch64__)
    const char *arch = "arm64";
#else
    const char *arch = "x86-64";
#endif
    LOG("[version] " PROJECT_NAME " %s (%s, %s)\n", rt_version(), os, arch);  // (bug reports: tools/log_triage.py)
#ifdef __ANDROID__
    if (!g_guest_reserved) {  // (no re-exec here: what took the range, then out)
        FILE *m = fopen("/proc/self/maps", "r");
        char line[512];
        while (m && fgets(line, sizeof line, m)) {
            unsigned long long a = 0, b = 0;
            if (sscanf(line, "%llx-%llx", &a, &b) == 2 && a < GUEST_HI && b > GUEST_LO) LOG("[guest] taken: %s", line);
        }
        if (m) fclose(m);
        FATAL("guest address range %llx-%llx is not free in this process\n", GUEST_LO, GUEST_HI);
    }
    LOG("[guest] window %llx-%llx\n", GUEST_LO, GUEST_HI);
    skip_launcher = true;  // (for now: the start screen's setup builds the game code, which a phone can't)
#endif
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    if (!options.prepare)  // (the session log's start: runtime/log.c)
        log_start_lines(skip_launcher ? "straight into the game (--play: no start screen)" : "at the start screen");
    if (options.prepare) {
        if (!freopen(PROJECT_ID "-setup.log", "w", stderr)) return 1;
        setvbuf(stderr, NULL, _IONBF, 0);
        int r = prime_prepare(options.game);
        if (r == 0 && !app_cli_mark_done(options.done, true, rt_version())) {
            fprintf(stderr, "[setup] can't write %s (--done)\n", options.done);
            return 1;
        }
        return r;
    }
    if (options.play && !prime_game_ready(root)) {
        skip_launcher = false;
        app_cli_mark_done(options.done, false, NULL);  // (RecompLauncher sets the game up again next time)
    }
    {   // (known from here: the start screen reads game files too)
        char romfs[1024];
        snprintf(romfs, sizeof romfs, "%s/romfs", root);
        g_romfs_dir = strdup(romfs);
    }
    if (!skip_launcher) {  // the start screen (runtime/ui/launcher.mm): choosing the game, its setup, settings
        extern void launcher_run(const char *root);
        launcher_run(root);
        if (!options.root[0]) snprintf(game_root, sizeof game_root, "extracted/%s", game_info()->id);  // (the one chosen there)
        char romfs[1024];
        snprintf(romfs, sizeof romfs, "%s/romfs", root);
        g_romfs_dir = strdup(romfs);
        LOG("[boot] the start screen is closed: the game\n");
    }
    boot(root);
    ui_run();  // (the window and input, on the main thread)
    return 0;
}
