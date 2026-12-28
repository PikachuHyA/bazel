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
 * librqjni: JNI bridge to the clang_queryModuleRebuild C API.
 *
 * libclang is dlopen'ed at runtime; path from BAZEL_RQ_LIBCLANG env var.
 * Build:
 *   gcc -O2 -fPIC -shared -I$JAVA_HOME/include -I$JAVA_HOME/include/linux \
 *       rq_jni.c -o librqjni.so -ldl -pthread
 */
#include <jni.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* ABI mirrors clang-c/BuildSystem.h. */
typedef struct {
  const char *Name;
  const char *PCMPath;
} RQModule;

typedef struct {
  unsigned Size;
  const char *SnapshotPath;
  const char *WorkingDirectory;
  const char *const *Argv;
  unsigned Argc;
  const RQModule *Modules;
  unsigned NumModules;
  const char *const *UnchangedModules;
  unsigned NumUnchangedModules;
} RQOptions;

typedef struct {
  const char *Kind;
  const char *ModuleName;
  const char *Identity;
  const char *DeclKind;
  const char *DisplayName;
  const char *Source;
  const char *Detail;
} RQReason;

typedef struct {
  const RQReason *Items;
  size_t Count;
} RQReasons;

typedef int (*QueryFn)(const RQOptions *, char *, size_t, RQReasons *);
typedef void (*DisposeFn)(RQReasons *);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_handle = NULL;
static QueryFn g_query = NULL;
static DisposeFn g_dispose = NULL;
static char g_dlerror[512] = {0};

