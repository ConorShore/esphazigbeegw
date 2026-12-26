# SPDX-License-Identifier: AGPL-3.0-or-later
# Built by the Supervisor on the Home Assistant machine, which also adds the io.hass labels.
FROM ghcr.io/home-assistant/base-python:3.14-alpine3.24

COPY requirements.txt /tmp/
RUN pip install --no-cache-dir --require-hashes -r /tmp/requirements.txt

COPY rootfs /
COPY gateway_firmware /opt/app/gateway_firmware

# The file appears once an interrupted update has been dealt with. The Supervisor waits for "healthy".
HEALTHCHECK --interval=30s --timeout=3s --start-period=60s --start-interval=1s \
  CMD test -f /run/updater-ready
