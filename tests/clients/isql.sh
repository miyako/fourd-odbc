#!/bin/bash
# fourd-odbc with a command line program of unixODBC, isql or iusql.
#   play tests/recordings/isql.txt tests/clients/isql.sh isql
# FOURD_ODBC_DRIVER is a file, or the name of an installed driver.
# It connects through a data source: iusql does not get "Driver=..." right.
set -euo pipefail
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export ODBCINI=$work/odbc.ini
cat >"$ODBCINI" <<INI
[fourd test]
Driver = $FOURD_ODBC_DRIVER
Server = 127.0.0.1
Port = $FOURD_PORT
INI
result=$("$1" "fourd test" Administrator -v -b -d'|' <<'SQL'
SELECT ID, flag, small, big, amount, [day], clock, label, body FROM Types WHERE ID = 1
SELECT "ID", {fn UCASE(label)} FROM "Types" WHERE ID = 1
SELECT ID FROM Types WHERE ID = -1
SQL
)
echo "$result"
grep -q '^1|SEED$' <<<"$result"
grep -q '^1|.*|seed|' <<<"$result"
if "$1" "fourd test" nobody -v -b </dev/null; then
	echo "a login without a valid user worked" >&2
	exit 1
fi
