# Native rebuild-query acceleration (optional)

The C++20 module rebuild query works out of the box through a **clang subprocess**
(`-query-module-rebuild-info`); no native code is required. This directory provides
two optional accelerators that reuse a loaded `libclang` instead of spawning clang
per query:

- `rq_jni.c` → `librqjni.so`: in-process JNI bridge loaded into the bazel server JVM.
- `rq_worker.c` → `rq_worker`: out-of-process worker. Bazel runs a pool of N workers
  over TCP loopback (concurrency = N), avoiding both per-query process spawn and
  shared-address-space contention of in-JVM JNI at high concurrency.

Both `dlopen` the compiler's `libclang.so` at runtime and call the
`clang_queryModuleRebuild` C API (declared in the clang fork's
`clang/include/clang-c/BuildSystem.h`). They are enabled purely by environment
variables; when unset, bazel falls back to the subprocess path.

## Prerequisites

- The clang fork built with targets `clang lld clang-scan-deps` (demo toolchain)
  plus `libclang` (the C API shared library used here).
- A JDK containing `include/jni.h` (for the JNI bridge).
- `cc` (gcc/clang), and `ninja` if building `libclang` via this script.

## Build

```bash
# From the bazel repo root; LLVM_BUILD is optional (builds libclang.so first).
JDK_HOME=/path/to/jdk LLVM_BUILD=/path/to/llvm-project/build \
  bash tools/rebuild_query/build_native.sh
```

Artifacts: `tools/rebuild_query/bin/librqjni.so` and `tools/rebuild_query/bin/rq_worker`
(override the directory with `OUT=`). To build `libclang.so` separately:
`ninja -C /path/to/llvm-project/build libclang`.

## Enable a channel

Set these in the environment of the **bazel server** and restart it after changes
(`bazel shutdown`):

- JNI (in-process):

  ```bash
  export BAZEL_RQ_LIBCLANG=/path/to/llvm-project/build/lib/libclang.so
  export BAZEL_RQ_JNI_LIB=/path/to/bazel/tools/rebuild_query/bin/librqjni.so
  ```

- Worker pool (out-of-process):

  ```bash
  export BAZEL_RQ_LIBCLANG=/path/to/llvm-project/build/lib/libclang.so
  export BAZEL_RQ_WORKER_BIN=/path/to/bazel/tools/rebuild_query/bin/rq_worker
  export BAZEL_RQ_WORKERS=16   # pool size; default 16
  ```

- Neither set → clang subprocess fallback (default; no native build needed).

Dispatch order in `CppCompileAction.runRebuildQuery`: worker pool, then JNI, then
subprocess. With `BAZEL_REBUILD_QUERY_TIMING=1` the server logs which channel served
each query; `BAZEL_DEBUG_REBUILD_QUERY=1` logs verdicts and reasons.

## Result codes

The C API returns `0=Unknown`, `1=Rebuild`, `2=NoRebuild`; bazel reuses the cached
action output only on `2`. The bridge reports `-1` for a load/bridge error, which
bazel treats as "not reusable" and falls back conservatively.

## Notes / limitations

- The bridge sets `LIBCLANG_DISABLE_CRASH_RECOVERY=1` before `dlopen`: libclang's
  crash-recovery SIGSEGV handler conflicts with the JVM's implicit null checks and
  would otherwise kill the bazel server.
- Each worker dies with the bazel server (`PR_SET_PDEATHSIG`) and announces
  `PORT <p>` on stdout at startup. The current startup read has no timeout, so a
  worker that never announces a port would block that pool slot.
- `rq_worker` uses Linux `prctl`; the worker channel is Linux-only. The JNI bridge
  builds on Linux and macOS.