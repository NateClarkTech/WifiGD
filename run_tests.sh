#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

GODOT_BIN="${GODOT_BIN:-godot}"
if ! command -v "$GODOT_BIN" >/dev/null 2>&1; then
	if [[ -x "/Applications/Godot.app/Contents/MacOS/Godot" ]]; then
		GODOT_BIN="/Applications/Godot.app/Contents/MacOS/Godot"
	else
		echo "Godot executable not found. Set GODOT_BIN or install godot on PATH." >&2
		exit 1
	fi
fi

JOBS="$(command -v nproc >/dev/null 2>&1 && nproc || sysctl -n hw.ncpu)"

case "$(uname -s)" in
	Linux*)
		if [[ ! -f "demo/addons/WifiGD/bin/libwifigd.linux.template_debug.x86_64.so" ]]; then
			echo "Building WifiGD debug library (linux)..."
			scons platform=linux -j"$JOBS"
		fi
		;;
	Darwin*)
		if [[ ! -f "demo/addons/WifiGD/bin/libwifigd.macos.template_debug.universal.dylib" ]]; then
			echo "Building WifiGD debug library (macos)..."
			scons platform=macos -j"$JOBS"
		fi
		;;
esac

echo "Importing project assets (required for GUT)..."
"$GODOT_BIN" --headless --path demo --import >/dev/null 2>&1 || true

GUT_CMD="addons/gut/gut_cmdln.gd"
if [[ ! -f "demo/$GUT_CMD" && -f "demo/addons/gut/addons/gut/gut_cmdln.gd" ]]; then
	# Full GUT repo checked out as submodule; actual addon lives one level deeper.
	GUT_CMD="addons/gut/addons/gut/gut_cmdln.gd"
fi
if [[ ! -f "demo/$GUT_CMD" ]]; then
	echo "GUT not found under demo/addons/gut. Init submodule: git submodule update --init --recursive" >&2
	exit 1
fi

echo "Running GUT unit + integration tests..."
set +e
"$GODOT_BIN" --headless --path demo -s "$GUT_CMD" -gconfig=res://.gutconfig.json -gexit "$@"
exit_code=$?
set -e

if [[ $exit_code -eq 0 ]]; then
	echo "Tests passed."
else
	echo "Tests failed (exit code $exit_code)." >&2
fi

exit $exit_code