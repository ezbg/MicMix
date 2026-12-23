#!/bin/sh
# Native test of the audio code, no Windows needed: sh tests/run.sh
set -e
cd "$(dirname "$0")"
src=../src/MicMixAPO.cpp
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
sed -n '/^static const uint32_t MM_MAGIC2/,/^static const uint32_t CAP_FRAMES/p; /^#pragma pack(push, 8)/,/^static const DWORD SHARED_SIZE/p' $src > "$tmp/shared.inc"
sed -n '/^static LONG64 load64/,/^}/p' $src > "$tmp/alive.inc"
sed -n '/^struct SincTable {/,/^\/\/ =.* drawing helpers/p' $src > "$tmp/dsp.inc"
awk '/^struct Plugin \{/{on=1} on{print} on&&/^\};/{exit}' $src > "$tmp/plugin.inc"
${CXX:-g++} -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$tmp" test_dsp.cpp -o "$tmp/t"
"$tmp/t"