static int ensure_loaded(void) {
  pthread_mutex_lock(&g_lock);
  if (g_query && g_dispose) {
    pthread_mutex_unlock(&g_lock);
    return 1;
  }
  const char *path = getenv("BAZEL_RQ_LIBCLANG");
  if (!path || !path[0]) {
    snprintf(g_dlerror, sizeof(g_dlerror), "BAZEL_RQ_LIBCLANG not set");
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  /* libclang's crash-recovery handler hijacks SIGSEGV; the JVM relies on
   * SIGSEGV for implicit null checks, so loading it with handlers enabled
   * kills the bazel server (hs_err SI_TKILL, many threads). */
  setenv("LIBCLANG_DISABLE_CRASH_RECOVERY", "1", 1);
  void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    const char *e = dlerror();
    snprintf(g_dlerror, sizeof(g_dlerror), "dlopen(%s): %s", path, e ? e : "?");
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  QueryFn q = (QueryFn)dlsym(h, "clang_queryModuleRebuild");
  DisposeFn d = (DisposeFn)dlsym(h, "clang_disposeRebuildQueryReasons");
  if (!q || !d) {
    snprintf(g_dlerror, sizeof(g_dlerror),
             "symbols missing in %s (query=%p dispose=%p)", path, (void *)q, (void *)d);
    dlclose(h);
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  g_handle = h;
  g_query = q;
  g_dispose = d;
  pthread_mutex_unlock(&g_lock);
  return 1;
}

static const char *safe_str(const char *s) { return s ? s : ""; }

/*
 * Class:     com_google_devtools_build_lib_rules_cpp_RebuildQueryJni
 * Method:    nativeQuery
 * Returns:   Object[]{Integer result(0=Unknown,1=Rebuild,2=NoRebuild,-1=bridge error),
 *                     String error, String reason}
 */
JNIEXPORT jobject JNICALL
Java_com_google_devtools_build_lib_rules_cpp_RebuildQueryJni_nativeQuery(
    JNIEnv *env, jclass cls, jstring jSnapshot, jstring jWorkdir,
    jobjectArray jArgv, jobjectArray jModNames, jobjectArray jModPaths,
    jobjectArray jUnchanged) {
  (void)cls;
  jclass objCls = (*env)->FindClass(env, "java/lang/Object");
  jclass intCls = (*env)->FindClass(env, "java/lang/Integer");
  jmethodID intCtor = (*env)->GetMethodID(env, intCls, "<init>", "(I)V");
  jobjectArray result = (*env)->NewObjectArray(env, 3, objCls, NULL);

  if (!ensure_loaded()) {
    (*env)->SetObjectArrayElement(env, result, 0,
        (*env)->NewObject(env, intCls, intCtor, -1));
    (*env)->SetObjectArrayElement(env, result, 1,
        (*env)->NewStringUTF(env, g_dlerror));
    (*env)->SetObjectArrayElement(env, result, 2, (*env)->NewStringUTF(env, ""));
    return result;
  }

  const char *snapshot = (*env)->GetStringUTFChars(env, jSnapshot, NULL);
  const char *workdir = (*env)->GetStringUTFChars(env, jWorkdir, NULL);
  jsize argc = (*env)->GetArrayLength(env, jArgv);
  jsize nmod = (*env)->GetArrayLength(env, jModNames);
  jsize nunch = jUnchanged ? (*env)->GetArrayLength(env, jUnchanged) : 0;

  const char **argv = calloc((size_t)argc + 1, sizeof(char *));
  const char **modNames = calloc((size_t)nmod + 1, sizeof(char *));
  const char **modPaths = calloc((size_t)nmod + 1, sizeof(char *));
  const char **unch = calloc((size_t)nunch + 1, sizeof(char *));
  RQModule *mods = calloc((size_t)nmod + 1, sizeof(RQModule));
  jstring *argvRefs = calloc((size_t)argc + 1, sizeof(jstring));
  jstring *nameRefs = calloc((size_t)nmod + 1, sizeof(jstring));
  jstring *pathRefs = calloc((size_t)nmod + 1, sizeof(jstring));
  jstring *unchRefs = calloc((size_t)nunch + 1, sizeof(jstring));

  for (jsize i = 0; i < argc; i++) {
    argvRefs[i] = (jstring)(*env)->GetObjectArrayElement(env, jArgv, i);
    argv[i] = (*env)->GetStringUTFChars(env, argvRefs[i], NULL);
  }
  for (jsize i = 0; i < nmod; i++) {
    nameRefs[i] = (jstring)(*env)->GetObjectArrayElement(env, jModNames, i);
    pathRefs[i] = (jstring)(*env)->GetObjectArrayElement(env, jModPaths, i);
    modNames[i] = (*env)->GetStringUTFChars(env, nameRefs[i], NULL);
    modPaths[i] = (*env)->GetStringUTFChars(env, pathRefs[i], NULL);
    mods[i].Name = modNames[i];
    mods[i].PCMPath = modPaths[i];
  }
  for (jsize i = 0; i < nunch; i++) {
    unchRefs[i] = (jstring)(*env)->GetObjectArrayElement(env, jUnchanged, i);
    unch[i] = (*env)->GetStringUTFChars(env, unchRefs[i], NULL);
  }

  RQOptions opts;
  memset(&opts, 0, sizeof(opts));
  opts.Size = (unsigned)sizeof(opts);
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
  memset(&reasons, 0, sizeof(reasons));
  /* Concurrent calls are safe with crash recovery disabled; no mutex here so
   * that bazel's parallel action threads are not serialized. */
  int rc = g_query(&opts, errbuf, sizeof(errbuf), &reasons);

  char reasonbuf[4096] = {0};
  if (reasons.Count > 0 && reasons.Items) {
    const RQReason *r = &reasons.Items[0];
    snprintf(reasonbuf, sizeof(reasonbuf),
             "kind=%s module=%s identity=%s decl_kind=%s display=%s source=%s detail=%s",
             safe_str(r->Kind), safe_str(r->ModuleName), safe_str(r->Identity),
             safe_str(r->DeclKind), safe_str(r->DisplayName), safe_str(r->Source),
             safe_str(r->Detail));
  }
  g_dispose(&reasons);

  (*env)->SetObjectArrayElement(env, result, 0,
      (*env)->NewObject(env, intCls, intCtor, rc));
  (*env)->SetObjectArrayElement(env, result, 1, (*env)->NewStringUTF(env, errbuf));
  (*env)->SetObjectArrayElement(env, result, 2, (*env)->NewStringUTF(env, reasonbuf));

  for (jsize i = 0; i < argc; i++)
    (*env)->ReleaseStringUTFChars(env, argvRefs[i], argv[i]);
  for (jsize i = 0; i < nmod; i++) {
    (*env)->ReleaseStringUTFChars(env, nameRefs[i], modNames[i]);
    (*env)->ReleaseStringUTFChars(env, pathRefs[i], modPaths[i]);
  }
  for (jsize i = 0; i < nunch; i++)
    (*env)->ReleaseStringUTFChars(env, unchRefs[i], unch[i]);
  (*env)->ReleaseStringUTFChars(env, jSnapshot, snapshot);
  (*env)->ReleaseStringUTFChars(env, jWorkdir, workdir);
  free(argv); free(modNames); free(modPaths); free(unch); free(mods);
  free(argvRefs); free(nameRefs); free(pathRefs); free(unchRefs);
  return result;
}