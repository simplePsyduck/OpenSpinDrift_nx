/* main.c -- OpenSpinDrift Nintendo Switch wrapper entry point.
 *
 * Runs the game's own ARM64 Android library (libmain.so) natively: it is
 * loaded here, its SDL2/GLES2/libc imports are bound to the Switch build of
 * SDL2, mesa GLES2 and the shims, and its SDL_main entry point is called the
 * way SDLActivity's Java side would call it. No game code or data is included
 * in this wrapper; the .so and assets/ are provided by the user.
 *
 * MIT license; see LICENSE.
 */

#define SDL_MAIN_HANDLED

#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <switch.h>
#include <SDL2/SDL.h>

#include "config.h"
#include "paths.h"
#include "util.h"
#include "error.h"
#include "crash.h"
#include "so_util.h"
#include "imports.h"
#include "controls.h"
#include "hitch.h"

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

so_module game_mod;

/* libmain.so LOAD zone is ~11MB; keep generous headroom for the loader. */
#define SO_HEAP_RESERVE (64 * 1024 * 1024)

void __libnx_initheap(void) {
  void *addr;
  size_t size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  size_t so_reserve = SO_HEAP_RESERVE;
  if (so_reserve > size / 2)
    so_reserve = size / 2;

  extern char *fake_heap_start;
  extern char *fake_heap_end;
  size_t fake_heap_size = size - so_reserve;
  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (char *)addr + fake_heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base, 0x1000);
  heap_so_limit = (char *)addr + size - (char *)heap_so_base;
}

static void check_syscalls(void) {
  if (!envIsSyscallHinted(0x77)) fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78)) fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73)) fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (nx_own_process_handle() == INVALID_HANDLE) fatal_error("Own process handle is unavailable.");
}

static void check_data(void) {
  struct stat st;

  if (stat(SO_NAME, &st) < 0)
    fatal_error("Could not find\n%s\nin\n%s\n\n"
                "Copy the game's libmain.so next to the NRO.",
                SO_NAME, paths_base());

  if (stat("assets", &st) < 0 || !S_ISDIR(st.st_mode))
    fatal_error("Could not find the assets folder in\n%s\n\n"
                "Copy the game's assets folder next to the NRO.",
                paths_base());
}

static int (*e_SDL_main)(int argc, char **argv) = NULL;

/* The 2026-12-20 game has an Android in-game updater: it downloads an APK
 * over JNI and hands it to Android's package installer. Neither exists in
 * this wrapper, so the updater's only entry point (update_at_start) is
 * replaced with this no-op before the code is finalized. No startup check
 * screen, no fetch thread, and no JNI calls. */
static void nx_update_skip(int argc, char **argv) {
  (void)argc;
  (void)argv;
  debugPrintf("[boot] in-game update check skipped (not Android)\n");
}

/* --- Gamepad-only Input page and Switch button names ------------------------
 *
 * The game's Options -> INPUT page has a KEYBOARD column next to the GAMEPAD
 * column, and Left/Right picks the column. A Switch has no keyboard, so the
 * wrapper removes the keyboard side and gives the controller buttons the
 * Switch names (SELECT -> MINUS, START -> PLUS, LB -> L, RB -> R, LT -> ZL,
 * RT -> ZR):
 *
 *  - overlay_draw's PLT slot points at nx_overlay_draw_hook(). When the INPUT
 *    page table arrives, its gamepad strings move to the single value column
 *    the other settings pages use; the keyboard strings, both column headers
 *    and the two-column layout flag are cleared.
 *  - Two menu instructions are rewritten: Left/Right on a binding row always
 *    selects GAMEPAD, and A always starts a gamepad capture. The column
 *    selector is kept on GAMEPAD too.
 *  - The gamepad button name table gets the Switch names: entries 5 ("SELECT"),
 *    7 ("START"), 10 ("LB"), 11 ("RB"), 30 ("LT") and 31 ("RT") point at
 *    this wrapper's "MINUS", "PLUS", "L", "R", "ZL" and "ZR" strings.
 *
 * Every supported libmain.so is listed with the FNV-1a hash of the whole file,
 * the same three table layout offsets and the addresses of its patch sites.
 * The original instruction words are checked before anything is written. With
 * any other build the log says so and the page and names are left unchanged.
 */
