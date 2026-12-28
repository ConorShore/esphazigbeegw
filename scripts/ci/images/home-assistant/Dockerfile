# SPDX-License-Identifier: AGPL-3.0-or-later
# The Home Assistant that scripts/ci/ha_install.py starts to install the update app in: the Supervisor, and Home
# Assistant Core for the machine type of the runner. Nothing is built from this file: the script reads the two lines
# below, and Dependabot raises them together because it is a Dockerfile. What a raise tests, and what cannot be pinned:
# docs/DEVELOPMENT.md, "Updates of what the project pins".
FROM ghcr.io/home-assistant/amd64-hassio-supervisor:2026.12.4@sha256:9f7f53e4ff9bf219ce86785328ffb301f27370cf93e7b65bebcb36f9cf31c081
FROM ghcr.io/home-assistant/qemux86-64-homeassistant:2027.1.0.dev202612280216@sha256:2bbc12b66f6302d705c8c84966dba32ceb8852d5787e310f08fe9c049fcf7208
