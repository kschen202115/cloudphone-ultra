// egl_shim.cpp
// -----------------------------------------------------------------------------
// Drop-in vendor libEGL wrapper for Redroid 12 (64-bit & 32-bit).
//
// - System processes (surfaceflinger, systemui, launcher, etc.):
//     Zero-overhead passthrough to stock SwiftShader libEGL (*_stock.so).
// - All third-party apps / games (mode=all_apps):
//     Pure Remote GLES -> Browser WebGL2 offload (ZERO SwiftShader execution,
//     ZERO silent CPU fallback).
// -----------------------------------------------------------------------------
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "gles_state.h"

#define EGL_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

#if defined(__aarch64__) || defined(__x86_64__)
constexpr const char* kStockEglPaths[] = {
    "/vendor/lib64/egl/libGLESv2_angle_stock.so",
    "/vendor/lib64/egl/libEGL_swiftshader_stock.so",
    "/vendor/lib64/egl/libEGL_emulation_stock.so",
};
#else
constexpr const char* kStockEglPaths[] = {
    "/vendor/lib/egl/libGLESv2_angle_stock.so",
    "/vendor/lib/egl/libEGL_swiftshader_stock.so",
    "/vendor/lib/egl/libEGL_emulation_stock.so",
};
#endif

void* loadStockEgl() {
    static void* handle = []() -> void* {
        if (const char* env = ::getenv("CLOUDPHONE_STOCK_EGL")) {
            if (*env) {
                if (void* h = ::dlopen(env, RTLD_NOW | RTLD_LOCAL)) return h;
            }
        }
        for (const char* p : kStockEglPaths) {
            if (void* h = ::dlopen(p, RTLD_NOW | RTLD_LOCAL)) return h;
        }
        return nullptr;
    }();
    return handle;
}

template <typename Fn>
Fn resolveStock(const char* sym) {
    void* h = loadStockEgl();
    if (!h) return nullptr;
    // Direct symbol (SwiftShader / emulation)
    if (void* p = ::dlsym(h, sym)) return reinterpret_cast<Fn>(p);
    // ANGLE exports EGL_<Name> inside libGLESv2_angle_stock.so (e.g. eglSwapBuffers -> EGL_SwapBuffers)
    if (sym[0] == 'e' && sym[1] == 'g' && sym[2] == 'l') {
        std::string angle_sym = std::string("EGL_") + (sym + 3);
        if (void* p = ::dlsym(h, angle_sym.c_str())) return reinterpret_cast<Fn>(p);
    }
    return nullptr;
}

struct MinNativeWindow {
    uint32_t magic;
    uint32_t version;
    void* reserved[4];
    void (*incRef)(void*);
    void (*decRef)(void*);
    uint32_t flags;
    int minSwapInterval;
    int maxSwapInterval;
    float xdpi;
    float ydpi;
    intptr_t oem[4];
    int (*setSwapInterval)(void*, int);
    int (*dequeueBuffer_DEPRECATED)(void*, void**);
    int (*lockBuffer_DEPRECATED)(void*, void*);
    int (*queueBuffer_DEPRECATED)(void*, void*);
    int (*query)(const void*, int, int*);
    int (*perform)(void*, int, ...);
};

constexpr uint32_t kNativeWindowMagic = 0x5f77696eu;  // ANDROID_NATIVE_MAKE_CONSTANT('_','w','i','n')

