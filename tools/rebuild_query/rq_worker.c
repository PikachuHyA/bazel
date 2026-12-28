/*
 * Copyright 2026 The Bazel Authors. All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * rq_worker: persistent out-of-process rebuild query worker.
 *
 * Each worker dlopens libclang ONCE and serves queries over a TCP loopback
 * connection, one at a time. The bazel server runs a pool of N workers
 * (concurrency = N), avoiding both per-query process spawn and the
 * shared-address-space contention of in-JVM JNI at high concurrency.
 *
 * Protocol (all ints big-endian, strings = int32 bytelen + UTF-8 bytes):
 *   request:  argc, arg*argc, nmod, (name,path)*nmod, snapshot, workdir,
 *             nunch, name*nunch
 *   response: rc, error, reason
 * Persistent connection: requests sequential until EOF.
 *
 * stdout: "PORT <p>\n" once at startup (Java connects to it).
 * Build: gcc -O2 -o rq_worker rq_worker.c -ldl
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/prctl.h>

typedef struct { const char *Name; const char *PCMPath; } RQModule;
typedef struct {
  unsigned Size; const char *SnapshotPath; const char *WorkingDirectory;
  const char *const *Argv; unsigned Argc;
  const RQModule *Modules; unsigned NumModules;
  const char *const *UnchangedModules; unsigned NumUnchangedModules;
} RQOptions;
typedef struct { const char *Kind,*ModuleName,*Identity,*DeclKind,*DisplayName,*Source,*Detail; } RQReason;
typedef struct { const RQReason *Items; size_t Count; } RQReasons;
typedef int (*QueryFn)(const RQOptions *, char *, size_t, RQReasons *);
typedef void (*DisposeFn)(RQReasons *);

static QueryFn g_query;
static DisposeFn g_dispose;

static int read_full(int fd, void *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = read(fd, (char *)buf + got, n - got);
    if (r == 0) return 0; /* EOF */
    if (r < 0) { if (errno == EINTR) continue; return -1; }
    got += (size_t)r;
  }
  return 1;
}
static int write_full(int fd, const void *buf, size_t n) {
  size_t put = 0;
  while (put < n) {
    ssize_t r = write(fd, (const char *)buf + put, n - put);
    if (r < 0) { if (errno == EINTR) continue; return -1; }
    put += (size_t)r;
  }
  return 0;
}
static int read_i32(int fd, int *out) {
  unsigned char b[4];
  if (read_full(fd, b, 4) != 1) return -1;
  *out = (int)(((unsigned)b[0] << 24) | ((unsigned)b[1] << 16) | ((unsigned)b[2] << 8) | b[3]);
  return 0;
}
static int write_i32(int fd, int v) {
  unsigned char b[4] = { (unsigned)v >> 24, (unsigned)v >> 16, (unsigned)v >> 8, (unsigned)v };
  return write_full(fd, b, 4);
}
/* Returns malloc'd NUL-terminated string, or NULL on EOF/error/oversize. */
static char *read_str(int fd) {
  int len;
  if (read_i32(fd, &len) != 0) return NULL;
  if (len < 0 || len > (1 << 20)) return NULL;
  char *s = malloc((size_t)len + 1);
  if (!s) return NULL;
  if (len > 0 && read_full(fd, s, (size_t)len) != 1) { free(s); return NULL; }
  s[len] = 0;
  return s;
}
static int write_str(int fd, const char *s) {
  size_t n = strlen(s);
  if (write_i32(fd, (int)n) != 0) return -1;
  return n ? write_full(fd, s, n) : 0;
}

