#!/bin/bash
# Builds static OpenSSL libraries for this machine (macOS or Linux).
#   scripts/build-openssl.sh PREFIX
set -euo pipefail
version=3.5.10
sha256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
prefix=$1
case $(uname) in
	Darwin) target=darwin64-$(uname -m)-cc jobs=$(sysctl -n hw.ncpu) ;;
	*) target=linux-$(uname -m) jobs=$(nproc) ;;
esac
export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-13.0}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
curl -fsSL "https://github.com/openssl/openssl/releases/download/openssl-$version/openssl-$version.tar.gz" -o openssl.tar.gz
if command -v sha256sum >/dev/null; then
	echo "$sha256  openssl.tar.gz" | sha256sum -c -
else
	echo "$sha256  openssl.tar.gz" | shasum -a 256 -c -
fi
tar xzf openssl.tar.gz
cd "openssl-$version"
./Configure "$target" no-shared no-tests no-apps no-docs no-module no-legacy -fPIC \
	--prefix="$prefix" --libdir=lib --openssldir=/etc/ssl >/dev/null
make -j"$jobs" >/dev/null
make install_sw >/dev/null
ls -l "$prefix/lib"