// Query real ANativeWindow dimensions via Android LL-NDK libnativewindow.so
// (accessible from vendor linker namespace in Android 12) with direct vtable fallback.
void queryNativeWindowSize(EGLNativeWindowType win, uint32_t& w, uint32_t& h) {
    w = 720;
    h = 1280;
    if (!win) return;

    using GetDimFn = int32_t (*)(void*);
    static auto loadSym = [](const char* sym) -> GetDimFn {
        if (void* p = ::dlsym(RTLD_DEFAULT, sym)) return reinterpret_cast<GetDimFn>(p);
        static void* lib_nw = ::dlopen("libnativewindow.so", RTLD_LAZY | RTLD_LOCAL);
        if (lib_nw) {
            if (void* p = ::dlsym(lib_nw, sym)) return reinterpret_cast<GetDimFn>(p);
        }
        static void* lib_and = ::dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
        if (lib_and) {
            if (void* p = ::dlsym(lib_and, sym)) return reinterpret_cast<GetDimFn>(p);
        }
        return nullptr;
    };
    static GetDimFn fn_w = loadSym("ANativeWindow_getWidth");
    static GetDimFn fn_h = loadSym("ANativeWindow_getHeight");

    int32_t nw_w = 0, nw_h = 0;
    if (fn_w && fn_h) {
        nw_w = fn_w(reinterpret_cast<void*>(win));
        nw_h = fn_h(reinterpret_cast<void*>(win));
        if (nw_w > 0 && nw_h > 0 && nw_w <= 8192 && nw_h <= 8192) {
            w = static_cast<uint32_t>(nw_w);
            h = static_cast<uint32_t>(nw_h);
            return;
        }
    }

    auto* nw = reinterpret_cast<const MinNativeWindow*>(win);
    if (nw->magic == kNativeWindowMagic && nw->query) {
        int qw = 0, qh = 0;
        // NATIVE_WINDOW_DEFAULT_WIDTH = 6, NATIVE_WINDOW_DEFAULT_HEIGHT = 7
        if (nw->query(nw, 6, &qw) == 0 && nw->query(nw, 7, &qh) == 0 &&
            qw > 0 && qh > 0 && qw <= 8192 && qh <= 8192) {
            w = static_cast<uint32_t>(qw);
            h = static_cast<uint32_t>(qh);
            return;
        }
        // NATIVE_WINDOW_WIDTH = 0, NATIVE_WINDOW_HEIGHT = 1
        if (nw->query(nw, 0, &qw) == 0 && nw->query(nw, 1, &qh) == 0 &&
            qw > 0 && qh > 0 && qw <= 8192 && qh <= 8192) {
            w = static_cast<uint32_t>(qw);
            h = static_cast<uint32_t>(qh);
            return;
        }
    }

    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        gles::logDiag("queryNativeWindowSize fallback 720x1280: win=%p fn_w=%p nw=(%d,%d) magic=0x%x",
                      win, reinterpret_cast<void*>(fn_w), nw_w, nw_h, nw->magic);
    }
}

struct VirtualSurface {
    uint32_t id = 0;
    bool is_pbuffer = false;
    EGLNativeWindowType win = nullptr;
    uint32_t width = 720;
    uint32_t height = 1280;
    int swap_interval = 1;
    std::chrono::steady_clock::time_point last_swap{};
};

struct VirtualEgl {
    std::mutex mu;
    bool initialized = false;
    std::atomic<uint32_t> next_surface_id{1};
    std::unordered_map<EGLSurface, std::unique_ptr<VirtualSurface>> surfaces;
    std::unordered_map<EGLContext, std::unique_ptr<gles::ContextState>> contexts;
    EGLDisplay fake_display = reinterpret_cast<EGLDisplay>(0x1001);
    EGLConfig fake_config = reinterpret_cast<EGLConfig>(0x2001);
};

VirtualEgl& vegl() {
    static VirtualEgl inst;
    return inst;
}

thread_local EGLint tls_egl_error = EGL_SUCCESS;
thread_local EGLSurface tls_draw_surface = EGL_NO_SURFACE;
thread_local EGLSurface tls_read_surface = EGL_NO_SURFACE;
thread_local EGLContext tls_egl_ctx = EGL_NO_CONTEXT;
thread_local EGLenum tls_bound_api = EGL_OPENGL_ES_API;

}  // namespace

EGL_EXPORT EGLint eglGetError(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLint (*)(void)>("eglGetError");
        return fn ? fn() : EGL_SUCCESS;
    }
    EGLint e = tls_egl_error;
    tls_egl_error = EGL_SUCCESS;
    return e;
}

EGL_EXPORT EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLDisplay (*)(EGLNativeDisplayType)>("eglGetDisplay");
        return fn ? fn(display_id) : EGL_NO_DISPLAY;
    }
    return vegl().fake_display;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplay(EGLenum platform, void* native_display,
                                            const EGLAttrib* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLDisplay (*)(EGLenum, void*, const EGLAttrib*)>(
            "eglGetPlatformDisplay");
        return fn ? fn(platform, native_display, attrib_list) : EGL_NO_DISPLAY;
    }
    (void)platform;
    (void)native_display;
    (void)attrib_list;
    return vegl().fake_display;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void* native_display,
                                               const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLDisplay (*)(EGLenum, void*, const EGLint*)>(
            "eglGetPlatformDisplayEXT");
        return fn ? fn(platform, native_display, attrib_list) : EGL_NO_DISPLAY;
    }
    (void)platform;
    (void)native_display;
    (void)attrib_list;
    return vegl().fake_display;
}

EGL_EXPORT EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config,
                                                        void* native_window,
                                                        const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLint*)>(
            "eglCreatePlatformWindowSurfaceEXT");
        return fn ? fn(dpy, config, native_window, attrib_list) : EGL_NO_SURFACE;
    }
    return eglCreateWindowSurface(dpy, config, reinterpret_cast<EGLNativeWindowType>(native_window), attrib_list);
}