typedef struct {
  u64 hash;          /* FNV-1a 64 of libmain.so */
  const char *version;
  u32 selector;      /* column selector: 0 = keyboard, 1 = gamepad */
  u32 col_patch;     /* "cset w8, eq" in the Left/Right handler */
  u32 cap_patch;     /* column load in the change handler */
  u32 cap_word;      /* original instruction word at cap_patch */
  u32 cap_mov;       /* "mov w8/w9/w1, #1" that replaces it */
  u32 names;         /* gamepad button name table */
  u16 col2;          /* second value column (gamepad) */
  u16 flag;          /* two-column layout flag */
  u16 hdr_kb;        /* KEYBOARD header pointer slot */
  u16 hdr_gp;        /* GAMEPAD header pointer slot */
  u16 col_w;         /* fixed column width */
} NxBuild;

#define NX_INPUT_COL_SELECT_WORD 0x1a9f17e8u /* cset w8, eq */
#define NX_INPUT_COUNT_OFF       0x08u       /* row count */
#define NX_INPUT_LABELS_OFF      0x10u       /* row label pointers */
#define NX_INPUT_COL1_OFF        0x110u      /* first value column */
#define NX_INPUT_MAX_ROWS        32u
#define NX_BTN_ENTRY_SIZE        0x18u
#define NX_BTN_SELECT_ID         5u
#define NX_BTN_START_ID          7u
#define NX_BTN_LSHOULDER_ID      10u
#define NX_BTN_RSHOULDER_ID      11u
#define NX_BTN_LTRIGGER_ID       30u
#define NX_BTN_RTRIGGER_ID       31u

/* Layout profiles: A = 11.20/11.22/11.26, B = 11.28/12.6/12.13, C = 12.20. */
static const NxBuild s_builds[] = {
  { 0xcca24fd60f18be68ULL, "2026.11.20", 0x43bc90, 0x0f1618, 0x0ec8f0, 0xb94c9129, 0x52800029, 0x3c6d60, 0x270, 0x268, 0x390, 0x398, 0x3a0 },
  { 0xbcc6109469a999f2ULL, "2026.11.22", 0x445590, 0x0f2734, 0x0ed5b0, 0xb9459129, 0x52800029, 0x3cc5c0, 0x270, 0x268, 0x390, 0x398, 0x3a0 },
  { 0x71379fa0c4792965ULL, "2026.11.26", 0x458f14, 0x0f8838, 0x0f8b54, 0xb94f1529, 0x52800029, 0x3df128, 0x270, 0x268, 0x390, 0x398, 0x3a0 },
  { 0x5875b0c82ff083aaULL, "2026.11.28", 0x46d13c, 0x0fc608, 0x0fcaa4, 0xb9413d29, 0x52800029, 0x3ebf98, 0x2f8, 0x2f0, 0x418, 0x420, 0x428 },
  { 0x854eb4d6da5efec9ULL, "2026.12.6",  0x4b9d48, 0x11becc, 0x11c3e4, 0xb94d4901, 0x52800021, 0x4191f0, 0x2f8, 0x2f0, 0x418, 0x420, 0x428 },
  { 0xfee75da4bb2ead0eULL, "2026.12.13", 0x4c6968, 0x1203cc, 0x1208ec, 0xb9496901, 0x52800021, 0x425ab0, 0x2f8, 0x2f0, 0x418, 0x420, 0x428 },
  { 0x336cdfdb165fd9c7ULL, "2026.12.20", 0x4d2058, 0x124140, 0x12465c, 0xb9405901, 0x52800021, 0x42eac8, 0x3f8, 0x3f0, 0x518, 0x520, 0x528 },
};

typedef void (*NxOverlayDrawFn)(void *table, uintptr_t a1, uintptr_t a2);

static const NxBuild *s_build;
static NxOverlayDrawFn s_overlay_draw;
static volatile u32 *s_input_column;   /* runtime address of the selector */
static uintptr_t s_libmain_lo, s_libmain_hi;
static int s_input_page_logged;

static char s_plus_name[] = "PLUS";
static char s_minus_name[] = "MINUS";
static char s_l_name[] = "L";
static char s_r_name[] = "R";
static char s_zl_name[] = "ZL";
static char s_zr_name[] = "ZR";

