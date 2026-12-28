/* util.c -- misc utility functions
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#include "util.h"
#include "config.h"

#if DEBUG_LOG

static int s_nxlinkSock = -1;
static FILE *s_log = NULL;

static void initNxLink(void) {
  if (R_FAILED(socketInitializeDefault()))
    return;
  s_nxlinkSock = nxlinkStdio();
  if (s_nxlinkSock < 0)
    socketExit();
}

static void deinitNxLink(void) {
  if (s_nxlinkSock >= 0) {
    close(s_nxlinkSock);
    socketExit();
    s_nxlinkSock = -1;
  }
}

void userAppInit(void) {
  initNxLink();
}

void userAppExit(void) {
  if (s_log) { fclose(s_log); s_log = NULL; }
  deinitNxLink();
}

void util_close_log(void) {
  fflush(NULL); /* the engine's own log, if it left anything buffered */
  userAppExit();
}

void util_open_log(const char *name) {
  if (!s_log)
    s_log = fopen(name, "w");
}

#endif

int debugPrintf(char *text, ...) {
#if DEBUG_LOG
  va_list list;

  if (s_log) {
    va_start(list, text);
    vfprintf(s_log, text, list);
    va_end(list);
    fflush(s_log); /* flush per line so a crash still leaves a full log */
  }

  /* only worth formatting a second time when nxlink is actually listening */
  if (s_nxlinkSock >= 0) {
    va_start(list, text);
    vprintf(text, list);
    va_end(list);
  }
#endif
  return 0;
}

/* Engine log lines: same output, but no SD-card flush per line -- that flush
 * ran on the game thread and is a prime suspect for random hitches. The main
 * thread flushes the buffer every half second (util_flush_log). */
int debugPrintfQuiet(char *text, ...) {
#if DEBUG_LOG
  va_list list;

  if (s_log) {
    va_start(list, text);
    vfprintf(s_log, text, list);
    va_end(list);
#if !QUIET_ENGINE_LOG
    fflush(s_log);
#endif
  }

  if (s_nxlinkSock >= 0) {
    va_start(list, text);
    vprintf(text, list);
    va_end(list);
  }
#endif
  return 0;
}

void util_flush_log(void) {
#if DEBUG_LOG
  if (s_log) fflush(s_log);
#endif
}

void nx_pin_thread(Handle thread, int core) {
  u64 mask = 0;
  if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || !mask)
    return;
  if (!(mask & (1ULL << core)))
    core = __builtin_ctzll(mask);
  svcSetThreadCoreMask(thread, core, (u32)(1u << core));
}

/* Shared TLS block for the engine stack-protector guard at tpidr_el0 + 0x28. */
static uint8_t s_tls_block[0x1000] __attribute__((aligned(16)));

void tls_setup_guard(void) {
  *(uint64_t *)(s_tls_block + 0x28) = 0x0123456789ABCDEFull;
  armSetTlsRw(s_tls_block);
}

/* Process-memory syscalls need a real handle to this process. Loaders normally
 * pass one in the NRO environment block, but some (Ryujinx, for example) do
 * not. In that case send CUR_PROCESS_HANDLE to ourselves over an IPC session:
 * the receiving side gets a real handle from the kernel. */
typedef struct {
  Handle server;
  Handle received;
} OwnProcessRequest;

static void own_process_receiver(void *arg) {
  OwnProcessRequest *req = (OwnProcessRequest *)arg;
  void *tls = armGetTls();

  hipcMakeRequestInline(tls);
  s32 index = 0;
  if (R_SUCCEEDED(svcReplyAndReceive(&index, &req->server, 1, INVALID_HANDLE, UINT64_MAX))) {
    HipcParsedRequest request = hipcParseRequest(tls);
    if (request.meta.num_copy_handles == 1)
      req->received = request.data.copy_handles[0];
  }
  /* closing the session lets the sender's svcSendSyncRequest return */
  svcCloseHandle(req->server);
}

Handle nx_own_process_handle(void) {
  static Handle s_handle = INVALID_HANDLE;

  if (s_handle != INVALID_HANDLE)
    return s_handle;

  s_handle = envGetOwnProcessHandle();
  if (s_handle != INVALID_HANDLE)
    return s_handle;

  Handle server = INVALID_HANDLE, client = INVALID_HANDLE;
  if (R_FAILED(svcCreateSession(&server, &client, 0, 0)))
    return INVALID_HANDLE;

  OwnProcessRequest req = { server, INVALID_HANDLE };
  Thread thread;
  bool started = false;
  if (R_SUCCEEDED(threadCreate(&thread, own_process_receiver, &req, NULL,
                               0x1000, 0x20, -2))) {
    started = R_SUCCEEDED(threadStart(&thread));
    if (started) {
      hipcMakeRequestInline(armGetTls(), .num_copy_handles = 1).copy_handles[0] = CUR_PROCESS_HANDLE;
      svcSendSyncRequest(client);
      threadWaitForExit(&thread);
    }
    threadClose(&thread);
  }
  if (!started)
    svcCloseHandle(server);
  svcCloseHandle(client);

  s_handle = req.received;
  return s_handle;
}

/* boost the CPU while loading */
void cpu_boost(int on) {
  appletSetCpuBoostMode(on ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
}

int ret0(void) { return 0; }

int retm1(void) { return -1; }

/* libnx's own __appExit() runs here (we do not override it): userAppExit(),
 * fsdevUnmountAll(), fsExit(), timeExit(), hidExit(), appletExit(), smExit().
 * That is the teardown every NRO performs before returning to the loader, and
 * the loader reuses this process for the next NRO, so the sessions and handles
 * this NRO opened have to be closed rather than left behind. main() has already
 * waited for the game thread and closed our log by then. */
