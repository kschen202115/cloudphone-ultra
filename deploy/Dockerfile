FROM redroid/redroid:12.0.0-latest

COPY --chmod=644 artifacts/hwcomposer.redroid.so /vendor/lib64/hw/hwcomposer.redroid.so
COPY --chmod=644 artifacts/audio.primary.redroid.so /vendor/lib64/hw/audio.primary.redroid.so
COPY --chmod=644 artifacts/audio.primary.stock.so.64 /vendor/lib64/hw/audio.primary.stock.so
COPY --chmod=644 artifacts/audio.primary.stock.so.32 /vendor/lib/hw/audio.primary.stock.so
COPY --chmod=644 artifacts/audio.primary.wrap64.so /vendor/lib64/hw/audio.primary.default.so
COPY --chmod=644 artifacts/audio.primary.wrap32.so /vendor/lib/hw/audio.primary.default.so
COPY --chmod=755 artifacts/cloudphone_agent /vendor/bin/cloudphone_agent
COPY --chmod=644 index.html /opt/cloudphone/index.html
