FROM redroid/redroid:12.0.0-latest

COPY --chmod=644 artifacts/hwcomposer.redroid.so /vendor/lib64/hw/hwcomposer.redroid.so
COPY --chmod=644 artifacts/audio.primary.wrap64.so /vendor/lib64/hw/audio.primary.redroid.so
COPY --chmod=644 artifacts/audio.primary.stock.so.64 /vendor/lib64/hw/audio.primary.stock.so
COPY --chmod=644 artifacts/audio.primary.stock.so.32 /vendor/lib/hw/audio.primary.stock.so
COPY --chmod=644 artifacts/audio.primary.wrap64.so /vendor/lib64/hw/audio.primary.default.so
COPY --chmod=644 artifacts/audio.primary.wrap32.so /vendor/lib/hw/audio.primary.default.so
COPY --chmod=755 artifacts/cloudphone_agent /vendor/bin/cloudphone_agent
COPY --chmod=644 index.html /opt/cloudphone/index.html

# Remote OpenGL ES 2.0/3.0 -> Browser WebGPU/WebGL2 driver shims (64-bit & 32-bit).
# Preserves stock SwiftShader/emulation libs as *_stock.so for system processes
# (surfaceflinger, systemui, launcher) while offloading all third-party apps (mode=all_apps).
COPY --chmod=644 artifacts/libcloudphone_gles_core64.so /vendor/lib64/libcloudphone_gles_core.so
COPY --chmod=644 artifacts/libcloudphone_gles_core32.so /vendor/lib/libcloudphone_gles_core.so
COPY --chmod=644 artifacts/libEGL_cloudphone64.so /vendor/lib64/egl/libEGL_cloudphone.so
COPY --chmod=644 artifacts/libGLESv2_cloudphone64.so /vendor/lib64/egl/libGLESv2_cloudphone.so
COPY --chmod=644 artifacts/libEGL_cloudphone32.so /vendor/lib/egl/libEGL_cloudphone.so
COPY --chmod=644 artifacts/libGLESv2_cloudphone32.so /vendor/lib/egl/libGLESv2_cloudphone.so

SHELL ["/system/bin/sh", "-c"]
RUN set -eux; \
    for dir in /vendor/lib64/egl /vendor/lib/egl; do \
      for suffix in swiftshader emulation angle; do \
        if [ -f "${dir}/libEGL_${suffix}.so" ] && [ ! -f "${dir}/libEGL_${suffix}_stock.so" ]; then \
          mv "${dir}/libEGL_${suffix}.so" "${dir}/libEGL_${suffix}_stock.so"; \
          cp -f "${dir}/libEGL_cloudphone.so" "${dir}/libEGL_${suffix}.so"; \
        fi; \
        if [ -f "${dir}/libGLESv2_${suffix}.so" ] && [ ! -f "${dir}/libGLESv2_${suffix}_stock.so" ]; then \
          mv "${dir}/libGLESv2_${suffix}.so" "${dir}/libGLESv2_${suffix}_stock.so"; \
          cp -f "${dir}/libGLESv2_cloudphone.so" "${dir}/libGLESv2_${suffix}.so"; \
        fi; \
      done; \
    done
