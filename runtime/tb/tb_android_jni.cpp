#include "audiow32_shim.h"
#include "gl1_shim.h"
#include "tb_bootstrap.h"
#include "../common/guest_arena.h"
#include "../common/vfs_win32.h"
#include "../common/win32_common.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <signal.h>
#include <string>
#include <thread>
#include <ucontext.h>
#include <unistd.h>

namespace {

std::mutex g_logMu;
int g_bootLogFd = -1;

void bootLog(int prio, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= static_cast<int>(sizeof(buf) - 2)) n = static_cast<int>(sizeof(buf) - 2);
    buf[n] = '\0';
    __android_log_print(prio, "Tumblebugs", "%s", buf);
    buf[n] = '\n';
    std::lock_guard<std::mutex> lk(g_logMu);
    if (g_bootLogFd >= 0) (void)write(g_bootLogFd, buf, static_cast<size_t>(n + 1));
}

#define LOGI(...) bootLog(ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGE(...) bootLog(ANDROID_LOG_ERROR, __VA_ARGS__)

void writeHexFd(int fd, uint64_t v) {
    char out[18] = {'0', 'x'};
    const char* hex = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xFu];
    (void)write(fd, out, 18);
}

void crashHandler(int sig, siginfo_t* info, void* uctx) {
    if (g_bootLogFd >= 0) {
        const char h[] = "CRASH SIGNAL=";
        (void)write(g_bootLogFd, h, sizeof(h) - 1);
        writeHexFd(g_bootLogFd, static_cast<uint64_t>(sig));
        if (info) {
            uintptr_t addr = reinterpret_cast<uintptr_t>(info->si_addr);
            uintptr_t base = reinterpret_cast<uintptr_t>(tb::guestArena().base());
            const char a[] = " addr=";
            (void)write(g_bootLogFd, a, sizeof(a) - 1);
            writeHexFd(g_bootLogFd, addr);
            const char g[] = " guest=";
            (void)write(g_bootLogFd, g, sizeof(g) - 1);
            writeHexFd(g_bootLogFd, addr - base);
        }
#if defined(__aarch64__)
        if (uctx) {
            const auto* uc = static_cast<const ucontext_t*>(uctx);
            const char p[] = " pc=";
            (void)write(g_bootLogFd, p, sizeof(p) - 1);
            writeHexFd(g_bootLogFd, static_cast<uint64_t>(uc->uc_mcontext.pc));
        }
#endif
        (void)write(g_bootLogFd, "\n", 1);
    }
    struct sigaction dfl {};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    raise(sig);
}

void initBootLog(const std::string& saveDir) {
    std::string path = saveDir + "/boot.log";
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd >= 0) {
        std::lock_guard<std::mutex> lk(g_logMu);
        if (g_bootLogFd >= 0) close(g_bootLogFd);
        g_bootLogFd = fd;
    }
    struct sigaction sa {};
    sa.sa_sigaction = crashHandler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE}) sigaction(s, &sa, nullptr);
}

struct AndroidBridge {
    std::mutex mu;
    std::condition_variable cv;
    ANativeWindow* pendingWindow = nullptr;
    bool surfaceChanged = false;
    bool surfaceDestroyed = false;
    int surfWidth = 1024;
    int surfHeight = 768;
    bool aspectFill = true;
    jobject globalAssetMgrRef = nullptr;

    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;

    std::atomic<bool> running{false};
    std::atomic<bool> quit{false};
    std::thread gameThread;
};

AndroidBridge& bridge() {
    static AndroidBridge b;
    return b;
}

bool ensureEglContext(AndroidBridge& b) {
    if (b.display != EGL_NO_DISPLAY) return true;
    b.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (b.display == EGL_NO_DISPLAY || !eglInitialize(b.display, nullptr, nullptr)) {
        LOGE("eglInitialize failed");
        return false;
    }
    const EGLint cfgAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 16,
        EGL_NONE
    };
    EGLint numCfg = 0;
    if (!eglChooseConfig(b.display, cfgAttribs, &b.config, 1, &numCfg) || numCfg < 1) {
        LOGE("eglChooseConfig failed");
        return false;
    }
    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    b.context = eglCreateContext(b.display, b.config, EGL_NO_CONTEXT, ctxAttribs);
    if (b.context == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed");
        return false;
    }
    LOGI("EGLDisplay & GLES2 context ready");
    return true;
}