typedef struct {
  u32 id;           /* entry in the gamepad button name table */
  const char *from; /* the game's name in both display fields */
  char *to;         /* Switch name in this wrapper */
} NxBtnName;

static const NxBtnName s_btn_names[] = {
  { NX_BTN_SELECT_ID,     "SELECT", s_minus_name },
  { NX_BTN_START_ID,      "START",  s_plus_name  },
  { NX_BTN_LSHOULDER_ID,  "LB",     s_l_name     },
  { NX_BTN_RSHOULDER_ID,  "RB",     s_r_name     },
  { NX_BTN_LTRIGGER_ID,   "LT",     s_zl_name    },
  { NX_BTN_RTRIGGER_ID,   "RT",     s_zr_name    },
};

static int nx_in_libmain(const void *p) {
  return (uintptr_t)p >= s_libmain_lo && (uintptr_t)p < s_libmain_hi;
}

static int nx_owns_str(const void *p, const char *s) {
  return nx_in_libmain(p) && strcmp((const char *)p, s) == 0;
}

static u32 nx_u32_at(const u8 *p) {
  u32 v;
  memcpy(&v, p, sizeof v);
  return v;
}

static void *nx_ptr_at(const u8 *p) {
  void *v;
  memcpy(&v, p, sizeof v);
  return v;
}

static void nx_put_u32(u8 *p, u32 v) {
  memcpy(p, &v, sizeof v);
}

static void nx_put_ptr(u8 *p, void *v) {
  memcpy(p, &v, sizeof v);
}

static int nx_is_input_table(const u8 *t) {
  const NxBuild *b = s_build;
  const u32 rows = nx_u32_at(t + NX_INPUT_COUNT_OFF);
  if (rows == 0 || rows > NX_INPUT_MAX_ROWS)
    return 0;
  if (nx_u32_at(t + b->flag) != 1) /* two-column mode with headers */
    return 0;
  const void *h1 = nx_ptr_at(t + b->hdr_kb), *h2 = nx_ptr_at(t + b->hdr_gp);
  return (nx_owns_str(h1, "KEYBOARD") && nx_owns_str(h2, "GAMEPAD")) ||
         (nx_owns_str(h1, "GAMEPAD") && nx_owns_str(h2, "KEYBOARD"));
}

/* Turn the INPUT page table into a normal single-value-column table whose value
 * cells hold the gamepad strings. Rows that only have a first-column value (the
 * touch controls setting, its layout link and the reset row) are left alone. */
static void nx_fix_input_table(u8 *t) {
  const NxBuild *b = s_build;
  u32 rows = nx_u32_at(t + NX_INPUT_COUNT_OFF);
  if (rows > NX_INPUT_MAX_ROWS)
    rows = NX_INPUT_MAX_ROWS;
  u8 *labels = t + NX_INPUT_LABELS_OFF;
  u8 *col1 = t + NX_INPUT_COL1_OFF; /* value column (keyboard on this page) */
  u8 *col2 = t + b->col2;           /* second value column (gamepad) */
  int moved = 0;

  for (u32 i = 0; i < rows; i++) {
    void *pad = nx_ptr_at(col2 + i * 8);
    if (pad) {
      nx_put_ptr(col1 + i * 8, pad);
      moved++;
    }
    nx_put_ptr(col2 + i * 8, NULL);
  }

  nx_put_u32(t + b->col_w, 0);  /* no fixed column width */
  nx_put_ptr(t + b->hdr_kb, NULL); /* KEYBOARD header */
  nx_put_ptr(t + b->hdr_gp, NULL); /* GAMEPAD header */
  nx_put_u32(t + b->flag, 0);   /* single value column, no headers */

  if (!s_input_page_logged) {
    s_input_page_logged = 1;
    const char *l0 = nx_ptr_at(labels), *v0 = nx_ptr_at(col1);
    debugPrintf("[menu] INPUT page: keyboard column removed (%d gamepad rows)\n", moved);
    if (nx_in_libmain(l0) && nx_in_libmain(v0))
      debugPrintf("[menu]   row 0: %s = %s\n", l0, v0);
  }
}