EGL_EXPORT EGLSurface eglCreatePlatformPixmapSurfaceEXT(EGLDisplay dpy, EGLConfig config,
                                                        void* native_pixmap,
                                                        const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLint*)>(
            "eglCreatePlatformPixmapSurfaceEXT");
        return fn ? fn(dpy, config, native_pixmap, attrib_list) : EGL_NO_SURFACE;
    }
    (void)dpy; (void)config; (void)native_pixmap; (void)attrib_list;
    return EGL_NO_SURFACE;
}

EGL_EXPORT EGLBoolean eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*)>("eglInitialize");
        return fn ? fn(dpy, major, minor) : EGL_FALSE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    vegl().initialized = true;
    if (!gles::getTransport().connectIfNeeded(gles::currentProcessName())) {
        gles::logDiag("eglInitialize: cannot connect to %s (no SwiftShader fallback)",
                      gles::kDefaultGlesSockPath);
    }
    if (major) *major = 1;
    if (minor) *minor = 5;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglTerminate(EGLDisplay dpy) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay)>("eglTerminate");
        return fn ? fn(dpy) : EGL_FALSE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    vegl().initialized = false;
    return EGL_TRUE;
}

EGL_EXPORT const char* eglQueryString(EGLDisplay dpy, EGLint name) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<const char* (*)(EGLDisplay, EGLint)>("eglQueryString");
        return fn ? fn(dpy, name) : "";
    }
    switch (name) {
        case EGL_VENDOR: return "CloudPhone WebGL2 Offload";
        case EGL_VERSION: return "1.5 CloudPhone-WebGL2";
        case EGL_CLIENT_APIS: return "OpenGL_ES";
        case EGL_EXTENSIONS:
            return "EGL_KHR_create_context EGL_KHR_surfaceless_context "
                   "EGL_KHR_fence_sync EGL_KHR_wait_sync EGL_ANDROID_presentation_time";
        default: return "";
    }
}

EGL_EXPORT EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig* configs, EGLint config_size,
                                    EGLint* num_config) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLConfig*, EGLint, EGLint*)>(
            "eglGetConfigs");
        return fn ? fn(dpy, configs, config_size, num_config) : EGL_FALSE;
    }
    if (configs && config_size >= 1) configs[0] = vegl().fake_config;
    if (num_config) *num_config = 1;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs,
                                      EGLint config_size, EGLint* num_config) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint,
                                                     EGLint*)>("eglChooseConfig");
        return fn ? fn(dpy, attrib_list, configs, config_size, num_config) : EGL_FALSE;
    }
    (void)attrib_list;
    if (configs && config_size >= 1) configs[0] = vegl().fake_config;
    if (num_config) *num_config = 1;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute,
                                         EGLint* value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLConfig, EGLint, EGLint*)>(
            "eglGetConfigAttrib");
        return fn ? fn(dpy, config, attribute, value) : EGL_FALSE;
    }
    if (!value) return EGL_FALSE;
    switch (attribute) {
        case EGL_BUFFER_SIZE: *value = 32; break;
        case EGL_RED_SIZE: *value = 8; break;
        case EGL_GREEN_SIZE: *value = 8; break;
        case EGL_BLUE_SIZE: *value = 8; break;
        case EGL_ALPHA_SIZE: *value = 8; break;
        case EGL_DEPTH_SIZE: *value = 24; break;
        case EGL_STENCIL_SIZE: *value = 8; break;
        case EGL_CONFIG_CAVEAT: *value = EGL_NONE; break;
        case EGL_CONFIG_ID: *value = 1; break;
        case EGL_MAX_PBUFFER_HEIGHT: *value = 4096; break;
        case EGL_MAX_PBUFFER_WIDTH: *value = 4096; break;
        case EGL_MAX_PBUFFER_PIXELS: *value = 4096 * 4096; break;
        case EGL_NATIVE_RENDERABLE: *value = EGL_TRUE; break;
        case EGL_NATIVE_VISUAL_ID: *value = 1; break;  // HAL_PIXEL_FORMAT_RGBA_8888
        case EGL_NATIVE_VISUAL_TYPE: *value = EGL_NONE; break;
        case EGL_SAMPLES: *value = 0; break;
        case EGL_SAMPLE_BUFFERS: *value = 0; break;
        case EGL_SURFACE_TYPE: *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; break;
        case EGL_TRANSPARENT_TYPE: *value = EGL_NONE; break;
        case EGL_RENDERABLE_TYPE: *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT; break;
        case EGL_CONFORMANT: *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT; break;
        case EGL_MIN_SWAP_INTERVAL: *value = 0; break;
        case EGL_MAX_SWAP_INTERVAL: *value = 4; break;
        case EGL_COLOR_BUFFER_TYPE: *value = EGL_RGB_BUFFER; break;
        case EGL_LUMINANCE_SIZE: *value = 0; break;
        case EGL_ALPHA_MASK_SIZE: *value = 0; break;
        case EGL_BIND_TO_TEXTURE_RGB: *value = EGL_TRUE; break;
        case EGL_BIND_TO_TEXTURE_RGBA: *value = EGL_TRUE; break;
        default: *value = 0; break;
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                             EGLNativeWindowType win, const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativeWindowType,
                                                     const EGLint*)>("eglCreateWindowSurface");
        if (!fn) return EGL_NO_SURFACE;
        EGLSurface s = fn(dpy, config, win, attrib_list);
        if (s == EGL_NO_SURFACE && win) {
            // If Android libEGL pre-connected NATIVE_WINDOW_API_EGL (1), disconnect once and retry
            // so ANGLE's Vulkan surface can connect cleanly.
            auto* nw = reinterpret_cast<MinNativeWindow*>(win);
            if (nw->perform) {
                nw->perform(nw, 14 /* NATIVE_WINDOW_API_DISCONNECT */, 1 /* NATIVE_WINDOW_API_EGL */);
                s = fn(dpy, config, win, attrib_list);
            }
        }
        return s;
    }
    (void)attrib_list;
    auto surf = std::make_unique<VirtualSurface>();
    surf->id = vegl().next_surface_id.fetch_add(1, std::memory_order_relaxed);
    surf->is_pbuffer = false;
    surf->win = win;
    queryNativeWindowSize(win, surf->width, surf->height);
    EGLSurface handle = reinterpret_cast<EGLSurface>(surf.get());
    std::lock_guard<std::mutex> lk(vegl().mu);
    vegl().surfaces[handle] = std::move(surf);
    return handle;
}

