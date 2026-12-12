#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 || ! $1 =~ ^[0-9]+\.[0-9]+\.[0-9]+$ || $2 != /* ]]; then
    echo "Usage: $0 <version> <absolute download directory>" >&2
    exit 2
fi
version=$1
root=$2
base="https://github.com/qisewai/p2premote-linux/releases/download/v$version"
umask 022
mkdir -p -- "$root"
exec 9>"$root/.sync.lock"
flock -n 9
work=$(mktemp -d "$root/.sync.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT

fetch() {
    curl --fail --silent --show-error --location --proto '=https' --retry 3 \
        --connect-timeout 15 --max-time 900 "$base/$1" -o "$work/$1"
}

for suffix in windows-x64-setup.exe linux-x64.tar.gz; do
    name="p2premote-$version-$suffix"
    fetch "$name.sha256"
    read -r hash filename < "$work/$name.sha256"
    [[ $hash =~ ^[[:xdigit:]]{64}$ && $filename == "$name" ]] || exit 1
    if [[ ! -e "$root/$name" ]]; then
        fetch "$name"
        printf '%s  %s\n' "$hash" "$work/$name" | sha256sum -c -
        mv -- "$work/$name" "$root/$name"
    else
        printf '%s  %s\n' "$hash" "$root/$name" | sha256sum -c -
    fi
done

# Publish the pair together. In-flight downloads keep their original files.
printf '%s\n' "$version" > "$work/VERSION"
mv -f -- "$work/VERSION" "$root/VERSION"
echo "Client downloads ready for v$version"
