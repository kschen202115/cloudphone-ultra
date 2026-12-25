// gles_core.cpp
// -----------------------------------------------------------------------------
// Shared runtime library (libcloudphone_gles_core.so) linked by both
// libEGL_swiftshader.so and libGLESv2_swiftshader.so.
//
// Determines process offload policy (default: mode=all_apps, passthrough only
// for core Android system daemons so Android boots and SystemUI/Launcher render
// cleanly via HWC -> WebGL2 layers).
// -----------------------------------------------------------------------------
#include "gles_state.h"

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <sstream>

#ifdef __ANDROID__
#include <android/log.h>
#define CORE_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "CloudPhoneGlesCore", __VA_ARGS__)
#define CORE_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "CloudPhoneGlesCore", __VA_ARGS__)
#else
#define CORE_LOGI(...) do { std::fprintf(stderr, "[GlesCore] "); std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define CORE_LOGW(...) do { std::fprintf(stderr, "[GlesCore WARN] "); std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

namespace gles {

namespace {

std::string readProcName() {
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    std::string raw;
    if (f) {
        std::getline(f, raw, '\0');
    }
    if (raw.empty()) return "unknown";
    // Strip leading path if binary path (e.g. /system/bin/surfaceflinger -> surfaceflinger)
    size_t slash = raw.rfind('/');
    if (slash != std::string::npos && slash + 1 < raw.size()) {
        return raw.substr(slash + 1);
    }
    return raw;
}

bool startsWith(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

bool isCoreSystemProcess(const std::string& p) {
    if (p == "unknown" || p == "surfaceflinger" || p == "system_server" ||
        p == "bootanimation" || p == "mediaserver" || p == "cameraserver" ||
        p == "drmserver" || p == "zygote" || p == "zygote64" ||
        p == "webview_zygote" || p == "com.android.systemui" ||
        p == "com.android.launcher3" || p == "com.android.settings" ||
        p == "com.android.inputmethod.latin") {
        return true;
    }
    if (startsWith(p, "android.hardware.") || startsWith(p, "vendor.") ||
        startsWith(p, "/system/") || startsWith(p, "/vendor/")) {
        return true;
    }
    return false;
}

bool evaluateOffloadPolicy(const std::string& proc) {
    if (isCoreSystemProcess(proc)) return false;

    // Default policy: mode=all_apps (per user configuration)
    std::string mode = "all_apps";
    std::vector<std::string> allowlist;
    std::vector<std::string> denylist;

    std::ifstream cf(kDefaultGlesConfPath);
    if (cf) {
        std::string line;
        while (std::getline(cf, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (startsWith(line, "mode=")) {
                mode = line.substr(5);
            } else if (startsWith(line, "allow=")) {
                allowlist.push_back(line.substr(6));
            } else if (startsWith(line, "deny=")) {
                denylist.push_back(line.substr(5));
            }
        }
    }

    if (const char* env = ::getenv("CLOUDPHONE_GLES_MODE")) {
        if (*env) mode = env;
    }

    if (mode == "off" || mode == "0") return false;
    for (const auto& d : denylist) {
        if (proc == d) return false;
    }
    if (mode == "allowlist") {
        for (const auto& a : allowlist) {
            if (proc == a) return true;
        }
        return false;
    }
    // mode == "all_apps"
    return true;
}

struct RuntimeSingleton {
    std::mutex mu;
    pid_t cached_pid = -1;
    std::string proc_name = "unknown";
    bool offload = false;
    GlesTransport transport;
    std::atomic<uint32_t> next_ctx_id{1};

    void ensureCurrentPid() {
        pid_t cur = ::getpid();
        if (cur == cached_pid) return;
        std::lock_guard<std::mutex> lk(mu);
        if (cur == cached_pid) return;
        // Re-evaluate after zygote fork: close any inherited socket and check new cmdline
        transport.closeSock();
        proc_name = readProcName();
        offload = evaluateOffloadPolicy(proc_name);
        cached_pid = cur;
        CORE_LOGI("init pid=%d proc=%s mode=%s", static_cast<int>(cur), proc_name.c_str(),
                  offload ? "WEBGL2_OFFLOAD" : "SYSTEM_PASSTHROUGH");
    }
};

RuntimeSingleton& runtime() {
    static RuntimeSingleton inst;
    inst.ensureCurrentPid();
    return inst;
}

thread_local ContextState* tls_current_ctx = nullptr;

}  // namespace

CP_GLES_API bool isProcessOffloaded() { return runtime().offload; }
CP_GLES_API const std::string& currentProcessName() { return runtime().proc_name; }
CP_GLES_API GlesTransport& getTransport() { return runtime().transport; }
CP_GLES_API ContextState* getCurrentContext() { return tls_current_ctx; }
CP_GLES_API void setCurrentContext(ContextState* ctx) { tls_current_ctx = ctx; }
CP_GLES_API uint32_t allocContextId() {
    return runtime().next_ctx_id.fetch_add(1, std::memory_order_relaxed);
}

CP_GLES_API void logDiag(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    CORE_LOGW("%s", buf);
    if (runtime().offload && runtime().transport.isConnected()) {
        ContextState* ctx = tls_current_ctx;
        runtime().transport.sendDiagnostic(ctx ? ctx->id : 0, std::string(buf));
    }
}

}  // namespace gles
