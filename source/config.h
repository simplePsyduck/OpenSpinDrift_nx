/* config.h -- OpenSpinDrift_nx wrapper configuration.
 * MIT license; see LICENSE.
 */

#ifndef __CONFIG_H__
#define __CONFIG_H__

/* The game library the wrapper loads from its own folder. It is provided by
 * the user (extracted from their game files); nothing game-related ships here. */
#define SO_NAME    "libmain.so"
#define NRO_NAME   "OpenSpinDrift_nx.nro"

/* Fallback when the loader gives us no usable .nro path. */
#define DEFAULT_BASE "sdmc:/switch/OpenSpinDrift_nx"

#define LOG_NAME   "OpenSpinDrift_nx.log"
#define DEBUG_LOG  1


/* ---- performance / diagnostics ------------------------------------------ */

/* hitch.log: records every frame longer than FRAME_HITCH_NS and every slow
 * GL / file call (>= HITCH_MIN_NS), buffered in RAM and written by the main
 * thread twice a second, so it costs the game thread nothing. */
#define HITCH_LOG        1
#define HITCH_MIN_NS     4000000ULL    /* 4 ms  */
#define FRAME_HITCH_NS   22000000ULL   /* 22 ms (a 60fps frame is 16.7 ms) */

/* The engine's own log lines (__android_log_print) used to be flushed to the
 * SD card one at a time from the game thread. 1 = buffer them instead. */
#define QUIET_ENGINE_LOG 1

/* Pin threads to separate CPU cores (-2 "default core" puts the game, audio
 * and job threads all on the same one). Falls back safely if a core is not
 * available (e.g. applet mode). Set PIN_THREADS 0 to go back to the old way. */
#define PIN_THREADS      1
#define GAME_THREAD_CORE 2
#define AUDIO_THREAD_CORE 1
#define JOB_THREAD_CORE  0

/* Experiments (leave off unless hitch.log points at them). */
#define SKIP_GLFINISH        0   /* 1 = ignore the game's glFinish() calls   */
#define FORCE_SWAP_INTERVAL  1   /* 0/1/2 = override SDL_GL_SetSwapInterval; -1 = leave it to the game */

#endif