static void nx_overlay_draw_hook(void *table, uintptr_t a1, uintptr_t a2) {
  if (s_input_column)
    *s_input_column = 1; /* Left/Right never return to the keyboard column */
  if (table && s_build && nx_is_input_table((const u8 *)table))
    nx_fix_input_table((u8 *)table);
  s_overlay_draw(table, a1, a2);
}

/* Give the controller buttons the Switch names: SELECT -> MINUS, START -> PLUS,
 * LB -> L, RB -> R, LT -> ZL, RT -> ZR. Both name pointers of each table entry
 * are replaced, after checking that the entry still holds the expected game
 * name; an entry that does not is left unchanged. Runs on the writable load
 * image before so_finalize(): the pointers in the table hold load_virtbase-based
 * addresses, which are translated back into the load image for the check. */
static const char *nx_image_str(uintptr_t virtbase, const u8 *load_base,
                                size_t load_size, const void *p) {
  const uintptr_t a = (uintptr_t)p;
  if (a < virtbase || a - virtbase >= load_size)
    return NULL;
  return (const char *)(load_base + (a - virtbase));
}

static void nx_patch_button_names(so_module *mod) {
  const NxBuild *b = s_build;
  const uintptr_t virt = (uintptr_t)mod->load_virtbase;
  const u8 *base = (const u8 *)mod->load_base;
  u8 *t = (u8 *)base + b->names;
  const u32 total = sizeof s_btn_names / sizeof s_btn_names[0];
  u32 done = 0;

  for (u32 i = 0; i < total; i++) {
    const NxBtnName *n = &s_btn_names[i];
    u8 *e = t + n->id * NX_BTN_ENTRY_SIZE;
    const char *d8 = nx_image_str(virt, base, mod->load_size, nx_ptr_at(e + 8));
    const char *d10 = nx_image_str(virt, base, mod->load_size, nx_ptr_at(e + 0x10));
    if (!d8 || strcmp(d8, n->from) != 0 || !d10 || strcmp(d10, n->from) != 0) {
      debugPrintf("[boot] input page: name entry %u is not \"%s\"; left unchanged\n",
                  (unsigned)n->id, n->from);
      continue;
    }
    nx_put_ptr(e + 8, n->to);
    nx_put_ptr(e + 0x10, n->to);
    done++;
  }

  if (done == total)
    debugPrintf("[boot] input page: button names SELECT -> MINUS, START -> PLUS, LB -> L, RB -> R, LT -> ZL, RT -> ZR\n");
  else
    debugPrintf("[boot] input page: button names changed: %u of %u\n", (unsigned)done, (unsigned)total);
}

/* FNV-1a 64 of a file, read in pieces. The loader rewrites the program
 * headers inside its in-memory copy (p_vaddr += ASLR base), so the hash must
 * come from the file itself. */
static int nx_hash_file(const char *path, u64 *out) {
  static u8 buf[16 * 1024];
  FILE *f = fopen(path, "rb");
  if (!f)
    return -1;
  u64 h = 0xcbf29ce484222325ULL;
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
    for (size_t i = 0; i < n; i++) {
      h ^= buf[i];
      h *= 0x100000001b3ULL;
    }
  }
  const int err = ferror(f);
  fclose(f);
  if (err)
    return -1;
  *out = h;
  return 0;
}