static void serve_conn(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  for (;;) {
    int argc;
    if (read_i32(fd, &argc) != 0) return; /* EOF or error */
    if (argc < 1 || argc > 65536) return;
    const char **argv = calloc((size_t)argc + 1, sizeof(char *));
    int ok = 1;
    for (int i = 0; i < argc && ok; i++) {
      char *s = read_str(fd);
      if (!s) ok = 0; else argv[i] = s;
    }
    int nmod = 0, nm_read = 0;
    if (ok && read_i32(fd, &nmod) != 0) ok = 0;
    if (ok && (nmod < 0 || nmod > 65536)) ok = 0;
    RQModule *mods = ok ? calloc((size_t)nmod + 1, sizeof(RQModule)) : NULL;
    char **keep_mods = ok ? calloc((size_t)nmod * 2 + 1, sizeof(char *)) : NULL;
    for (int i = 0; i < nmod && ok; i++) {
      char *name = read_str(fd);
      char *path = name ? read_str(fd) : NULL;
      if (!path) { free(name); ok = 0; break; }
      keep_mods[nm_read++] = name; keep_mods[nm_read++] = path;
      mods[i].Name = name; mods[i].PCMPath = path;
    }
    char *snapshot = ok ? read_str(fd) : NULL;
    char *workdir = snapshot ? read_str(fd) : NULL;
    if (!workdir) ok = 0;
    int nunch = 0, nu_read = 0;
    if (ok && read_i32(fd, &nunch) != 0) ok = 0;
    if (ok && (nunch < 0 || nunch > 65536)) ok = 0;
    const char **unch = ok ? calloc((size_t)nunch + 1, sizeof(char *)) : NULL;
    char **keep_unch = ok ? calloc((size_t)nunch + 1, sizeof(char *)) : NULL;
    for (int i = 0; i < nunch && ok; i++) {
      char *s = read_str(fd);
      if (!s) ok = 0; else { unch[i] = s; keep_unch[nu_read++] = s; }
    }
    if (!ok) {
      /* protocol desync: cannot safely continue this connection */
      for (int i = 0; i < argc; i++) free((void *)argv[i]);
      for (int i = 0; i < nm_read; i++) free(keep_mods[i]);
      for (int i = 0; i < nu_read; i++) free(keep_unch[i]);
      free(argv); free(mods); free(keep_mods); free(snapshot); free(workdir);
      free(unch); free(keep_unch);
      return;
    }

    RQOptions opts;
    memset(&opts, 0, sizeof opts);
    opts.Size = (unsigned)sizeof opts;
    opts.SnapshotPath = snapshot;
    opts.WorkingDirectory = workdir;
    opts.Argv = argv;
    opts.Argc = (unsigned)argc;
    opts.Modules = mods;
    opts.NumModules = (unsigned)nmod;
    opts.UnchangedModules = nunch ? unch : NULL;
    opts.NumUnchangedModules = (unsigned)nunch;

    char errbuf[4096] = {0};
    RQReasons reasons;
    memset(&reasons, 0, sizeof reasons);
    int rc = g_query(&opts, errbuf, sizeof errbuf, &reasons);
    char reasonbuf[4096] = {0};
    if (reasons.Count > 0 && reasons.Items) {
      const RQReason *r = &reasons.Items[0];
      snprintf(reasonbuf, sizeof reasonbuf,
               "kind=%s module=%s identity=%s decl_kind=%s display=%s source=%s detail=%s",
               r->Kind ? r->Kind : "", r->ModuleName ? r->ModuleName : "",
               r->Identity ? r->Identity : "", r->DeclKind ? r->DeclKind : "",
               r->DisplayName ? r->DisplayName : "", r->Source ? r->Source : "",
               r->Detail ? r->Detail : "");
    }
    g_dispose(&reasons);

    int werr = write_i32(fd, rc);
    if (!werr) werr = write_str(fd, errbuf);
    if (!werr) werr = write_str(fd, reasonbuf);

    for (int i = 0; i < argc; i++) free((void *)argv[i]);
    for (int i = 0; i < nm_read; i++) free(keep_mods[i]);
    for (int i = 0; i < nu_read; i++) free(keep_unch[i]);
    free(argv); free(mods); free(keep_mods); free(snapshot); free(workdir);
    free(unch); free(keep_unch);
    if (werr) return;
  }
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  /* Die with the bazel server even if it is SIGKILLed. */
  prctl(PR_SET_PDEATHSIG, SIGKILL);

  const char *libpath = getenv("BAZEL_RQ_LIBCLANG");
  if (!libpath || !libpath[0]) {
    fprintf(stderr, "BAZEL_RQ_LIBCLANG not set\n");
    return 2;
  }
  setenv("LIBCLANG_DISABLE_CRASH_RECOVERY", "1", 1);
  void *h = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
  if (!h) { fprintf(stderr, "dlopen(%s): %s\n", libpath, dlerror()); return 2; }
  g_query = (QueryFn)dlsym(h, "clang_queryModuleRebuild");
  g_dispose = (DisposeFn)dlsym(h, "clang_disposeRebuildQueryReasons");
  if (!g_query || !g_dispose) { fprintf(stderr, "symbols missing\n"); return 2; }

  int ls = socket(AF_INET, SOCK_STREAM, 0);
  if (ls < 0) { perror("socket"); return 2; }
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0) { perror("bind"); return 2; }
  if (listen(ls, 4) != 0) { perror("listen"); return 2; }
  socklen_t alen = sizeof addr;
  if (getsockname(ls, (struct sockaddr *)&addr, &alen) != 0) { perror("getsockname"); return 2; }
  printf("PORT %d\n", ntohs(addr.sin_port));
  fflush(stdout);

  for (;;) {
    int fd = accept(ls, NULL, NULL);
    if (fd < 0) { if (errno == EINTR) continue; perror("accept"); return 2; }
    serve_conn(fd);
    close(fd);
  }
}