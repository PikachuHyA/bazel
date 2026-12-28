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
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.BufferedReader;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Pool of persistent out-of-process rebuild query workers (rq_worker).
 *
 * <p>Enabled by BAZEL_RQ_WORKER_BIN (path to the rq_worker binary); BAZEL_RQ_WORKERS sets the pool
 * size (default 16). Each worker dlopens libclang once (BAZEL_RQ_LIBCLANG) and serves queries over
 * TCP loopback, one at a time. This keeps the warm-library advantage of the JNI path without the
 * shared-address-space contention that collapses in-JVM query throughput at high concurrency.
 * On any worker failure the query falls back to JNI / CLI via a null return.
 */
final class RebuildQueryWorkerPool {

  private static final AtomicInteger WORKER_SEQ = new AtomicInteger();

  // rq_worker sets PR_SET_PDEATHSIG, which fires when the *thread* that forked it exits, not the
  // process. Skyframe threads are recycled, so all spawns must happen on one immortal thread or
  // workers get SIGKILLed in batches whenever their spawning thread dies.
  private static final ExecutorService SPAWNER =
      Executors.newSingleThreadExecutor(
          r -> {
            Thread t = new Thread(r, "rq-worker-spawner");
            t.setDaemon(true);
            return t;
          });

  private static final class Worker {
    final Process process;
    final Socket socket;
    final DataInputStream in;
    final DataOutputStream out;

    Worker(Process process, Socket socket) throws IOException {
      this.process = process;
      this.socket = socket;
      this.in = new DataInputStream(new BufferedInputStream(socket.getInputStream(), 1 << 16));
      this.out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream(), 1 << 16));
    }

    void destroy() {
      try {
        socket.close();
      } catch (IOException e) {
        // ignore
      }
      process.destroyForcibly();
    }
  }

  private static volatile boolean initAttempted;
  private static volatile boolean available;
  private static BlockingQueue<Worker> idle;
  private static String workerBin;
  private static Path logDir;

  private RebuildQueryWorkerPool() {}

  static boolean isAvailable() {
    if (!initAttempted) {
      synchronized (RebuildQueryWorkerPool.class) {
        if (!initAttempted) {
          init();
          initAttempted = true;
        }
      }
    }
    return available;
  }

  private static void init() {
    String bin = System.getenv("BAZEL_RQ_WORKER_BIN");
    if (bin == null || bin.isEmpty()) {
      return;
    }
    workerBin = bin;
    int n = 16;
    String nEnv = System.getenv("BAZEL_RQ_WORKERS");
    if (nEnv != null && !nEnv.isEmpty()) {
      try {
        n = Integer.parseInt(nEnv.trim());
      } catch (NumberFormatException e) {
        // keep default
      }
    }
    if (n < 1 || n > 256) {
      n = 16;
    }
    try {
      logDir = Files.createTempDirectory("rqworkers");
    } catch (IOException e) {
      System.err.println("[REBUILD_QUERY_WORKER] cannot create log dir: " + e);
      return;
    }
    BlockingQueue<Worker> q = new LinkedBlockingQueue<>();
    for (int i = 0; i < n; i++) {
      try {
        q.add(spawnWorker());
      } catch (Exception e) {
        System.err.println("[REBUILD_QUERY_WORKER] spawn failed: " + e);
      }
    }
    idle = q;
    available = !q.isEmpty();
    System.err.println("[REBUILD_QUERY_WORKER] pool ready: " + q.size() + "/" + n + " workers, bin="
        + bin);
  }

  private static Worker spawnWorker() throws IOException {
    try {
      return SPAWNER.submit(RebuildQueryWorkerPool::spawnWorkerOnSpawner).get();
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new IOException(e);
    } catch (ExecutionException e) {
      Throwable c = e.getCause();
      throw c instanceof IOException ? (IOException) c : new IOException(c);
    }
  }

  private static Worker spawnWorkerOnSpawner() throws IOException {
    int seq = WORKER_SEQ.incrementAndGet();
    ProcessBuilder pb = new ProcessBuilder(workerBin);
    pb.redirectError(logDir.resolve("worker_" + seq + ".log").toFile());
    Process p = pb.start();
    Socket s = null;
    try {
      BufferedReader r =
          new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
      String line = r.readLine();
      if (line == null || !line.startsWith("PORT ")) {
        throw new IOException("worker did not announce port: " + line);
      }
      int port = Integer.parseInt(line.substring(5).trim());
      s = new Socket("127.0.0.1", port);
      s.setTcpNoDelay(true);
      s.setSoTimeout(300_000);
      return new Worker(p, s);
    } catch (Exception e) {
      if (s != null) {
        try {
          s.close();
        } catch (IOException ignored) {
          // ignore
        }
      }
      p.destroyForcibly();
      throw e instanceof IOException ? (IOException) e : new IOException(e);
    }
  }

  private static void writeString(DataOutputStream out, String s) throws IOException {
    byte[] b = s.getBytes(StandardCharsets.UTF_8);
    out.writeInt(b.length);
    out.write(b);
  }

  private static String readString(DataInputStream in) throws IOException {
    int len = in.readInt();
    if (len < 0 || len > (1 << 20)) {
      throw new IOException("bad string length " + len);
    }
    byte[] b = new byte[len];
    in.readFully(b);
    return new String(b, StandardCharsets.UTF_8);
  }

  /** Returns null when the pool cannot produce a verdict (caller falls back to JNI / CLI). */
  static RebuildQueryJni.Outcome query(
      String snapshotPath,
      String workingDirectory,
      ImmutableList<String> argv,
      ImmutableList<String> moduleNames,
      ImmutableList<String> modulePcmPaths,
      ImmutableList<String> unchangedModules) {
    if (!isAvailable()) {
      return null;
    }
    Worker w;
    try {
      w = idle.poll(300, TimeUnit.SECONDS);
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      return null;
    }
    if (w == null) {
      return null;
    }
    try {
      w.out.writeInt(argv.size());
      for (String a : argv) {
        writeString(w.out, a);
      }
      w.out.writeInt(moduleNames.size());
      for (int i = 0; i < moduleNames.size(); i++) {
        writeString(w.out, moduleNames.get(i));
        writeString(w.out, modulePcmPaths.get(i));
      }
      writeString(w.out, snapshotPath);
      writeString(w.out, workingDirectory);
      w.out.writeInt(unchangedModules.size());
      for (String u : unchangedModules) {
        writeString(w.out, u);
      }
      w.out.flush();
      int rc = w.in.readInt();
      String error = readString(w.in);
      String reason = readString(w.in);
      idle.offer(w);
      if (rc < 0) {
        System.err.println("[REBUILD_QUERY_WORKER] query error: " + error);
        return null;
      }
      // Only NoRebuild(2) permits reuse; Unknown(0) and Rebuild(1) both rebuild.
      return new RebuildQueryJni.Outcome(rc != 2, error, reason);
    } catch (Exception e) {
      // Broken worker: replace it and let the caller fall back for this query.
      w.destroy();
      try {
        idle.offer(spawnWorker());
      } catch (Exception re) {
        System.err.println("[REBUILD_QUERY_WORKER] respawn failed: " + re);
      }
      System.err.println("[REBUILD_QUERY_WORKER] query failed, falling back: " + e);
      return null;
    }
  }
}
