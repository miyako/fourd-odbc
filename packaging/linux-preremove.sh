#!/bin/sh
set -eu
case ${1:-} in
	upgrade | 1) exit 0 ;; # a newer version is there already (deb, rpm)
esac
directory=/usr/lib/fourd-odbc
file=$(odbcinst -j 2>/dev/null | sed -n 's/^DRIVERS\.*: *//p')
"$directory/register.sh" remove "${file:-/etc/odbcinst.ini}"
