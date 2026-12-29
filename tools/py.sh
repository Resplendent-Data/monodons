#!/bin/sh
# Checks and builds the C library the Python package loads.
export PATH="$PATH:$HOME/.blood/bin"
cd "$(dirname "$0")/.."
mkdir -p build
# Wheels promise macOS 15, whatever this machine runs.
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
case "$(uname -s)" in
    Darwin) ext=dylib ;;
    Linux) ext=so ;;
    *) echo "Monodons supports macOS and Linux" >&2; exit 1 ;;
esac
out=$(blood check 2>&1) || { echo "$out" | head -${LINES_MAX:-80}; exit 1; }
out=$(blood build monodons.cabi --emit cdylib --emit-header build/monodons.h -o "build/libmonodons.$ext" 2>&1) || { echo "$out" | head -80; exit 1; }
