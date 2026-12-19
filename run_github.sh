#!/usr/bin/env bash
#
# Cross-platform client launcher wrapper.
#
# The implementation lives in run_github.py so Linux, macOS, and Windows share
# the same logic (including loading the one-time encryption key from the newest
# trigger file). This wrapper stays for existing callers of ./run_github.sh.
#
# Usage:
#   ./run_github.sh
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

if command -v python3 >/dev/null 2>&1; then
    exec python3 "$SCRIPT_DIR/run_github.py" "$@"
elif command -v python >/dev/null 2>&1; then
    exec python "$SCRIPT_DIR/run_github.py" "$@"
else
    echo "ERROR: Python 3 is required to run run_github.py" >&2
    exit 1
fi