EGL_EXPORT EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config,
                                              const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint*)>(
            "eglCreatePbufferSurface");
        return fn ? fn(dpy, config, attrib_list) : EGL_NO_SURFACE;
    }
    auto surf = std::make_unique<VirtualSurface>();
    surf->id = vegl().next_surface_id.fetch_add(1, std::memory_order_relaxed);
    surf->is_pbuffer = true;
    surf->width = 64;
    surf->height = 64;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0)
                surf->width = static_cast<uint32_t>(attrib_list[i + 1]);
            else if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0)
                surf->height = static_cast<uint32_t>(attrib_list[i + 1]);
        }
    }
    EGLSurface handle = reinterpret_cast<EGLSurface>(surf.get());
    std::lock_guard<std::mutex> lk(vegl().mu);
    vegl().surfaces[handle] = std::move(surf);
    return handle;
}

EGL_EXPORT EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface)>("eglDestroySurface");
        return fn ? fn(dpy, surface) : EGL_FALSE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    vegl().surfaces.erase(surface);
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute,
                                      EGLint* value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint*)>(
            "eglQuerySurface");
        return fn ? fn(dpy, surface, attribute, value) : EGL_FALSE;
    }
    if (!value) return EGL_FALSE;
    std::lock_guard<std::mutex> lk(vegl().mu);
    auto it = vegl().surfaces.find(surface);
    if (it == vegl().surfaces.end()) return EGL_FALSE;
    auto* s = it->second.get();
    if (!s->is_pbuffer && s->win) queryNativeWindowSize(s->win, s->width, s->height);
    switch (attribute) {
        case EGL_WIDTH: *value = static_cast<EGLint>(s->width); break;
        case EGL_HEIGHT: *value = static_cast<EGLint>(s->height); break;
        case EGL_CONFIG_ID: *value = 1; break;
        case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
        case EGL_SWAP_BEHAVIOR: *value = EGL_BUFFER_DESTROYED; break;
        default: *value = 0; break;
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglBindAPI(EGLenum api) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLenum)>("eglBindAPI");
        return fn ? fn(api) : EGL_FALSE;
    }
    tls_bound_api = api;
    return EGL_TRUE;
}

EGL_EXPORT EGLenum eglQueryAPI(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLenum (*)(void)>("eglQueryAPI");
        return fn ? fn() : EGL_OPENGL_ES_API;
    }
    return tls_bound_api;
}

