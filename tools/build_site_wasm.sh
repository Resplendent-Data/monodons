#!/usr/bin/env bash
# Build Monodons WebAssembly SQL engine (site/monodons.wasm) and Blood ui.web site (site/site.wasm).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

BLOOD_BIN="${BLOOD_BIN:-blood}"
export BLOOD_CC="${BLOOD_CC:-/usr/bin/clang}"
if [ -z "${BLOOD_WASM_LD:-}" ]; then
  if command -v wasm-ld >/dev/null 2>&1; then
    export BLOOD_WASM_LD="$(command -v wasm-ld)"
  else
    RUST_LD="$(ls -1 "$HOME"/.rustup/toolchains/stable-*/lib/rustlib/*/bin/gcc-ld/wasm-ld 2>/dev/null | head -n 1 || true)"
    if [ -n "$RUST_LD" ]; then
      export BLOOD_WASM_LD="$RUST_LD"
    fi
  fi
fi

mkdir -p build

echo "Building monodons.wasm (wasm32-unknown-unknown)..."
"$BLOOD_BIN" build monodons_wasm --emit cdylib --target wasm32-unknown-unknown --opt s --wasm-stack-size 4194304 -o build/monodons.wasm
cp build/monodons.wasm site/monodons.wasm

echo "Building site.wasm (Blood ui.web wasm32-unknown-unknown)..."
(
  cd wasm/site
  "$BLOOD_BIN" check
  "$BLOOD_BIN" build monodons_site --emit cdylib --target wasm32-unknown-unknown --opt s -o ../../build/site.wasm
)
cp build/site.wasm site/site.wasm

ls -lh site/monodons.wasm site/site.wasm
