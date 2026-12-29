#!/bin/bash
# Makes the .pkg from the drivers given, one per architecture.
#   scripts/package-macos.sh VERSION OUTPUT.pkg LIBRARY...
# It is signed, and the library is to be signed before, by scripts/sign-macos.sh.
set -euo pipefail
version=$1
output=$2
shift 2
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
directory=$work/root/Library/ODBC/fourd-odbc
mkdir -p "$directory" "$work/scripts" "$(dirname "$output")"
if [ $# -gt 1 ]; then
	lipo -create "$@" -output "$directory/libfourdodbc.dylib"
else
	cp "$1" "$directory/libfourdodbc.dylib"
fi
if [ -n "${CODESIGN:-}" ]; then # a command that signs its argument
	$CODESIGN "$directory/libfourdodbc.dylib"
fi
cp "$root/packaging/macos-uninstall.sh" "$directory/uninstall.sh"
cp "$root/packaging/register.sh" "$root/LICENSE" "$root/THIRD_PARTY_NOTICES.md" "$directory/"
cp "$root/packaging/macos-postinstall" "$work/scripts/postinstall"
chmod 755 "$directory"/*.sh "$directory/libfourdodbc.dylib" "$work/scripts/postinstall"
xattr -cr "$work/root" "$work/scripts" # or they become ._files
pkgbuild --root "$work/root" --scripts "$work/scripts" --identifier io.github.miyako.fourd-odbc \
	--version "$version" --ownership recommended --min-os-version 13.0 "$output"
lipo -archs "$directory/libfourdodbc.dylib"