EGL_EXPORT EGLBoolean eglWaitClient(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(void)>("eglWaitClient");
        return fn ? fn() : EGL_TRUE;
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglWaitGL(void) { return eglWaitClient(); }
EGL_EXPORT EGLBoolean eglWaitNative(EGLint engine) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLint)>("eglWaitNative");
        return fn ? fn(engine) : EGL_TRUE;
    }
    (void)engine;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglReleaseThread(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(void)>("eglReleaseThread");
        return fn ? fn() : EGL_TRUE;
    }
    gles::setCurrentContext(nullptr);
    tls_egl_ctx = EGL_NO_CONTEXT;
    tls_draw_surface = EGL_NO_SURFACE;
    tls_read_surface = EGL_NO_SURFACE;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute,
                                       EGLint value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint)>(
            "eglSurfaceAttrib");
        return fn ? fn(dpy, surface, attribute, value) : EGL_FALSE;
    }
    (void)dpy; (void)surface; (void)attribute; (void)value;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLint)>("eglSwapInterval");
        return fn ? fn(dpy, interval) : EGL_FALSE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    auto it = vegl().surfaces.find(tls_draw_surface);
    if (it != vegl().surfaces.end()) it->second->swap_interval = interval;
    return EGL_TRUE;
}

EGL_EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                                       const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLContext (*)(EGLDisplay, EGLConfig, EGLContext,
                                                     const EGLint*)>("eglCreateContext");
        return fn ? fn(dpy, config, share_context, attrib_list) : EGL_NO_CONTEXT;
    }
    int version = 2;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_CLIENT_VERSION) version = attrib_list[i + 1];
        }
    }
    auto ctx = std::make_unique<gles::ContextState>();
    ctx->id = gles::allocContextId();
    ctx->client_version = version;

    std::lock_guard<std::mutex> lk(vegl().mu);
    if (share_context != EGL_NO_CONTEXT) {
        auto sit = vegl().contexts.find(share_context);
        if (sit != vegl().contexts.end()) ctx->share = sit->second->share;
    }
    if (!ctx->share) ctx->share = std::make_shared<gles::ShareGroup>();

    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_CREATE_CONTEXT);
    cw.u32(ctx->id);
    cw.u32(static_cast<uint32_t>(version));

    EGLContext handle = reinterpret_cast<EGLContext>(ctx.get());
    vegl().contexts[handle] = std::move(ctx);
    return handle;
}

EGL_EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext context) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLContext)>("eglDestroyContext");
        return fn ? fn(dpy, context) : EGL_FALSE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    auto it = vegl().contexts.find(context);
    if (it != vegl().contexts.end()) {
        auto* c = it->second.get();
        if (gles::getCurrentContext() == c) gles::setCurrentContext(nullptr);
        gles::CmdWriter cw(c->cmd_buf);
        cw.op(gles::OP_DESTROY_CONTEXT);
        cw.u32(c->id);
        gles::getTransport().sendCommandBatch(c->id, c->frame_seq, false, c->cmd_buf);
        vegl().contexts.erase(it);
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read,
                                     EGLContext context) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface,
                                                     EGLContext)>("eglMakeCurrent");
        return fn ? fn(dpy, draw, read, context) : EGL_FALSE;
    }
    // Always flush the outgoing context's command buffer before unbinding/switching
    // so shared-context uploads (Unity AsyncUploadManager / worker threads) are
    // immediately delivered to the browser.
    if (auto* prev_ctx = gles::getCurrentContext()) {
        if (!prev_ctx->cmd_buf.empty()) {
            gles::getTransport().sendCommandBatch(prev_ctx->id, prev_ctx->frame_seq, false,
                                                  prev_ctx->cmd_buf);
            prev_ctx->cmd_buf.clear();
        }
    }
    if (context == EGL_NO_CONTEXT) {
        gles::setCurrentContext(nullptr);
        tls_egl_ctx = EGL_NO_CONTEXT;
        tls_draw_surface = EGL_NO_SURFACE;
        tls_read_surface = EGL_NO_SURFACE;
        return EGL_TRUE;
    }
    std::lock_guard<std::mutex> lk(vegl().mu);
    auto cit = vegl().contexts.find(context);
    if (cit == vegl().contexts.end()) {
        tls_egl_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    gles::ContextState* ctx = cit->second.get();
    uint32_t w = ctx->surface_w, h = ctx->surface_h;
    auto sit = vegl().surfaces.find(draw);
    if (sit != vegl().surfaces.end()) {
        if (!sit->second->is_pbuffer && sit->second->win) {
            queryNativeWindowSize(sit->second->win, sit->second->width, sit->second->height);
        }
        w = sit->second->width;
        h = sit->second->height;
        ctx->draw_surface_id = sit->second->id;
    }
    ctx->surface_w = w;
    ctx->surface_h = h;
    ctx->viewport[2] = static_cast<int32_t>(w);
    ctx->viewport[3] = static_cast<int32_t>(h);
    ctx->scissor[2] = static_cast<int32_t>(w);
    ctx->scissor[3] = static_cast<int32_t>(h);

    gles::CmdWriter cw(ctx->cmd_buf);
    cw.op(gles::OP_MAKE_CURRENT);
    cw.u32(ctx->id);
    cw.u32(w);
    cw.u32(h);

    gles::setCurrentContext(ctx);
    tls_egl_ctx = context;
    tls_draw_surface = draw;
    tls_read_surface = read;
    return EGL_TRUE;
}

