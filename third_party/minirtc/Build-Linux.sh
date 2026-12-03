#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
prefix="${P2PREMOTE_LINUX_MINIRTC_DIR:-$HOME/.local/share/p2premote/minirtc}"
xmake="${XMAKE_BIN:-xmake}"
mkdir -p -- "$prefix/include" "$prefix/lib" "$prefix/licenses"
prefix=$(cd -- "$prefix" && pwd)

export P2PREMOTE_MINIRTC_BUILD_OUTPUT="$source_dir/build/p2premote"
library="$P2PREMOTE_MINIRTC_BUILD_OUTPUT/libp2premote_minirtc.so"
export_list="$P2PREMOTE_MINIRTC_BUILD_OUTPUT/exports.sha256"
fingerprint=$(sha256sum "$source_dir/build-support/linux-exports.map")
if [[ ! -f "$export_list" ]] || [[ $(<"$export_list") != "$fingerprint" ]]; then
    rm -f -- "$library"
fi

cd -- "$source_dir"
"$xmake" f -p linux -m release --USE_CUDA=false -y
"$xmake" b -j "${P2PREMOTE_BUILD_JOBS:-4}" -y p2premote_minirtc
install -m 0644 src/api/minirtc.h include/managed_api.h "$prefix/include/"
install -m 0755 "$library" "$prefix/lib/libp2premote_minirtc.so"
install -m 0644 LICENSE "$prefix/licenses/minirtc-lgpl-3.0.txt"
install -m 0644 THIRD_PARTY_NOTICES.md "$prefix/licenses/minirtc-third-party.md"
printf '%s\n' "$fingerprint" > "$export_list"
printf 'MiniRTC installed to %s\n' "$prefix"