void attachOrUpdateSurface(AndroidBridge& b) {
    std::unique_lock<std::mutex> lk(b.mu);
    while (!b.quit.load(std::memory_order_acquire) &&
           (b.surfaceDestroyed || (!b.pendingWindow && b.surface == EGL_NO_SURFACE))) {
        if (b.surface != EGL_NO_SURFACE && b.surfaceDestroyed) {
            eglMakeCurrent(b.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(b.display, b.surface);
            b.surface = EGL_NO_SURFACE;
            tb::gl1DestroyGles2();
            b.surfaceDestroyed = false;
        }
        b.cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    if (b.quit.load(std::memory_order_acquire)) return;

    if (b.surfaceChanged && b.pendingWindow) {
        if (!ensureEglContext(b)) return;
        if (b.surface != EGL_NO_SURFACE) {
            eglMakeCurrent(b.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(b.display, b.surface);
            b.surface = EGL_NO_SURFACE;
        }
        b.surface = eglCreateWindowSurface(b.display, b.config, b.pendingWindow, nullptr);
        if (b.surface != EGL_NO_SURFACE) {
            eglMakeCurrent(b.display, b.surface, b.surface, b.context);
            eglSwapInterval(b.display, 1);
            tb::gl1ResizeSurface(b.surfWidth, b.surfHeight, b.aspectFill);
            tb::gl1InitGles2();
            LOGI("EGLSurface attached (%dx%d)", b.surfWidth, b.surfHeight);
        } else {
            LOGE("eglCreateWindowSurface failed err=0x%x", eglGetError());
        }
        b.surfaceChanged = false;
    }
}

void androidSwapBuffers() {
    auto& b = bridge();
    {
        std::lock_guard<std::mutex> lk(b.mu);
        if (!b.surfaceChanged && !b.surfaceDestroyed && b.surface != EGL_NO_SURFACE) {
            eglSwapBuffers(b.display, b.surface);
            return;
        }
    }
    attachOrUpdateSurface(b);
    if (b.surface != EGL_NO_SURFACE) {
        eglSwapBuffers(b.display, b.surface);
    }
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeStartGame(
    JNIEnv* env, jobject /*thiz*/,
    jobject assetManager, jstring saveDirJ,
    jint surfW, jint surfH, jboolean aspectFill) {
    auto& b = bridge();
    if (b.running.exchange(true)) return;

    b.globalAssetMgrRef = env->NewGlobalRef(assetManager);
    AAssetManager* mgr = AAssetManager_fromJava(env, b.globalAssetMgrRef);

    const char* sc = env->GetStringUTFChars(saveDirJ, nullptr);
    std::string saveDir(sc ? sc : "");
    env->ReleaseStringUTFChars(saveDirJ, sc);

    {
        std::lock_guard<std::mutex> lk(b.mu);
        b.surfWidth = surfW > 0 ? surfW : 1024;
        b.surfHeight = surfH > 0 ? surfH : 768;
        b.aspectFill = (aspectFill != JNI_FALSE);
    }

    initBootLog(saveDir);
    LOGI("nativeStartGame saveDir=%s surf=%dx%d aspectFill=%d page=%ld",
         saveDir.c_str(), surfW, surfH, aspectFill ? 1 : 0, sysconf(_SC_PAGESIZE));

    b.gameThread = std::thread([mgr, saveDir]() {
        auto& bRef = bridge();
        attachOrUpdateSurface(bRef);

        tb::TbBootOptions opts;
        opts.saveDir = saveDir;
        opts.width = 1024;
        opts.height = 768;
        opts.headlessAudio = false;
        opts.assetManager = mgr;
        opts.assetSubdir = "";
        opts.onSwapBuffers = androidSwapBuffers;
        opts.onLog = [](const char* m) { LOGI("%s", m ? m : ""); };

        if (!tb::tbBoot(opts)) {
            LOGE("tbBoot failed!");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(bRef.mu);
            tb::gl1ResizeSurface(bRef.surfWidth, bRef.surfHeight, bRef.aspectFill);
        }
        LOGI("tbBoot OK (surf=%dx%d) — entering main loop", bRef.surfWidth, bRef.surfHeight);

        while (!bRef.quit.load(std::memory_order_acquire)) {
            if (tb::win32IsPaused()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            attachOrUpdateSurface(bRef);
            if (bRef.quit.load(std::memory_order_acquire)) break;
            if (!tb::tbStepFrame()) break;
        }

        LOGI("Main loop exited — shutting down cleanly");
        tb::tbShutdown();
        if (bRef.display != EGL_NO_DISPLAY) {
            eglMakeCurrent(bRef.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (bRef.surface != EGL_NO_SURFACE) eglDestroySurface(bRef.display, bRef.surface);
            if (bRef.context != EGL_NO_CONTEXT) eglDestroyContext(bRef.display, bRef.context);
            eglTerminate(bRef.display);
            bRef.display = EGL_NO_DISPLAY;
            bRef.surface = EGL_NO_SURFACE;
            bRef.context = EGL_NO_CONTEXT;
        }
    });
    b.gameThread.detach();
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSurfaceCreated(
    JNIEnv* env, jobject /*thiz*/, jobject surface, jint width, jint height) {
    auto& b = bridge();
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    {
        std::lock_guard<std::mutex> lk(b.mu);
        if (b.pendingWindow) ANativeWindow_release(b.pendingWindow);
        b.pendingWindow = win;
        b.surfWidth = width > 0 ? width : 1024;
        b.surfHeight = height > 0 ? height : 768;
        b.surfaceChanged = true;
        b.surfaceDestroyed = false;
    }
    b.cv.notify_all();
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSurfaceChanged(
    JNIEnv* /*env*/, jobject /*thiz*/, jint width, jint height) {
    auto& b = bridge();
    {
        std::lock_guard<std::mutex> lk(b.mu);
        b.surfWidth = width > 0 ? width : 1024;
        b.surfHeight = height > 0 ? height : 768;
        tb::gl1ResizeSurface(b.surfWidth, b.surfHeight, b.aspectFill);
    }
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSurfaceDestroyed(JNIEnv* /*env*/, jobject /*thiz*/) {
    auto& b = bridge();
    {
        std::lock_guard<std::mutex> lk(b.mu);
        if (b.pendingWindow) {
            ANativeWindow_release(b.pendingWindow);
            b.pendingWindow = nullptr;
        }
        b.surfaceDestroyed = true;
    }
    b.cv.notify_all();
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSetPaused(JNIEnv* /*env*/, jobject /*thiz*/, jboolean paused) {
    bool p = (paused != JNI_FALSE);
    tb::win32SetPaused(p);
    tb::audiow32SetPaused(p);
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSetAspectFill(JNIEnv* /*env*/, jobject /*thiz*/, jboolean fill) {
    auto& b = bridge();
    std::lock_guard<std::mutex> lk(b.mu);
    b.aspectFill = (fill != JNI_FALSE);
    tb::gl1ResizeSurface(b.surfWidth, b.surfHeight, b.aspectFill);
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSetHideCursor(JNIEnv* /*env*/, jobject /*thiz*/, jboolean hide) {
    tb::gl1SetHideCursor(hide != JNI_FALSE);
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSendMouseMove(JNIEnv* /*env*/, jobject /*thiz*/, jint gx, jint gy, jint flags) {
    tb::win32PostMouseMove(gx, gy, static_cast<uint32_t>(flags));
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSendMouseButton(JNIEnv* /*env*/, jobject /*thiz*/, jint btn, jboolean down, jint gx, jint gy) {
    tb::win32PostMouseButton(btn, down != JNI_FALSE, gx, gy);
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeTapMouseButton(JNIEnv* /*env*/, jobject /*thiz*/, jint btn, jint gx, jint gy) {
    tb::win32PostMouseTap(btn, gx, gy);
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeSendKey(JNIEnv* /*env*/, jobject /*thiz*/, jint vk, jboolean down, jint ch) {
    tb::win32PostKey(static_cast<uint32_t>(vk), down != JNI_FALSE, static_cast<uint32_t>(ch));
}

JNIEXPORT jlong JNICALL
Java_com_tumblebugs_android_GameActivity_nativeFrameCount(JNIEnv* /*env*/, jobject /*thiz*/) {
    return static_cast<jlong>(tb::win32FrameCount());
}

JNIEXPORT jboolean JNICALL
Java_com_tumblebugs_android_GameActivity_nativeIsInMenu(JNIEnv* /*env*/, jobject /*thiz*/) {
    return tb::tbIsInMenu() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_tumblebugs_android_GameActivity_nativeIsMainMenuVisible(JNIEnv* /*env*/, jobject /*thiz*/) {
    return tb::tbIsMainMenuVisible() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_tumblebugs_android_GameActivity_nativeIsTextInputActive(JNIEnv* /*env*/, jobject /*thiz*/) {
    return tb::tbIsTextInputActive() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeFlushSaves(JNIEnv* /*env*/, jobject /*thiz*/) {
    tb::tbFlushSaves();
}

JNIEXPORT void JNICALL
Java_com_tumblebugs_android_GameActivity_nativeRequestQuit(JNIEnv* /*env*/, jobject /*thiz*/) {
    bridge().quit.store(true, std::memory_order_release);
    tb::tbRequestQuit();
    bridge().cv.notify_all();
}

}  // extern "C"
