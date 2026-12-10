#!/usr/bin/env bash
# Honest head-to-head: our codec vs gzip -9, xz -9e, zstd -19 on identical bytes.
set -u
BIN=/home/eeee/Downloads/mcp_math_token_server/math_token_mcp
TMP=$(mktemp -d)
printf "%-26s %9s %9s %9s %9s %9s %9s\n" "file" "raw" "ours" "gzip-9" "xz-9e" "zstd-19" "bits/byte"
printf '%.0s-' {1..86}; echo

for f in "$@"; do
  raw=$(stat -c%s "$f")
  ours=$("$BIN" --bench "$f" 2>/dev/null | awk '/^container/{print $3}')
  gzip -9 -c "$f" > "$TMP/g.gz";  g=$(stat -c%s "$TMP/g.gz")
  xz -9e -c "$f" > "$TMP/g.xz";  x=$(stat -c%s "$TMP/g.xz")
  zstd -19 -q -c "$f" > "$TMP/g.zst" 2>/dev/null; z=$(stat -c%s "$TMP/g.zst")
  ratio=$(awk -v a="$ours" -v b="$raw" 'BEGIN{printf "%.4f", a/b}')
  bp=$(awk -v a="$ours" -v b="$raw" 'BEGIN{printf "%.2f", 8*a/b}')
  printf "%-26s %9d %9d %9d %9d %9d %9.0s\n" "$(basename "$f")" "$raw" "$ours" "$g" "$x" "$z" "$bp"
  # verify lossless
  "$BIN" --bench "$f" 2>/dev/null | grep -q 'roundtrip     : PASS' || echo "  !! ROUNDTRIP FAILED"
done
rm -rf "$TMP"