static void nx_input_page_patch(so_module *mod, const char *so_path) {
  const uintptr_t overlay = so_try_find_addr_rx(mod, "overlay_draw");
  if (!overlay || !mod->load_base) {
    debugPrintf("[boot] input page: overlay_draw missing; keyboard options and button names kept\n");
    return;
  }

  u64 hash = 0;
  if (nx_hash_file(so_path, &hash) != 0) {
    debugPrintf("[boot] input page: could not read %s; keyboard options and button names kept\n", so_path);
    return;
  }
  const NxBuild *b = NULL;
  for (size_t i = 0; i < sizeof s_builds / sizeof s_builds[0]; i++) {
    if (s_builds[i].hash == hash) {
      b = &s_builds[i];
      break;
    }
  }
  if (!b) {
    debugPrintf("[boot] input page: unknown libmain.so build (fnv1a %016llx); keyboard options and button names kept\n",
                (unsigned long long)hash);
    return;
  }

  u8 *base = (u8 *)mod->load_base;
  if (nx_u32_at(base + b->col_patch) != NX_INPUT_COL_SELECT_WORD ||
      nx_u32_at(base + b->cap_patch) != b->cap_word) {
    debugPrintf("[boot] input page: %s build but patch words differ; left unchanged\n", b->version);
    return;
  }

  if (so_override_plt(mod, "overlay_draw", (uintptr_t)&nx_overlay_draw_hook) != 0) {
    debugPrintf("[boot] input page: overlay_draw PLT slot not found; keyboard options and button names kept\n");
    return;
  }

  s_build = b;
  s_libmain_lo = (uintptr_t)mod->load_virtbase;
  s_libmain_hi = s_libmain_lo + mod->load_size;
  s_overlay_draw = (NxOverlayDrawFn)overlay;
  s_input_column = (volatile u32 *)(s_libmain_lo + b->selector);

  /* The load image is still writable here: patch the menu code and start with
   * the column selector already on GAMEPAD. */
  nx_put_u32(base + b->col_patch, 0x52800028u); /* mov w8, #1 */
  nx_put_u32(base + b->cap_patch, b->cap_mov);  /* mov w8/w9/w1, #1 */
  nx_put_u32(base + b->selector, 1);
  nx_patch_button_names(mod);
  debugPrintf("[boot] input page: keyboard options removed (gamepad only) [OpenSpinDrift %s]\n", b->version);
}

static Thread s_game_thread;
static volatile int s_game_running = 1;
static int s_game_exit_code = 0;

/* libmain.so quits from its own thread with platform_shutdown() + exit(0);
 * exit_fake() (libc_shim.c) lands here. Unwind out of exit() so this thread
 * returns from game_thread_fn() and ends normally: the loader unmaps this NRO
 * as soon as main() returns to it, so a thread parked inside our code would
 * wake up in unmapped memory a moment later and fault in the loader. */
static jmp_buf s_game_exit_jmp;
static volatile int s_game_exit_jmp_ready = 0;
static u64 s_game_thread_id = 0;

void NX_NORETURN nx_game_exit(int code) {
  s_game_exit_code = code;
  s_game_running = 0;

  u64 self = 0;
  if (s_game_exit_jmp_ready &&
      R_SUCCEEDED(svcGetThreadId(&self, CUR_THREAD_HANDLE)) &&
      self == s_game_thread_id)
    longjmp(s_game_exit_jmp, 1);

  /* exit() from one of the engine's other threads: park it and let main()
   * run the shutdown (rare; the engine's own quit path is on its main thread). */
  crash_trace("exit() from a non-game thread; parking it");
  for (;;)
    svcSleepThread(1000000000ULL);
}

static void game_thread_fn(void *arg) {
  (void)arg;
  tls_setup_guard(); /* engine reads its stack canary from tpidr_el0+0x28 */

  char arg0[] = "OpenSpinDrift_nx";
  char *argv[] = { arg0, NULL };

  svcGetThreadId(&s_game_thread_id, CUR_THREAD_HANDLE);
  if (setjmp(s_game_exit_jmp) == 0) {
    s_game_exit_jmp_ready = 1;
    e_SDL_main(1, argv);
    debugPrintf("[boot] the game returned from SDL_main\n");
  } else {
    debugPrintf("[boot] the game thread unwound from exit(%d)\n", s_game_exit_code);
  }
  s_game_running = 0;
}

