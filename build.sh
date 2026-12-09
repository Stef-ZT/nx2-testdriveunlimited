#!/bin/sh
# Builds output/tdu.nro from exe/TestDriveUnlimited.exe. Needs Docker. Linux, macOS, or Windows with WSL.
set -eu
cd "$(dirname "$0")"
docker build -t nx2-tdu-builder .
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/work" nx2-tdu-builder sh /work/tools/build_nro.sh
