# SPDX-License-Identifier: AGPL-3.0-or-later
# Built by the Supervisor on the Home Assistant machine, which also adds the io.hass labels.
# The digest makes the image on that machine the one the pipeline has built and started. The tag moves about twice a
# month; Dependabot raises the digest. host-tests.yml tests the app with the same Python (scripts/ci/pins.py compares).
FROM ghcr.io/home-assistant/base-python:3.14-alpine3.24@sha256:46e6dcc59946421e1b6e3736cde545dab88d53f72654824230a38cbbaf0088ab

# Alpine's corrections of known vulnerabilities (docs/VULNERABILITIES.md) that are newer than the base image. Only the
# packages concerned, each with the oldest version that will do: Alpine keeps no older ones to pin. A finding in any
# other package still shows. Remove a line when the base image has that version.
RUN apk add --no-cache \
    "busybox>=1.37.0-r35" \
    "busybox-binsh>=1.37.0-r35" \
    "krb5-libs>=1.22.5-r0" \
    "libcrypto3>=3.5.10-r0" \
    "libssl3>=3.5.10-r0" \
    "libxml2>=2.13.9-r5" \
    "sqlite-libs>=3.54.1-r1" \
    "ssl_client>=1.37.0-r35"

COPY requirements.txt /tmp/
RUN pip install --no-cache-dir --require-hashes -r /tmp/requirements.txt

COPY rootfs /
COPY gateway_firmware /opt/app/gateway_firmware

# The file appears once an interrupted update has been dealt with. The Supervisor waits for "healthy".
HEALTHCHECK --interval=30s --timeout=3s --start-period=60s --start-interval=1s \
  CMD test -f /run/updater-ready