int main(int argc, char **argv) {
  cpu_boost(1);

  paths_init(argc, argv);
  if (chdir(paths_base()) != 0)
    fatal_error("Could not open the NRO folder:\n%s", paths_base());

  util_open_log(LOG_NAME);
  hitch_init("hitch.log");
  crash_init(paths_base());
  debugPrintf("[boot] OpenSpinDrift_nx: data folder %s\n", paths_base());

  check_syscalls();
  debugPrintf("[boot] syscalls ok\n");
  timeInitialize(); /* newlib time()/localtime() used by the game */
  debugPrintf("[boot] time ok\n");
  check_data();
  debugPrintf("[boot] data ok\n");
  controls_init(paths_base());
  debugPrintf("[boot] controls ok\n");

  setenv("SDL_ACCELEROMETER_AS_JOYSTICK", "0", 1);
  SDL_SetMainReady();
  debugPrintf("[boot] SDL ready\n");

  char so_path[512];
  snprintf(so_path, sizeof(so_path), "%s/%s", paths_base(), SO_NAME);

  debugPrintf("[boot] loading %s\n", so_path);
  if (so_load(&game_mod, so_path, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load\n%s", so_path);

  resolve_imports(&game_mod);

  /* resolve the entry point before so_finalize() maps the code */
  e_SDL_main = (void *)so_try_find_addr_rx(&game_mod, "SDL_main");
  if (!e_SDL_main)
    fatal_error("%s does not export SDL_main.\n"
                "This is not the expected game library.", SO_NAME);

  /* Disable the game's Android updater (new in the 2026-12-20 release).
   * Patched in the writable load image before so_finalize() makes it RX. */
  {
    uintptr_t update_at_start = so_try_find_addr(&game_mod, "update_at_start");
    if (update_at_start) {
      hook_arm64(update_at_start, (uintptr_t)&nx_update_skip);
      debugPrintf("[boot] in-game update check disabled\n");
    } else {
      debugPrintf("[boot] this build has no in-game update check\n");
    }
  }

  /* Remove the keyboard column from Options -> INPUT (gamepad only). */
  nx_input_page_patch(&game_mod, so_path);

  so_finalize(&game_mod);
  so_flush_caches(&game_mod);
  crash_set_module("libmain.so", (uintptr_t)game_mod.load_virtbase);

  tls_setup_guard();
  so_execute_init_array(&game_mod);
  so_free_temp(&game_mod);

  debugPrintf("[boot] starting SDL_main\n");
  if (R_FAILED(threadCreate(&s_game_thread, game_thread_fn, NULL, NULL,
                            8 * 1024 * 1024, 0x2C, -2)))
    fatal_error("Could not create the game thread.");
#if PIN_THREADS
  nx_pin_thread(s_game_thread.handle, GAME_THREAD_CORE);
#endif
  threadStart(&s_game_thread);

  cpu_boost(0);

  u64 last_flush = armGetSystemTick();
  while (appletMainLoop() && s_game_running) {
    svcSleepThread(10 * 1000 * 1000);
    if (armTicksToNs(armGetSystemTick() - last_flush) >= 500000000ULL) {
      hitch_flush();
      util_flush_log();
      last_flush = armGetSystemTick();
    }
  }
  hitch_flush();

  debugPrintf("[boot] shutting down from the main thread (game exit code %d)\n",
              s_game_exit_code);

  /* The game thread must be gone before we hand the process back to the
   * loader: it unmaps this NRO's code and heap right after __nx_exit(). */
  if (s_game_exit_jmp_ready) {
    Result rc = waitSingleHandle(s_game_thread.handle, 1000000000ULL);
    if (R_SUCCEEDED(rc)) {
      threadClose(&s_game_thread);
      crash_trace("game thread ended");
    } else {
      crash_trace("game thread still running after 1s");
    }
  }

  /* The engine's job worker (platform job thread) has no quit path: it parks in
   * SDL_SemWait for the next job. Report what is still alive so a failed
   * hand-off can be told apart from a leftover thread. */
  {
    u64 tids[32];
    s32 num = 0;
    Result rc = svcGetThreadList(&num, tids, 32, CUR_PROCESS_HANDLE);
    if (R_SUCCEEDED(rc)) {
      char line[64];
      snprintf(line, sizeof line, "threads still in the process: %d", (int)num);
      crash_trace(line);
      for (s32 i = 0; i < num && i < 32; i++)
        crash_trace_hex("  thread ", tids[i]);
    } else {
      crash_trace("thread list unavailable");
    }
  }

  fsdevCommitDevice("sdmc");
  crash_trace("sdmc committed");
  crash_trace_hex("loader exit func 0x", (u64)envGetExitFuncPtr());
  crash_trace("calling __libnx_exit");
  crash_close();
  util_close_log();

  /* Hand the process back the way every NRO does. __libnx_exit() runs libnx's
   * __appExit() -- userAppExit(), fsdevUnmountAll(), fsExit(), timeExit(),
   * hidExit(), appletExit(), smExit() -- closing the sessions and handles this
   * NRO opened, then __nx_exit() returns to the loader's trampoline, which
   * unmaps us and starts the next NRO (hbmenu by default). */
  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