EGL_EXPORT EGLContext eglGetCurrentContext(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLContext (*)(void)>("eglGetCurrentContext");
        return fn ? fn() : EGL_NO_CONTEXT;
    }
    return tls_egl_ctx;
}

EGL_EXPORT EGLSurface eglGetCurrentSurface(EGLint readdraw) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLint)>("eglGetCurrentSurface");
        return fn ? fn(readdraw) : EGL_NO_SURFACE;
    }
    return (readdraw == EGL_READ) ? tls_read_surface : tls_draw_surface;
}

EGL_EXPORT EGLDisplay eglGetCurrentDisplay(void) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLDisplay (*)(void)>("eglGetCurrentDisplay");
        return fn ? fn() : EGL_NO_DISPLAY;
    }
    return tls_egl_ctx != EGL_NO_CONTEXT ? vegl().fake_display : EGL_NO_DISPLAY;
}

EGL_EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext context, EGLint attribute,
                                      EGLint* value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLContext, EGLint, EGLint*)>(
            "eglQueryContext");
        return fn ? fn(dpy, context, attribute, value) : EGL_FALSE;
    }
    if (!value) return EGL_FALSE;
    std::lock_guard<std::mutex> lk(vegl().mu);
    auto it = vegl().contexts.find(context);
    if (it == vegl().contexts.end()) return EGL_FALSE;
    switch (attribute) {
        case EGL_CONFIG_ID: *value = 1; break;
        case EGL_CONTEXT_CLIENT_TYPE: *value = EGL_OPENGL_ES_API; break;
        case EGL_CONTEXT_CLIENT_VERSION: *value = it->second->client_version; break;
        case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
        default: *value = 0; break;
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface)>("eglSwapBuffers");
        return fn ? fn(dpy, surface) : EGL_FALSE;
    }
    gles::ContextState* ctx = gles::getCurrentContext();
    if (!ctx) return EGL_FALSE;

    uint32_t w = ctx->surface_w;
    uint32_t h = ctx->surface_h;
    int swap_interval = 1;
    std::chrono::steady_clock::time_point prev_swap{};
    {
        std::lock_guard<std::mutex> lk(vegl().mu);
        auto it = vegl().surfaces.find(surface);
        if (it != vegl().surfaces.end()) {
            auto* s = it->second.get();
            if (!s->is_pbuffer && s->win) queryNativeWindowSize(s->win, s->width, s->height);
            w = s->width;
            h = s->height;
            swap_interval = s->swap_interval;
            prev_swap = s->last_swap;
            s->last_swap = std::chrono::steady_clock::now();
        }
    }

    auto& transport = gles::getTransport();
    if (!transport.isConnected()) {
        transport.connectIfNeeded(gles::currentProcessName());
    }
    if (w != ctx->surface_w || h != ctx->surface_h) {
        gles::CmdWriter rw(ctx->cmd_buf);
        rw.op(gles::OP_SURFACE_RESIZE);
        rw.u32(w);
        rw.u32(h);
    }
    ctx->flushSwap(transport, w, h);

    // Pace to ~60Hz when swap_interval >= 1 so unthrottled games don't spin CPU at 1000fps
    if (swap_interval >= 1 && prev_swap.time_since_epoch().count() > 0) {
        auto target = prev_swap + std::chrono::microseconds(16667 * swap_interval);
        auto now = std::chrono::steady_clock::now();
        if (now < target) {
            std::this_thread::sleep_until(target);
        }
    }
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface,
                                                  EGLint* rects, EGLint n_rects) {
    (void)rects; (void)n_rects;
    return eglSwapBuffers(dpy, surface);
}

EGL_EXPORT EGLBoolean eglPresentationTimeANDROID(EGLDisplay dpy, EGLSurface surface,
                                                 EGLnsecsANDROID time) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLnsecsANDROID)>(
            "eglPresentationTimeANDROID");
        return fn ? fn(dpy, surface, time) : EGL_TRUE;
    }
    (void)dpy; (void)surface; (void)time;
    return EGL_TRUE;
}

EGL_EXPORT EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint*)>(
            "eglCreateSyncKHR");
        return fn ? fn(dpy, type, attrib_list) : EGL_NO_SYNC_KHR;
    }
    (void)dpy; (void)type; (void)attrib_list;
    return reinterpret_cast<EGLSyncKHR>(0x3001);
}

