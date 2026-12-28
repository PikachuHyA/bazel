// Copyright 2026 The Bazel Authors. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//    http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package com.google.devtools.build.lib.rules.cpp;

import com.google.common.collect.ImmutableList;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;

/**
 * JNI bridge to the in-process rebuild query C API (clang_queryModuleRebuild in libclang).
 *
 * <p>Enabled by setting BAZEL_RQ_JNI_LIB to the path of librqjni.so; the native side additionally
 * needs BAZEL_RQ_LIBCLANG pointing at the compiler's libclang.so. When unavailable or on any
 * failure the caller falls back to the spawned-compiler query path.
 */
final class RebuildQueryJni {

  /** Query outcome: inconclusive (treated as rebuild) or confirmed rebuild. */
  static final class Outcome {
    final boolean needsRebuild;
    final String error;
    final String reason;

    Outcome(boolean needsRebuild, String error, String reason) {
      this.needsRebuild = needsRebuild;
      this.error = error;
      this.reason = reason;
    }
  }

  private static volatile boolean loadAttempted;
  private static volatile boolean available;

  private RebuildQueryJni() {}

  static boolean isAvailable() {
    if (!loadAttempted) {
      synchronized (RebuildQueryJni.class) {
        if (!loadAttempted) {
          String lib = System.getenv("BAZEL_RQ_JNI_LIB");
          if (lib != null && !lib.isEmpty()) {
            try {
              System.load(lib);
              available = true;
            } catch (Throwable t) {
              System.err.println("[REBUILD_QUERY_JNI] failed to load " + lib + ": " + t);
            }
          }
          loadAttempted = true;
        }
      }
    }
    return available;
  }

  private static native Object[] nativeQuery(
      String snapshotPath,
      String workingDirectory,
      String[] argv,
      String[] moduleNames,
      String[] modulePcmPaths,
      String[] unchangedModules);

  /** Returns null when the JNI path cannot produce a verdict (caller should fall back). */
  static Outcome query(
      String snapshotPath,
      String workingDirectory,
      ImmutableList<String> argv,
      ImmutableList<String> moduleNames,
      ImmutableList<String> modulePcmPaths,
      ImmutableList<String> unchangedModules) {
    if (!isAvailable()) {
      return null;
    }
    try {
      Object[] r =
          nativeQuery(
              snapshotPath,
              workingDirectory,
              argv.toArray(new String[0]),
              moduleNames.toArray(new String[0]),
              modulePcmPaths.toArray(new String[0]),
              unchangedModules.isEmpty() ? null : unchangedModules.toArray(new String[0]));
      int code = (Integer) r[0];
      String error = (String) r[1];
      String reason = (String) r[2];
      if (code < 0) {
        System.err.println("[REBUILD_QUERY_JNI] bridge error: " + error);
        return null;
      }
      // Only NoRebuild(2) permits reuse; Unknown(0) and Rebuild(1) both rebuild.
      return new Outcome(code != 2, error, reason);
    } catch (Throwable t) {
      System.err.println("[REBUILD_QUERY_JNI] query failed: " + t);
      return null;
    }
  }

  /**
   * Resolves argv[0] to a real clang binary. Bazel's argv[0] may be a python wrapper script that
   * hardcodes the compiler path ({@code compiler = "..."}) and forwards all other args unchanged;
   * the C API needs the actual compiler as argv[0].
   */
  static String resolveCompilerArgv0(String argv0) {
    try {
      byte[] head = new byte[8192];
      int n;
      try (java.io.InputStream in = Files.newInputStream(Paths.get(argv0))) {
        n = in.read(head);
      }
      if (n > 0) {
        String content = new String(head, 0, n, StandardCharsets.UTF_8);
        if (content.startsWith("#!")) {
          for (String line : content.split("\n")) {
            String trimmed = line.trim();
            if (trimmed.startsWith("compiler = \"") && trimmed.endsWith("\"")) {
              String path = trimmed.substring("compiler = \"".length(), trimmed.length() - 1);
              if (Files.isExecutable(Paths.get(path))) {
                return path;
              }
            }
          }
          return null;
        }
      }
    } catch (IOException e) {
      return null;
    }
    return argv0;
  }
}
