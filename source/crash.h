/* crash.h -- crash / exit diagnostics. MIT license; see LICENSE. */

#ifndef __CRASH_H__
#define __CRASH_H__

#include <stdint.h>

/* Opens <base>/crash.log and enables the libnx user exception handler. */
void crash_init(const char *base);

/* Tells the exception handler where libmain.so was mapped. */
void crash_set_module(const char *name, uintptr_t base);

/* Append a line to <base>/exit_trace.txt, flushed through the raw FS service,
 * so the last shutdown step survives even if newlib or the game is wedged. */
void crash_trace(const char *msg);
void crash_trace_hex(const char *label, uint64_t value);

/* Closes crash.log and exit_trace.txt: the loader reuses this process, so the
 * file handles this NRO opened must not be left behind. */
void crash_close(void);

#endif
