#!/usr/bin/env bash
set -euo pipefail

tools_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
export P2PREMOTE_MINIRTC_PROBE_DIR="$tools_dir"
exec bash "$tools_dir/../../third_party/minirtc/Build-Linux.sh" "$@"
