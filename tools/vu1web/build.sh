#!/bin/bash
# Builds bin/resources/vu1web/engine.wasm, the VU1 translator the web view runs, with wasi-sdk 29.
# tools/vu1web/build.sh <wasi-sdk folder> [output]
set -e
out=$(realpath -m "${2:-$(dirname "$0")/../../bin/resources/vu1web/engine.wasm}")
cd "$(dirname "$0")/../.."
obj=$(mktemp -d)
trap 'rm -r "$obj"' EXIT
for s in tools/vu1web/*.cpp pcsx2/arm64/{VuPackedAdd,vuaot/VuAot{Pipe,Decode}}.cpp; do
	"$1/bin/clang++" --target=wasm32-wasip1 -std=c++20 -O2 -msimd128 -fno-exceptions -w -Itools/vu1web -Ipcsx2 -Ipcsx2/arm64 -c $s -o "$obj/$(basename $s).o" &
	pids+=($!)
done
for p in "${pids[@]}"; do wait $p; done
"$1/bin/clang++" --target=wasm32-wasip1 -mexec-model=reactor "$obj"/*.o -Wl,-s,--export-table,--growable-table -o "$out"
