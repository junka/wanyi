#!/usr/bin/env bash
# Archive the iOS app and upload it to App Store Connect (TestFlight).
#
#   TEAM_ID=ABCDE12345 BUNDLE_ID=com.you.agent ios/scripts/testflight.sh
#
# Signing is automatic (-allowProvisioningUpdates). Authenticate either by
# signing in to Xcode (Settings > Accounts) or with an App Store Connect API
# key (recommended for repeat uploads/CI):
#   ASC_KEY_ID=...  ASC_ISSUER_ID=...  ASC_KEY_PATH=~/.appstoreconnect/AuthKey_XXX.p8
#
# Optional: BUILD_NUMBER (default: UTC timestamp, always increasing),
#           UPLOAD=0 to stop after exporting the .ipa.
set -euo pipefail

: "${TEAM_ID:?set TEAM_ID to your Apple Developer team ID}"
: "${BUNDLE_ID:?set BUNDLE_ID to the app bundle identifier}"
BUILD_NUMBER="${BUILD_NUMBER:-$(date -u +%Y%m%d%H%M)}"
UPLOAD="${UPLOAD:-1}"

IOS_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ROOT="$(cd "$IOS_DIR/.." && pwd)"
BUILD="$ROOT/build-ios"
OUT="$ROOT/build-ios-dist"
ARCHIVE="$OUT/WanyiAgent-$BUILD_NUMBER.xcarchive"

if [[ -z "${DEVELOPER_DIR:-}" && "$(xcode-select -p)" == /Library/Developer/CommandLineTools ]]; then
    export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
fi

AUTH=(-allowProvisioningUpdates)
if [[ -n "${ASC_KEY_ID:-}" ]]; then
    : "${ASC_ISSUER_ID:?set ASC_ISSUER_ID with ASC_KEY_ID}"
    : "${ASC_KEY_PATH:?set ASC_KEY_PATH with ASC_KEY_ID}"
    AUTH+=(-authenticationKeyID "$ASC_KEY_ID"
           -authenticationKeyIssuerID "$ASC_ISSUER_ID"
           -authenticationKeyPath "$ASC_KEY_PATH")
fi

echo "==> Configuring ($BUNDLE_ID, team $TEAM_ID, build $BUILD_NUMBER)"
cmake -S "$IOS_DIR" --preset ios \
    -DAGENT_DEVELOPMENT_TEAM="$TEAM_ID" -DAGENT_BUNDLE_ID="$BUNDLE_ID" >/dev/null

mkdir -p "$OUT"
echo "==> Archiving"
xcodebuild archive \
    -project "$BUILD/WanyiAgent.xcodeproj" \
    -scheme WanyiAgent \
    -configuration Release \
    -destination generic/platform=iOS \
    -archivePath "$ARCHIVE" \
    "${AUTH[@]}" \
    CURRENT_PROJECT_VERSION="$BUILD_NUMBER" \
    DEVELOPMENT_TEAM="$TEAM_ID" \
    | grep -E "error|warning: .*sign|\*\* ARCHIVE" || true
[[ -d "$ARCHIVE/Products/Applications/WanyiAgent.app" ]] || {
    echo "archive failed (no app in $ARCHIVE)"; exit 1; }

DESTINATION=export
[[ "$UPLOAD" == 1 ]] && DESTINATION=upload
cat > "$OUT/ExportOptions.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>method</key><string>app-store-connect</string>
    <key>destination</key><string>$DESTINATION</string>
    <key>teamID</key><string>$TEAM_ID</string>
    <key>signingStyle</key><string>automatic</string>
    <key>manageAppVersionAndBuildNumber</key><false/>
    <key>uploadSymbols</key><true/>
</dict>
</plist>
PLIST

echo "==> Exporting ($DESTINATION)"
xcodebuild -exportArchive \
    -archivePath "$ARCHIVE" \
    -exportOptionsPlist "$OUT/ExportOptions.plist" \
    -exportPath "$OUT/export-$BUILD_NUMBER" \
    "${AUTH[@]}"

if [[ "$UPLOAD" == 1 ]]; then
    echo "==> Uploaded build $BUILD_NUMBER. It appears in App Store Connect > TestFlight after processing (usually 5-30 min)."
else
    echo "==> IPA in $OUT/export-$BUILD_NUMBER"
fi
