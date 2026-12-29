#!/bin/bash
# Builds the driver with static OpenSSL, runs the replay tests, stages the result.
#
#   scripts/build-unix.sh OUTPUT_DIR OPENSSL_PREFIX [CMAKE_ARGUMENT...]
#
# Fails if the driver exports or needs more than it should.
set -euo pipefail
mkdir -p "$1"
output=$(cd "$1" && pwd)
openssl=$2
shift 2
root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cmake -S "$root" -B "$work" -DOPENSSL_ROOT_DIR="$openssl" -DOPENSSL_USE_STATIC_LIBS=ON -DFOURD_ODBC_WERROR=ON "$@"
cmake --build "$work" -j4
if [ "$(uname)" = Darwin ]; then
	library=libfourdodbc.dylib
	nm -gU "$work/$library" | awk '{sub(/^_/, "", $3); print $3}' | sort >"$work/exported"
	otool -L "$work/$library"
	if otool -L "$work/$library" | tail -n +3 | grep -v /usr/lib/; then
		echo "the driver depends on more than the system's libraries" >&2
		exit 1
	fi
else
	library=libfourdodbc.so
	nm -D --defined-only "$work/$library" | awk '{print $3}' | sort >"$work/exported"
	ldd "$work/$library"
	if ldd "$work/$library" | grep -E 'ssl|crypto|odbc|not found'; then
		echo "the driver depends on more than the system's libraries" >&2
		exit 1
	fi
	echo "newest glibc symbol: $(objdump -T "$work/$library" | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1)"
fi
sort "$root/src/exports.txt" | diff - "$work/exported"

(cd "$work" && ctest -j4 --output-on-failure)

[ "$(uname)" = Darwin ] && strip -x "$work/$library" || strip --strip-unneeded "$work/$library"
cp "$work/$library" "$work/tests/play" "$output/"
