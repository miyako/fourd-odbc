#!/bin/bash
# Makes the signed and notarized installer.
#   scripts/sign-macos.sh VERSION OUTPUT.pkg LIBRARY...
#
# Needs two certificates: "Developer ID Application" for the driver and
# "Developer ID Installer" for the package. The second may be in the same .p12,
# or in APPLE_DEVELOPER_ID_INSTALLER_CERTIFICATE (with its _PASSWORD).
# Both live in a keychain of their own that is gone afterwards.
set -euo pipefail
version=$1
output=$2
shift 2
: "${APPLE_DEVELOPER_ID_CERTIFICATE:?}" "${APPLE_DEVELOPER_ID_CERTIFICATE_PASSWORD:?}" "${KEYCHAIN_PASSWORD:?}"
: "${NOTARYTOOL_APPLE_ID:?}" "${NOTARYTOOL_TEAM_ID:?}" "${NOTARYTOOL_PASSWORD:?}"

umask 077
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/fourd-odbc-signing.XXXXXX")
export SIGNING_KEYCHAIN=$work/signing.keychain-db
trap 'security delete-keychain "$SIGNING_KEYCHAIN" 2>/dev/null || true; rm -rf "$work"' EXIT

security create-keychain -p "$KEYCHAIN_PASSWORD" "$SIGNING_KEYCHAIN"
security set-keychain-settings -lut 3600 "$SIGNING_KEYCHAIN"
security unlock-keychain -p "$KEYCHAIN_PASSWORD" "$SIGNING_KEYCHAIN"
import() {
	printf '%s' "$1" | base64 --decode >"$work/certificate.p12"
	security import "$work/certificate.p12" -P "$2" -t agg -f pkcs12 -k "$SIGNING_KEYCHAIN" \
		-T /usr/bin/codesign -T /usr/bin/productsign
	rm "$work/certificate.p12"
}
import "$APPLE_DEVELOPER_ID_CERTIFICATE" "$APPLE_DEVELOPER_ID_CERTIFICATE_PASSWORD"
if [ -n "${APPLE_DEVELOPER_ID_INSTALLER_CERTIFICATE:-}" ]; then
	import "$APPLE_DEVELOPER_ID_INSTALLER_CERTIFICATE" "${APPLE_DEVELOPER_ID_INSTALLER_CERTIFICATE_PASSWORD:?}"
fi
security set-key-partition-list -S apple-tool:,apple:,codesign:,productsign: -s -k "$KEYCHAIN_PASSWORD" "$SIGNING_KEYCHAIN" >/dev/null
# codesign follows the chain through the search list; this machine is discarded.
security list-keychains -d user -s "$SIGNING_KEYCHAIN" "$HOME/Library/Keychains/login.keychain-db"

identity() { # NAME
	security find-identity -v "$SIGNING_KEYCHAIN" | sed -n "s/^ *[0-9]*) \([0-9A-F]\{40\}\) \"$1:.*/\1/p" | head -1
}
SIGNING_IDENTITY=$(identity 'Developer ID Application')
installer=$(identity 'Developer ID Installer')
export SIGNING_IDENTITY
test -n "$SIGNING_IDENTITY" || { echo "no Developer ID Application certificate" >&2; exit 1; }
test -n "$installer" || { echo "no Developer ID Installer certificate; see scripts/sign-macos.sh" >&2; exit 1; }

cat >"$work/codesign.sh" <<'EOF'
#!/bin/bash
set -euo pipefail
codesign --force --timestamp --options runtime --identifier io.github.miyako.fourd-odbc \
	--keychain "$SIGNING_KEYCHAIN" --sign "$SIGNING_IDENTITY" "$1"
codesign --verify --strict --verbose=2 "$1"
EOF
chmod 700 "$work/codesign.sh"
CODESIGN=$work/codesign.sh "$(dirname "$0")/package-macos.sh" "$version" "$work/unsigned.pkg" "$@"
productsign --timestamp --keychain "$SIGNING_KEYCHAIN" --sign "$installer" "$work/unsigned.pkg" "$output"
pkgutil --check-signature "$output"

xcrun notarytool submit "$output" --apple-id "$NOTARYTOOL_APPLE_ID" --team-id "$NOTARYTOOL_TEAM_ID" \
	--password "$NOTARYTOOL_PASSWORD" --wait --timeout 30m --output-format json | tee "$work/result.json"
# notarytool succeeds when the submission was processed, accepted or not.
python3 - "$work/result.json" <<'EOF'
import json, sys
sys.exit(0 if json.load(open(sys.argv[1]))["status"] == "Accepted" else "not notarized")
EOF
xcrun stapler staple "$output"
spctl --assess --type install --verbose "$output"
chmod 644 "$output"
