#!/bin/sh
# Adds the driver to an odbcinst.ini or takes it out; other entries are kept.
#
#   register.sh add FILE LIBRARY [iodbc]
#   register.sh remove FILE
#
# With "iodbc" the driver is also named in the section [ODBC Drivers], which
# iODBC wants and unixODBC does not.
set -eu
action=$1
file=$2
name='4D (fourd-odbc)'
new=$(mktemp)
trap 'rm -f "$new"' EXIT

if [ ! -f "$file" ]; then
	[ "$action" = add ] || exit 0
	mkdir -p "$(dirname "$file")"
	: >"$file"
	chmod 644 "$file"
	# as root in somebody's Homebrew: theirs, like the rest of the folder
	chown "$(ls -ldn "$(dirname "$file")" | awk '{print $3 ":" $4}')" "$file" 2>/dev/null || true
fi

listed=0
if [ "$action" = add ] && [ "${4:-}" = iodbc ]; then
	listed=1
fi
awk -v name="$name" -v listed="$listed" -v library="${3:-}" -v action="$action" '
	/^[ \t]*\[/ {
		section = $0
		sub(/^[ \t]*\[/, "", section)
		sub(/\][ \t\r]*$/, "", section)
		ours = section == name
		drivers = section == "ODBC Drivers"
		if (!ours) {
			print
			if (drivers && listed) {
				print name " = Installed"
				listed = 0
			}
		}
		next
	}
	ours { next }
	drivers && index($0, name) == 1 { next }
	{ print }
	END {
		if (action == "add") {
			if (listed) {
				print "[ODBC Drivers]\n" name " = Installed\n"
			}
			print "[" name "]\nDescription = ODBC driver for 4D\nDriver = " library "\nThreading = 0"
		}
	}' "$file" >"$new"
# into the same file, so that its owner, mode and links stay
cat "$new" >"$file"
