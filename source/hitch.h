/* hitch.h -- tiny frame-hitch profiler. MIT license; see LICENSE. */
#ifndef __HITCH_H__
#define __HITCH_H__

#include <switch.h>

void hitch_init(const char *name);
void hitch_note(const char *what, u64 ns);  /* any thread, lock-free */
void hitch_flush(void);                      /* main thread only */

static inline u64 hitch_now(void) { return armGetSystemTick(); }
static inline void hitch_end(const char *what, u64 t0, u64 min_ns) {
  u64 ns = armTicksToNs(armGetSystemTick() - t0);
  if (ns >= min_ns) hitch_note(what, ns);
}

#endif
