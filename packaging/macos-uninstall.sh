#!/bin/sh
# Removes the driver. Data sources that you made are left alone.
#   sudo /Library/ODBC/fourd-odbc/uninstall.sh
set -eu
directory=/Library/ODBC/fourd-odbc
for file in /Library/ODBC/odbcinst.ini /opt/homebrew/etc/odbcinst.ini /usr/local/etc/odbcinst.ini /opt/local/etc/odbcinst.ini; do
	"$directory/register.sh" remove "$file"
done
rm -rf "$directory"
pkgutil --forget io.github.miyako.fourd-odbc >/dev/null 2>&1 || true
echo "fourd-odbc is removed"
