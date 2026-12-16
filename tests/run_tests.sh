#!/usr/bin/env bash
# Thin wrapper so the harness can be invoked either way:
#   ./tests/run_tests.sh
#   python3 tests/run_tests.py
# All the actual logic lives in run_tests.py (string/number diffing reads
# more naturally in Python than in bash).
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
exec python3 tests/run_tests.py "$@"
