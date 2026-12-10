#!/usr/bin/env bash
# Builds the C++ static library, then runs the Rust adapter's tests against it.
set -euo pipefail
cd "$(dirname "$0")"

export PATH="$HOME/.cargo/bin:$PATH"

echo "[1/3] C++ static library"
g++ -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-dangling-pointer -c capi.cpp -o capi.o
ar rcs libmlc.a capi.o

echo "[2/3] cargo build"
cd rust
cargo build --quiet

echo "[3/3] cargo test"
cargo test --quiet

echo "RUST FFI TESTS PASSED"