EGL_EXPORT EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSyncKHR)>("eglDestroySyncKHR");
        return fn ? fn(dpy, sync) : EGL_TRUE;
    }
    (void)dpy; (void)sync;
    return EGL_TRUE;
}

EGL_EXPORT EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags,
                                       EGLTimeKHR timeout) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint, EGLTimeKHR)>(
            "eglClientWaitSyncKHR");
        return fn ? fn(dpy, sync, flags, timeout) : EGL_CONDITION_SATISFIED_KHR;
    }
    (void)dpy; (void)sync; (void)flags; (void)timeout;
    return EGL_CONDITION_SATISFIED_KHR;
}

// ---- EGL 1.5 & Android extension passthroughs required by libhwui / SurfaceFlinger ----
EGL_EXPORT EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
                                                     void* native_window,
                                                     const EGLAttrib* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLAttrib*)>(
            "eglCreatePlatformWindowSurface");
        return fn ? fn(dpy, config, native_window, attrib_list) : EGL_NO_SURFACE;
    }
    return eglCreateWindowSurface(dpy, config, reinterpret_cast<EGLNativeWindowType>(native_window), nullptr);
}

EGL_EXPORT EGLSurface eglCreatePlatformPixmapSurface(EGLDisplay dpy, EGLConfig config,
                                                     void* native_pixmap,
                                                     const EGLAttrib* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, void*, const EGLAttrib*)>(
            "eglCreatePlatformPixmapSurface");
        return fn ? fn(dpy, config, native_pixmap, attrib_list) : EGL_NO_SURFACE;
    }
    (void)dpy; (void)config; (void)native_pixmap; (void)attrib_list;
    return EGL_NO_SURFACE;
}

EGL_EXPORT EGLSurface eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                             EGLNativePixmapType pixmap, const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint*)>(
            "eglCreatePixmapSurface");
        return fn ? fn(dpy, config, pixmap, attrib_list) : EGL_NO_SURFACE;
    }
    (void)dpy; (void)config; (void)pixmap; (void)attrib_list;
    return EGL_NO_SURFACE;
}

EGL_EXPORT EGLSurface eglCreatePbufferFromClientBuffer(EGLDisplay dpy, EGLenum buftype,
                                                       EGLClientBuffer buffer, EGLConfig config,
                                                       const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSurface (*)(EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint*)>(
            "eglCreatePbufferFromClientBuffer");
        return fn ? fn(dpy, buftype, buffer, config, attrib_list) : EGL_NO_SURFACE;
    }
    (void)dpy; (void)buftype; (void)buffer; (void)config; (void)attrib_list;
    return EGL_NO_SURFACE;
}

EGL_EXPORT EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLNativePixmapType)>("eglCopyBuffers");
        return fn ? fn(dpy, surface, target) : EGL_FALSE;
    }
    (void)dpy; (void)surface; (void)target;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglBindTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint)>("eglBindTexImage");
        return fn ? fn(dpy, surface, buffer) : EGL_FALSE;
    }
    (void)dpy; (void)surface; (void)buffer;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint)>("eglReleaseTexImage");
        return fn ? fn(dpy, surface, buffer) : EGL_FALSE;
    }
    (void)dpy; (void)surface; (void)buffer;
    return EGL_TRUE;
}

EGL_EXPORT EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLSync (*)(EGLDisplay, EGLenum, const EGLAttrib*)>("eglCreateSync");
        return fn ? fn(dpy, type, attrib_list) : EGL_NO_SYNC;
    }
    (void)dpy; (void)type; (void)attrib_list;
    return reinterpret_cast<EGLSync>(0x3001);
}

EGL_EXPORT EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSync)>("eglDestroySync");
        return fn ? fn(dpy, sync) : EGL_TRUE;
    }
    (void)dpy; (void)sync;
    return EGL_TRUE;
}

EGL_EXPORT EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLint (*)(EGLDisplay, EGLSync, EGLint, EGLTime)>("eglClientWaitSync");
        return fn ? fn(dpy, sync, flags, timeout) : EGL_CONDITION_SATISFIED;
    }
    (void)dpy; (void)sync; (void)flags; (void)timeout;
    return EGL_CONDITION_SATISFIED;
}

EGL_EXPORT EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSync, EGLint)>("eglWaitSync");
        return fn ? fn(dpy, sync, flags) : EGL_TRUE;
    }
    (void)dpy; (void)sync; (void)flags;
    return EGL_TRUE;
}

