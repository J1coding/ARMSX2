#!/usr/bin/env bash
set -euo pipefail

# Build an IR-PGO-instrumented pcsx2-eerunner with test hooks disabled so IR CFG hashes match
# Release desktop and App Store iOS core builds, run a training command, and merge .profraw -> .profdata.
usage() {
	cat >&2 <<'EOF'
usage: tools/train-pgo.sh <output.profdata> [--build-dir <dir>] [--app-store] -- <command> [args...]

Exports PCSX2_EERUNNER and LLVM_PROFILE_FILE for <command>, then merges the collected
.profraw files into <output.profdata>.
EOF
	exit 2
}

if [ $# -lt 3 ]; then
	usage
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
OUT_RAW="$1"
shift

OUT_DIR="$(dirname "$OUT_RAW")"
mkdir -p "$OUT_DIR"
OUT_PROFDATA="$(cd "$OUT_DIR" && pwd -P)/$(basename "$OUT_RAW")"

BUILD_DIR=""
APP_STORE=0
while [ $# -gt 0 ]; do
	case "$1" in
		--build-dir)
			[ $# -ge 2 ] || usage
			BUILD_DIR="$2"
			shift 2
			;;
		--app-store)
			APP_STORE=1
			shift
			;;
		--)
			shift
			break
			;;
		*)
			usage
			;;
	esac
done

if [ $# -eq 0 ]; then
	usage
fi

TEMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/armsx2-pgo-train.XXXXXX")"
CLEAN_BUILD=0
if [ -z "$BUILD_DIR" ]; then
	BUILD_DIR="$TEMP_ROOT/build"
	CLEAN_BUILD=1
fi
PROFRAW_DIR="$TEMP_ROOT/profraw"
mkdir -p "$PROFRAW_DIR"

cleanup() {
	rm -rf "$PROFRAW_DIR"
	if [ "$CLEAN_BUILD" -eq 1 ]; then
		rm -rf "$BUILD_DIR"
	fi
	rmdir "$TEMP_ROOT" 2>/dev/null || rm -rf "$TEMP_ROOT"
}
trap cleanup EXIT

CMAKE_ARGS=(
	-G Ninja
	-S "$REPO_ROOT"
	-B "$BUILD_DIR"
	-DCMAKE_BUILD_TYPE=Release
	-DENABLE_QT_UI=OFF
	-DENABLE_TESTS=OFF
	-DENABLE_RECOMPILER_TEST_HOOKS=OFF
	-DUSE_VULKAN=OFF
	-DPCSX2_PGO_GENERATE=ON
)
if [ "$APP_STORE" -eq 1 ]; then
	CMAKE_ARGS+=(-DARMSX2_APP_STORE=ON)
fi

cmake "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --target pcsx2-eerunner

RUNNER="$BUILD_DIR/pcsx2-eerunner/pcsx2-eerunner"
if [ ! -x "$RUNNER" ]; then
	echo "error: pcsx2-eerunner not built at $RUNNER" >&2
	exit 1
fi
ln -sfn "$REPO_ROOT/bin/resources" "$BUILD_DIR/pcsx2-eerunner/resources"

export PCSX2_EERUNNER="$RUNNER"
export LLVM_PROFILE_FILE="$PROFRAW_DIR/pgo-%p-%m.profraw"
"$@"

shopt -s nullglob
PROFRAWS=("$PROFRAW_DIR"/*.profraw)
if [ ${#PROFRAWS[@]} -eq 0 ]; then
	echo "error: no .profraw files were generated in $PROFRAW_DIR" >&2
	exit 1
fi

if command -v xcrun >/dev/null 2>&1 && xcrun --find llvm-profdata >/dev/null 2>&1; then
	xcrun llvm-profdata merge -output="$OUT_PROFDATA" "${PROFRAWS[@]}"
else
	llvm-profdata merge -output="$OUT_PROFDATA" "${PROFRAWS[@]}"
fi

echo "Merged ${#PROFRAWS[@]} profile(s) -> $OUT_PROFDATA"
echo "macOS build: cmake ... -DPCSX2_PGO_PROFILE=$OUT_PROFDATA"
echo "iOS App Store build: ARMSX2_PGO_PROFILE=$OUT_PROFDATA ./platforms/ios/scripts/build-ios-core.sh device-appstore"
