#!/usr/bin/env bash
# macOS launch smoke for the bundled Trailer.app (nightly-macos runs it).
#
# Launches the app as built by scripts/build-macos.sh on a PDF, and fails
# unless:
#   - Contents/Frameworks/libpdfium.dylib is in the bundle;
#   - the running app mapped libpdfium from inside the bundle (lsof on the
#     process), not from the build tree or anywhere else;
#   - the app is still running after the PDF had time to open.
# It also saves a screenshot of the screen (screencapture) to
# MACOS_SMOKE_OUT; an empty or failed capture is a warning, not a failure,
# because Screen Recording may be unavailable on a runner.
#
# Usage: scripts/macos-smoke.sh [app_path] [pdf]
set -euo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
APP="${1:-$REPO_ROOT/build-macos/Trailer.app}"
PDF="${2:-$REPO_ROOT/tests/perf/corpus/text_20page.pdf}"
OUT="${MACOS_SMOKE_OUT:-$REPO_ROOT/macos-smoke.png}"
WAIT="${MACOS_SMOKE_WAIT:-8}"

log() { printf '[macos-smoke] %s\n' "$*"; }
fail() { printf '[macos-smoke] FAIL: %s\n' "$*" >&2; exit 1; }

[[ -d "$APP" ]] || fail "no app bundle at $APP"
[[ -f "$PDF" ]] || fail "no PDF at $PDF"
BIN="$(find "$APP/Contents/MacOS" -maxdepth 1 -type f -perm -u+x | head -1)"
[[ -n "$BIN" ]] || fail "no executable in $APP/Contents/MacOS"
LIB="$APP/Contents/Frameworks/libpdfium.dylib"
[[ -f "$LIB" ]] || fail "libpdfium.dylib is not in the bundle ($LIB)"
log "bundle has $(basename "$LIB") ($(stat -f%z "$LIB") bytes)"
otool -L "$BIN" | grep -F pdfium | sed 's/^/[macos-smoke] links: /'

APP_LOG="$(mktemp -t macos-smoke-log)"
"$BIN" "$PDF" >"$APP_LOG" 2>&1 &
PID=$!
trap 'kill "$PID" 2>/dev/null || true' EXIT
sleep "$WAIT"
kill -0 "$PID" 2>/dev/null || { tail -40 "$APP_LOG" >&2; fail "the app exited within ${WAIT}s"; }

LOADED="$(lsof -p "$PID" -Fn 2>/dev/null | sed -n 's/^n//p' | grep -F libpdfium | head -1)"
[[ -n "$LOADED" ]] || fail "the app never loaded libpdfium"
log "loaded: $LOADED"
REAL_APP="$(cd "$APP" && pwd -P)"
case "$(cd "$(dirname "$LOADED")" && pwd -P)" in
    "$REAL_APP"/*) log "libpdfium came from inside the bundle" ;;
    *) fail "libpdfium was loaded from outside the bundle: $LOADED" ;;
esac

if screencapture -x "$OUT" 2>/dev/null && [[ -s "$OUT" ]]; then
    log "screenshot: $OUT ($(stat -f%z "$OUT") bytes)"
else
    echo "::warning::macos-smoke: screencapture produced no image"
fi
log "OK"
