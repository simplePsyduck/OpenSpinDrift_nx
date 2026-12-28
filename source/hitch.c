/* hitch.c -- tiny frame-hitch profiler. MIT license; see LICENSE.
 *
 * Game-side threads only drop a record into a RAM ring (no I/O, no locks);
 * the main thread writes it to hitch.log. `what` must be a string literal. */

#include <stdio.h>
#include <switch.h>

#include "hitch.h"
#include "config.h"

#define HITCH_RING 1024 /* power of two */

typedef struct { u64 t_ns; u64 dur_ns; const char *what; } HitchEntry;

static HitchEntry s_ring[HITCH_RING];
static u32 s_head = 0; /* advanced by any thread */
static u32 s_tail = 0; /* main thread only */
static FILE *s_f = NULL;

void hitch_init(const char *name) {
#if HITCH_LOG
  s_f = fopen(name, "w");
  if (s_f) {
    fprintf(s_f, "# t_ms  duration_us  what\n");
    fflush(s_f);
  }
#else
  (void)name;
#endif
}

void hitch_note(const char *what, u64 ns) {
  if (!s_f) return;
  u32 i = __atomic_fetch_add(&s_head, 1, __ATOMIC_RELAXED);
  HitchEntry *e = &s_ring[i & (HITCH_RING - 1)];
  e->t_ns = armTicksToNs(armGetSystemTick());
  e->dur_ns = ns;
  e->what = what;
}

void hitch_flush(void) {
  if (!s_f) return;
  u32 head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
  if (head == s_tail) return;
  if (head - s_tail > HITCH_RING) s_tail = head - HITCH_RING;
  while (s_tail != head) {
    const HitchEntry *e = &s_ring[s_tail & (HITCH_RING - 1)];
    fprintf(s_f, "%8llu %9llu %s\n",
            (unsigned long long)(e->t_ns / 1000000ULL),
            (unsigned long long)(e->dur_ns / 1000ULL),
            e->what ? e->what : "?");
    s_tail++;
  }
  fflush(s_f);
}
