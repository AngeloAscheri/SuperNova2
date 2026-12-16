// Runtime-internal declarations.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>

#include "cpu.h"
#include "platform.h"

// The log (stderr, unbuffered so nothing is lost on a crash): each LOG formatted first, then written in one go - the
// Windows CRT writes an unbuffered fprintf in pieces, ~0.4 ms a line (the 2-second stats line cost a frame 8 ms:
// a stutter every 2 s, plainest in the main menu).
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) rt_log(__VA_ARGS__)
#define FATAL(...) (fprintf(stderr, "FATAL: " __VA_ARGS__), rt_fatal_trace())

// ---- address space layout (guest addresses == host addresses)
// The guest lives in a 29 GB window claimed at startup (see main.c); guest addresses must fit in 39 bits. macOS
// reserves 0x2_0000_0000-0x70_0000_0000, so on a computer the window is at 0x70_0000_0000. Android: a phone with a
// 39-bit address space (512 GB) has its system libraries mapped down from 0x80_0000_0000 through all of that before
// the app starts, so there it is at 0x10_0000_0000. The game code is generated for the window it runs in
// (the Makefile's GUEST_WINDOW, which matches this; runtime/gamelib.c refuses a library made for another).
#ifndef GUEST_WINDOW
#ifdef __ANDROID__
#define GUEST_WINDOW 0x1000000000ull
#else
#define GUEST_WINDOW 0x7000000000ull
#endif
#endif
#define GUEST_LO     GUEST_WINDOW
#define GUEST_HI     (MAIN_BASE + MAIN_MAX)  // (29 GB)
// main sits above everything else: it has 3.1 GB of .bss (SMG2: 2.8 GB) - Hagi, Nintendo's Wii library inside it, keeps
// the Wii's memory and its own buffers there
#define MAIN_BASE    (HEAP_BASE + HEAP_MAX)
#define MAIN_MAX     0x0100000000ull
#define SDK_BASE     (GUEST_WINDOW + 0x6000000ull)
// The code modules, in Horizon's load (and symbol lookup) order. Not loaded: subsdk0 (nnMedia, the movie:: library:
// host code on FFmpeg, runtime/hle/movie.c), subsdk4 (NVIDIA's Vulkan driver: the host's Vulkan instead,
// runtime/vk), and what main imports nothing from - subsdk1 (glslc), subsdk2 (nnPcm), subsdk3 (opengl).
#define GAME_NMODULES 2
#define GAME_MODULES {{"main", MAIN_BASE}, {"sdk", SDK_BASE}}
#define HLE_BASE     (GUEST_WINDOW + 0x80000000ull)   // fake addresses for host-implemented functions
#define HLE_SIZE     0x0000100000ull
#define TLS_BASE     (GUEST_WINDOW + 0x90000000ull)
#define TLS_SIZE     0x0000100000ull
#define HLE_HEAP     (GUEST_WINDOW + 0x92000000ull)   // guest-visible memory owned by host code
#define HLE_HEAP_SIZE 0x000E000000ull
// The heap window. It holds SetHeapSize's heap (its first HEAP_REGION_SIZE) and, above that,
// the alias region: svcMapMemory targets and the SDK's virtual address memory (nn::os VammManager: address regions reserved there, their pages backed with MapPhysicalMemory - runtime/kernel.c),
// where the game's memory pools then are.
#define HEAP_BASE    (GUEST_WINDOW + 0x240000000ull)
#define HEAP_MAX     0x0400000000ull   // 16 GB
#define HEAP_REGION_SIZE 0x00D0000000ull  // 3.25 GB (SetHeapSize's most)
#define ALIAS_BASE   (HEAP_BASE + 0x100000000ull)
#define ALIAS_SIZE   (HEAP_MAX - 0x100000000ull)  // 12 GB

// ---- loader.c
typedef struct Module {
    const char *name;
    uint64_t base, size;
    uint64_t text_off, text_size, ro_off, ro_size, data_off, data_size;
    uint64_t dynamic, init, fini, init_array, init_array_sz, fini_array, fini_array_sz;
    uint64_t symtab, strtab, nsyms;
} Module;

extern Module g_modules[4];
extern int g_nmodules;
void loader_load(const char *exefs_dir);
uint64_t loader_find_symbol(const char *name);
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);

// ---- dispatch.c
typedef void (*HostFn)(Cpu *c);
void dispatch_init(void);
GuestFn dispatch_lookup(uint64_t addr);
uint64_t hle_register(const char *name, HostFn fn);  // returns fake guest address
HostFn hle_lookup_impl(const char *name);
void hle_override(uint64_t guest_addr, HostFn fn, const char *name);
void rt_fatal_trace(void) __attribute__((noreturn));
void crash_handler_install(void);  // per thread (alternate signal stack)

// ---- kernel.c
typedef struct KThread KThread;
void kernel_init(void);
KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio);
void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4);
Cpu *kernel_current_cpu(void);

// ---- ipc.c
typedef struct Service Service;
int ipc_handle_request(Cpu *c, uint32_t handle);
uint32_t ipc_connect_named_port(const char *name);

void ui_run(void);  // the window and its events, on the main thread; never returns
// Quitting while the game runs (its window closed, the menu's Quit, the game's own exit): never returns. Not exit(),
// whose teardown destroys the libraries' state - the Vulkan layers' too - while the game's threads still draw
// (runtime/vk/device.c).
__attribute__((noreturn)) void app_quit(void);

// ---- helpers
void guest_call(Cpu *c, uint64_t addr);   // call guest function at addr (saves/restores x30)
uint64_t guest_sym(const char *name);     // cached loader_find_symbol, fatal if missing
void *hle_alloc(uint64_t size);           // zeroed guest-visible memory (never freed)
extern const char *g_romfs_dir;
