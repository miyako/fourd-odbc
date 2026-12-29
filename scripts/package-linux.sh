#!/bin/bash
# Makes the .tar.gz, .deb and .rpm of one architecture.
#   scripts/package-linux.sh VERSION x86_64|arm64 LIBRARY OUTPUT_DIR
set -euo pipefail
export VERSION=$1
architecture=$2
library=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
mkdir -p "$4"
output=$(cd "$4" && pwd)
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

nfpm_version=2.49.2
case $(uname -m) in
	x86_64) nfpm=x86_64 sum=494554fc9105c0bcea5c5e8e6cb9b4ac155ff5b22f27501c9e9e8d8803ca1c15 ;;
	aarch64) nfpm=arm64 sum=c8fbda66464c76d0dff238ac6edbca5d818c14b333a10611f7dd9a492b7cefde ;;
esac
curl -fsSL -o "$work/nfpm.tar.gz" \
	"https://github.com/goreleaser/nfpm/releases/download/v$nfpm_version/nfpm_${nfpm_version}_Linux_$nfpm.tar.gz"
echo "$sum  $work/nfpm.tar.gz" | sha256sum -c -
tar -xzf "$work/nfpm.tar.gz" -C "$work" nfpm

name=fourd-odbc-$VERSION-linux-$architecture
mkdir "$work/$name"
cp "$library" packaging/register.sh packaging/odbcinst.ini LICENSE THIRD_PARTY_NOTICES.md README.md "$work/$name/"
cp packaging/linux-install.sh "$work/$name/install.sh"
cp packaging/linux-postinstall.sh "$work/$name/postinstall.sh"
cp packaging/linux-preremove.sh "$work/$name/preremove.sh"
tar -C "$work" --owner=0 --group=0 -czf "$output/$name.tar.gz" "$name"

export STAGE=$work/$name
case $architecture in x86_64) ARCH=amd64 ;; *) ARCH=arm64 ;; esac
export ARCH
sed "s|\${STAGE}|$STAGE|" packaging/nfpm.yaml >"$work/nfpm.yaml"
"$work/nfpm" package -f "$work/nfpm.yaml" -p deb -t "$output/$name.deb"
"$work/nfpm" package -f "$work/nfpm.yaml" -p rpm -t "$output/$name.rpm"
ls -l "$output"
