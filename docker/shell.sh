#!/bin/bash
# Starts a shell in memoria-dev with the source tree mounted at /memoria.
# Configure and build inside it with: cmake --preset debug && cmake --build --preset debug
set -e
srcdir="$(cd "$(dirname "$0")/.." && pwd)"
docker run --rm -it \
    --mount type=bind,source="${srcdir}",target=/memoria \
    memoria-dev:latest /bin/bash
