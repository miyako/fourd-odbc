#!/bin/sh
# Installs from the .tar.gz: sudo ./install.sh, or sudo ./install.sh remove
set -eu
cd "$(dirname "$0")"
directory=/usr/lib/fourd-odbc
if [ "${1:-}" = remove ]; then
	[ -d "$directory" ] || exit 0
	"$directory/preremove.sh"
	rm -rf "$directory"
	echo "fourd-odbc is removed"
	exit 0
fi
mkdir -p "$directory"
install -m 755 libfourdodbc.so register.sh "$directory"
install -m 755 preremove.sh "$directory/preremove.sh"
install -m 644 LICENSE THIRD_PARTY_NOTICES.md "$directory"
./postinstall.sh
echo "fourd-odbc is installed; the driver is called \"4D (fourd-odbc)\""
