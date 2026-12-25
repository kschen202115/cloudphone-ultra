FROM redroid/redroid:12.0.0-latest AS stock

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
# Preserve stock Redroid 12 ANGLE/SwiftShader drivers as *_stock.so for system
# processes (surfaceflinger, systemui, launcher) via multi-stage COPY (no RUN).
COPY --from=stock /vendor/lib64/egl/libEGL_angle.so /vendor/lib64/egl/libEGL_angle_stock.so
COPY --from=stock /vendor/lib64/egl/libGLESv2_angle.so /vendor/lib64/egl/libGLESv2_angle_stock.so
COPY --from=stock /vendor/lib/egl/libEGL_angle.so /vendor/lib/egl/libEGL_angle_stock.so
COPY --from=stock /vendor/lib/egl/libGLESv2_angle.so /vendor/lib/egl/libGLESv2_angle_stock.so
COPY --chmod=644 artifacts/libcloudphone_gles_core64.so /vendor/lib64/libcloudphone_gles_core.so
COPY --chmod=644 artifacts/libcloudphone_gles_core32.so /vendor/lib/libcloudphone_gles_core.so
COPY --chmod=644 artifacts/libEGL_cloudphone64.so /vendor/lib64/egl/libEGL_angle.so
COPY --chmod=644 artifacts/libGLESv2_cloudphone64.so /vendor/lib64/egl/libGLESv2_angle.so
COPY --chmod=644 artifacts/libEGL_cloudphone32.so /vendor/lib/egl/libEGL_angle.so
COPY --chmod=644 artifacts/libGLESv2_cloudphone32.so /vendor/lib/egl/libGLESv2_angle.so
