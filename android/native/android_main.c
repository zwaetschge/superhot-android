/*
 * android_main.c - Clean-room Android arm64-v8a JNI entry point for SUPERHOT.
 *
 * Hosts the Unity 2020.3.24f1 Linux x86-64 Player inside our Cranelift ARM64 Lazy JIT
 * with native ARM64 Mono, native Android Vulkan (VK_KHR_android_surface), and AAudio.
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern void sh_vk_configure_driver(const char *mode, const char *drv_dir, const char *drv_lib,
                                   const char *drv_name, const char *temp_dir);
extern const char *sh_vk_driver_summary(void);
extern const char *sh_vk_gpu_summary(void);

static pthread_mutex_t g_win_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_win_cv = PTHREAD_COND_INITIALIZER;
static ANativeWindow  *g_win    = NULL;
static int             g_req_w  = 1280;
static int             g_req_h  = 720;
static int             g_started = 0;

static void *game_thread_fn(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_win_mu);
    while (!g_win) {
        pthread_cond_wait(&g_win_cv, &g_win_mu);
    }
    ANativeWindow *win = g_win;
    int w = g_req_w;
    int h = g_req_h;
    pthread_mutex_unlock(&g_win_mu);

    sh_log("[ANDROID] game thread starting: gamedir=%s userdir=%s win=%p (%dx%d)",
           sh_gamedir, sh_userdir, (void *)win, w, h);
    sh_log("[ANDROID] %s | GPU: %s", sh_vk_driver_summary(), sh_vk_gpu_summary());

    setenv("HOME", sh_userdir, 1);
    setenv("XDG_CONFIG_HOME", sh_userdir, 1);
    setenv("XDG_DATA_HOME", sh_userdir, 1);
    setenv("DISPLAY", ":0", 1);

    mkdir(sh_userdir, 0755);
    char cache_dir[1200];
    snprintf(cache_dir, sizeof(cache_dir), "%s/jit_cache", sh_userdir);
    mkdir(cache_dir, 0755);

    if (chdir(sh_gamedir) != 0) {
        sh_log("[ANDROID] chdir(%s) failed", sh_gamedir);
    }

    char so_path[1200];
    snprintf(so_path, sizeof(so_path), "%s/UnityPlayer.so", sh_gamedir);

    sh_eh_init();
    if (sh_elf_load(so_path, cache_dir) != 0) {
        sh_log("[ANDROID] FATAL: failed to load %s", so_path);
        return NULL;
    }

    sh_log("[ANDROID] running UnityPlayer.so .init_array...");
    sh_elf_run_init_array();

    uint64_t player_main = sh_elf_find_export("_Z10PlayerMainiPPc");
    if (!player_main) {
        sh_log("[ANDROID] FATAL: _Z10PlayerMainiPPc not found");
        return NULL;
    }

    char arg_exe[1200];
    char arg_w[32];
    char arg_h[32];
    char arg_log[1200];
    snprintf(arg_exe, sizeof(arg_exe), "%s/SUPERHOT.x86_64", sh_gamedir);
    snprintf(arg_w, sizeof(arg_w), "%d", w);
    snprintf(arg_h, sizeof(arg_h), "%d", h);
    snprintf(arg_log, sizeof(arg_log), "%s/unity.log", sh_userdir);

    char *argv[14];
    int argc = 0;
    argv[argc++] = arg_exe;
    argv[argc++] = "-force-vulkan";
    argv[argc++] = "-force-gfx-direct";
    argv[argc++] = "-screen-width";
    argv[argc++] = arg_w;
    argv[argc++] = "-screen-height";
    argv[argc++] = arg_h;
    argv[argc++] = "-screen-fullscreen";
    argv[argc++] = "1";
    argv[argc++] = "-logFile";
    argv[argc++] = arg_log;
    argv[argc] = NULL;

    sh_log("[ANDROID] entering PlayerMain (va=0x%llx) %dx%d",
           (unsigned long long)player_main, w, h);
    uint64_t rc = sh_call_guest(player_main, 2, (uint64_t)argc, (uint64_t)(uintptr_t)argv,
                                0, 0, 0, 0);
    sh_log("[ANDROID] PlayerMain returned %llu", (unsigned long long)rc);
    return NULL;
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeSetSurface(JNIEnv *env, jobject thiz,
                                                    jobject surface, jint width, jint height)
{
    (void)thiz;
    pthread_mutex_lock(&g_win_mu);
    if (g_win) {
        ANativeWindow_release(g_win);
        g_win = NULL;
    }
    if (surface) {
        g_win = ANativeWindow_fromSurface(env, surface);
        if (width > 0) g_req_w = width;
        if (height > 0) g_req_h = height;
        sh_set_native_window(g_win, g_req_w, g_req_h);
        pthread_cond_broadcast(&g_win_cv);
    } else {
        sh_set_native_window(NULL, g_req_w, g_req_h);
    }
    pthread_mutex_unlock(&g_win_mu);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeConfigureVulkanDriver(
    JNIEnv *env, jclass cls,
    jstring jMode, jstring jDir, jstring jLib, jstring jName, jstring jTempDir)
{
    (void)cls;
    const char *mode = jMode ? (*env)->GetStringUTFChars(env, jMode, NULL) : "";
    const char *dir  = jDir  ? (*env)->GetStringUTFChars(env, jDir, NULL)  : "";
    const char *lib  = jLib  ? (*env)->GetStringUTFChars(env, jLib, NULL)  : "";
    const char *name = jName ? (*env)->GetStringUTFChars(env, jName, NULL) : "";
    const char *tmp  = jTempDir ? (*env)->GetStringUTFChars(env, jTempDir, NULL) : "";
    sh_vk_configure_driver(mode, dir, lib, name, tmp);
    if (jMode) (*env)->ReleaseStringUTFChars(env, jMode, mode);
    if (jDir)  (*env)->ReleaseStringUTFChars(env, jDir, dir);
    if (jLib)  (*env)->ReleaseStringUTFChars(env, jLib, lib);
    if (jName) (*env)->ReleaseStringUTFChars(env, jName, name);
    if (jTempDir) (*env)->ReleaseStringUTFChars(env, jTempDir, tmp);
}

JNIEXPORT jstring JNICALL
Java_ch_plum_superhot_GameActivity_nativeGetVulkanDriverSummary(JNIEnv *env, jclass cls)
{
    (void)cls;
    return (*env)->NewStringUTF(env, sh_vk_driver_summary());
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeStart(JNIEnv *env, jobject thiz,
                                               jstring jGameDir, jstring jUserDir,
                                               jint width, jint height)
{
    (void)thiz;
    pthread_mutex_lock(&g_win_mu);
    if (g_started) {
        pthread_mutex_unlock(&g_win_mu);
        return;
    }
    g_started = 1;
    if (width > 0) g_req_w = width;
    if (height > 0) g_req_h = height;
    pthread_mutex_unlock(&g_win_mu);

    const char *gd = (*env)->GetStringUTFChars(env, jGameDir, NULL);
    const char *ud = (*env)->GetStringUTFChars(env, jUserDir, NULL);
    if (gd) {
        snprintf(sh_gamedir, sizeof(sh_gamedir), "%s", gd);
        (*env)->ReleaseStringUTFChars(env, jGameDir, gd);
    }
    if (ud) {
        snprintf(sh_userdir, sizeof(sh_userdir), "%s", ud);
        (*env)->ReleaseStringUTFChars(env, jUserDir, ud);
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    pthread_t th;
    if (pthread_create(&th, &attr, game_thread_fn, NULL) == 0) {
        pthread_detach(th);
    } else {
        sh_log("[ANDROID] pthread_create failed");
    }
    pthread_attr_destroy(&attr);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeKey(JNIEnv *env, jobject thiz,
                                             jint keysym, jint scancode, jboolean pressed)
{
    (void)env; (void)thiz;
    sh_push_key((int)keysym, (int)scancode, pressed ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeMouseMove(JNIEnv *env, jobject thiz,
                                                   jint x, jint y, jfloat relDx, jfloat relDy)
{
    (void)env; (void)thiz;
    sh_push_mouse_move((int)x, (int)y, relDx, relDy);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeMouseDelta(JNIEnv *env, jobject thiz,
                                                    jfloat dx, jfloat dy)
{
    (void)env; (void)thiz;
    sh_push_mouse_delta(dx, dy);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeMouseButton(JNIEnv *env, jobject thiz,
                                                     jint button, jboolean pressed)
{
    (void)env; (void)thiz;
    sh_push_mouse_button((int)button, pressed ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativeSetPadConnected(JNIEnv *env, jobject thiz,
                                                         jboolean connected)
{
    (void)env; (void)thiz;
    sh_set_pad_connected(connected ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_ch_plum_superhot_GameActivity_nativePadState(JNIEnv *env, jobject thiz,
                                                  jint buttons, jfloat lx, jfloat ly,
                                                  jfloat rx, jfloat ry, jfloat lt, jfloat rt)
{
    (void)env; (void)thiz;
    sh_set_pad_state((uint32_t)buttons, lx, ly, rx, ry, lt, rt);
}

JNIEXPORT jlong JNICALL
Java_ch_plum_superhot_GameActivity_nativeGetFrameCount(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    return (jlong)sh_vk_present_count();
}
