#!/usr/bin/env bash
set -euo pipefail

test_dir=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# > 1 )); then
    echo "Usage: $0 [compiler]" >&2
    exit 2
fi
exec python3 "$test_dir/test_pr2.py" --compiler "${1:-$test_dir/../build/compiler}" --suite semantic --verbose
