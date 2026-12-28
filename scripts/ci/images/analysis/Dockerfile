# SPDX-License-Identifier: AGPL-3.0-or-later
# The system that "scripts/ci/analyze.sh docker" runs the analysers in, and "scripts/ci/coverage.sh docker" the
# measurement of the C code. Nothing is built from this file: the scripts read the line below, and Dependabot raises it
# because it is a Dockerfile. The packages apt installs into it are whatever the distribution has on the day. The Ubuntu
# release is that of the runners in .github/workflows: raise both together.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
