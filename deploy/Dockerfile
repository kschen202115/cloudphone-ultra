# Custom Redroid 12 image with the cloudphone-ultra HWC2 module.
# Build context is deploy/ (artifacts come from scripts/build_hwc.sh and
# scripts/build_agent.sh, which write to deploy/artifacts/).
FROM redroid/redroid:12.0.0-latest

# Redroid 12's real HWC module is hwcomposer.redroid.so (closed-source prebuilt).
# Replace it with our HWC2 module that writes dirty-rect I420 frames to
# /data/local/tmp/hwc_fb.shm and wakes the agent over /data/local/tmp/hwc_notify.sock.
COPY --chmod=644 artifacts/hwcomposer.redroid.so /vendor/lib64/hw/hwcomposer.redroid.so

# Agent is included in the image for completeness; the default deployment runs
# it as a host systemd service (see deploy/cloudphone-agent.service and
# deploy/optimize_host.sh) so it shares /data/local/tmp via the bind mount and
# can inject touch through the host's /dev/uinput.
COPY --chmod=755 artifacts/cloudphone_agent /vendor/bin/cloudphone_agent

COPY --chmod=644 index.html /opt/cloudphone/index.html