EGL_EXPORT EGLint eglWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint)>("eglWaitSyncKHR");
        return fn ? fn(dpy, sync, flags) : EGL_TRUE;
    }
    (void)dpy; (void)sync; (void)flags;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSignalSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLenum mode) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSyncKHR, EGLenum)>("eglSignalSyncKHR");
        return fn ? fn(dpy, sync, mode) : EGL_TRUE;
    }
    (void)dpy; (void)sync; (void)mode;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib* value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSync, EGLint, EGLAttrib*)>("eglGetSyncAttrib");
        return fn ? fn(dpy, sync, attribute, value) : EGL_FALSE;
    }
    (void)dpy; (void)sync; (void)attribute;
    if (value) *value = EGL_SIGNALED;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint attribute, EGLint* value) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLSyncKHR, EGLint, EGLint*)>("eglGetSyncAttribKHR");
        return fn ? fn(dpy, sync, attribute, value) : EGL_FALSE;
    }
    (void)dpy; (void)sync; (void)attribute;
    if (value) *value = EGL_SIGNALED_KHR;
    return EGL_TRUE;
}

EGL_EXPORT EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                                   EGLClientBuffer buffer, const EGLAttrib* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLImage (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLAttrib*)>("eglCreateImage");
        return fn ? fn(dpy, ctx, target, buffer, attrib_list) : EGL_NO_IMAGE;
    }
    (void)dpy; (void)ctx; (void)target; (void)buffer; (void)attrib_list;
    return EGL_NO_IMAGE;
}

EGL_EXPORT EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLImage)>("eglDestroyImage");
        return fn ? fn(dpy, image) : EGL_TRUE;
    }
    (void)dpy; (void)image;
    return EGL_TRUE;
}

EGL_EXPORT EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                                         EGLClientBuffer buffer, const EGLint* attrib_list) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint*)>("eglCreateImageKHR");
        return fn ? fn(dpy, ctx, target, buffer, attrib_list) : EGL_NO_IMAGE_KHR;
    }
    (void)dpy; (void)ctx; (void)target; (void)buffer; (void)attrib_list;
    return EGL_NO_IMAGE_KHR;
}

EGL_EXPORT EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR image) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLBoolean (*)(EGLDisplay, EGLImageKHR)>("eglDestroyImageKHR");
        return fn ? fn(dpy, image) : EGL_TRUE;
    }
    (void)dpy; (void)image;
    return EGL_TRUE;
}

EGL_EXPORT EGLint eglDupNativeFenceFDANDROID(EGLDisplay dpy, EGLSyncKHR sync) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLint (*)(EGLDisplay, EGLSyncKHR)>("eglDupNativeFenceFDANDROID");
        return fn ? fn(dpy, sync) : EGL_NO_NATIVE_FENCE_FD_ANDROID;
    }
    (void)dpy; (void)sync;
    return EGL_NO_NATIVE_FENCE_FD_ANDROID;
}

EGL_EXPORT EGLClientBuffer eglGetNativeClientBufferANDROID(const struct AHardwareBuffer* buffer) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<EGLClientBuffer (*)(const struct AHardwareBuffer*)>("eglGetNativeClientBufferANDROID");
        return fn ? fn(buffer) : nullptr;
    }
    (void)buffer;
    return nullptr;
}

EGL_EXPORT void eglSetBlobCacheFuncsANDROID(EGLDisplay dpy, EGLSetBlobFuncANDROID set,
                                            EGLGetBlobFuncANDROID get) {
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<void (*)(EGLDisplay, EGLSetBlobFuncANDROID, EGLGetBlobFuncANDROID)>("eglSetBlobCacheFuncsANDROID");
        if (fn) fn(dpy, set, get);
    }
    (void)dpy; (void)set; (void)get;
}

EGL_EXPORT __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* procname) {
    if (!procname) return nullptr;
    if (!gles::isProcessOffloaded()) {
        static auto fn = resolveStock<__eglMustCastToProperFunctionPointerType (*)(const char*)>(
            "eglGetProcAddress");
        return fn ? fn(procname) : nullptr;
    }
    if (std::strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglSwapBuffersWithDamageKHR);
    if (std::strcmp(procname, "eglPresentationTimeANDROID") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglPresentationTimeANDROID);
    if (std::strcmp(procname, "eglCreateSyncKHR") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglCreateSyncKHR);
    if (std::strcmp(procname, "eglDestroySyncKHR") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglDestroySyncKHR);
    if (std::strcmp(procname, "eglClientWaitSyncKHR") == 0)
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglClientWaitSyncKHR);
    // Look up GLES symbols from already-loaded libGLESv2 shim
    if (void* sym = ::dlsym(RTLD_DEFAULT, procname)) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(sym);
    }
    return nullptr;
}
