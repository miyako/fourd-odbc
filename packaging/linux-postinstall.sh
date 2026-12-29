#!/bin/sh
# Of the .deb and .rpm, and used by install.sh.
set -eu
directory=/usr/lib/fourd-odbc
file=$(odbcinst -j 2>/dev/null | sed -n 's/^DRIVERS\.*: *//p')
"$directory/register.sh" add "${file:-/etc/odbcinst.ini}" "$directory/libfourdodbc.so"
