#!/bin/bash
# Build the optional native rebuild-query acceleration for the public demo:
#   librqjni.so  (in-JVM JNI bridge)  and  rq_worker  (out-of-process worker).
# Optionally also builds libclang.so from the clang fork when LLVM_BUILD is set.
#
# Usage:
#   JDK_HOME=/path/to/jdk LLVM_BUILD=/path/to/llvm/build bash build_native.sh
# Artifacts land in $OUT (default: ./bin next to this script).
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
CC="${CC:-cc}"
OUT="${OUT:-$HERE/bin}"
JDK_HOME="${JDK_HOME:-}"
LLVM_BUILD="${LLVM_BUILD:-}"

if [ -z "$JDK_HOME" ] || [ ! -f "$JDK_HOME/include/jni.h" ]; then
  echo "ERROR: set JDK_HOME to a JDK containing include/jni.h (got: '$JDK_HOME')" >&2
  exit 1
fi

case "$(uname -s)" in
  Darwin) JNI_MD=darwin ;;
  *) JNI_MD=linux ;;
esac

if [ -n "$LLVM_BUILD" ]; then
  echo "=== building libclang.so (ninja -C $LLVM_BUILD libclang) ==="
  ninja -C "$LLVM_BUILD" libclang
  ls -la "$LLVM_BUILD/lib/libclang.so"
fi

mkdir -p "$OUT"
echo "=== compiling librqjni.so ==="
"$CC" -O2 -fPIC -shared \
  -I"$JDK_HOME/include" -I"$JDK_HOME/include/$JNI_MD" \
  "$HERE/rq_jni.c" -o "$OUT/librqjni.so" -ldl -pthread
echo "=== compiling rq_worker ==="
"$CC" -O2 "$HERE/rq_worker.c" -o "$OUT/rq_worker" -ldl

echo "=== artifacts ==="
ls -la "$OUT/librqjni.so" "$OUT/rq_worker"
echo "NATIVE_BUILD_DONE"