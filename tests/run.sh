#!/bin/sh
# Native test of the audio code, no Windows needed: sh tests/run.sh
set -e
cd "$(dirname "$0")"
src=${SRC:-../src/MicMixAPO.cpp}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
sed -n '/^static const uint32_t MM_MAGIC2/,/^static const uint32_t CAP_FRAMES/p; /^#pragma pack(push, 8)/,/^static const DWORD SHARED_SIZE/p' $src > "$tmp/shared.inc"
sed -n '/^static LONG64 load64/,/^}/p' $src > "$tmp/alive.inc"
sed -n '/^struct SincTable {/,/^\/\/ =.* drawing helpers/p' $src > "$tmp/dsp.inc"
awk '/^struct Plugin \{/{on=1} on{print} on&&/^\};/{exit}' $src > "$tmp/plugin.inc"
sed -n '/^static std::wstring lower/p; /^struct Settings {/,/^};/p; /^struct ProcInfo/p; /^\/\/ ---- which processes/,/^static bool processAlive/p' $src | sed '$d' > "$tmp/tree.inc"
cxx="${CXX:-g++} -std=c++17 -Wall -Wextra -Wno-unused-function -I$tmp -I."
if [ "$1" = report ]; then $cxx -O2 latency.cpp -o "$tmp/l"; "$tmp/l" report; exit; fi   # SRC=old.cpp sh tests/run.sh report
$cxx -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined test_dsp.cpp -o "$tmp/t"
"$tmp/t"
$cxx -O2 latency.cpp -o "$tmp/l"
"$tmp/l"
