/* util.h -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>
#include <switch.h>

int debugPrintf(char *text, ...);

/* Same, but not flushed to the SD card per line (see QUIET_ENGINE_LOG). */
int debugPrintfQuiet(char *text, ...);

/* Flush the buffered log; called from the main thread's loop. */
void util_flush_log(void);

/* Pin a thread to one core if the process owns it (else the lowest core it
 * owns). Never fails hard. */
void nx_pin_thread(Handle thread, int core);

/* Opens the wrapper's log file next to the .nro (call after chdir). */
void util_open_log(const char *name);

/* Flushes the engine's streams and closes the wrapper's log and nxlink socket;
 * call before the process is handed back to the loader. */
void util_close_log(void);

void cpu_boost(int on);

/* The game's exit() (see libc_shim.c) lands here: it unwinds the game thread
 * out of exit() so the thread ends normally, and main() then runs libnx's
 * shutdown. Never returns. */
void NX_NORETURN nx_game_exit(int code);

/* the engine reads its stack-protector canary from tpidr_el0 + 0x28 (bionic). */
void tls_setup_guard(void);

int ret0(void);
int retm1(void);

/* Real handle to this process, for the process-memory syscalls. Prefers the
 * handle passed by the NRO loader; if the loader did not pass one (Ryujinx),
 * obtains it through an IPC session to self. Cached. INVALID_HANDLE on
 * failure. */
Handle nx_own_process_handle(void);

static inline void* armGetTlsRw(void) {
  void* ret;
  __asm__ ("mrs %x[data], s3_3_c13_c0_2" : [data] "=r" (ret));
  return ret;
}

static inline void armSetTlsRw(void *addr) {
  __asm__ ("msr s3_3_c13_c0_2, %0" : : "r"(addr));
}

static inline uint64_t umin(uint64_t a, uint64_t b) {
  return (a < b) ? a : b;
}

#endif
