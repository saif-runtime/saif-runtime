#!/bin/bash
# Builds build/Saif.app from build/saif-core.
# Usage: tools/package_app.sh [--sign] [--notarize] [icon.png (>=1024px square)]
#   (default)   ad-hoc signed dev build
#   --sign      sign with the Developer ID Application identity found in the keychain (or $SIGN_IDENTITY)
#   --notarize  implies --sign; also notarize, staple and write build/Saif.zip and build/appcast.xml
#               (Sparkle auto-update feed; both files go on the GitHub release)
#               (keychain profile $NOTARY_PROFILE, default "saif-notary")
set -euo pipefail
cd "$(dirname "$0")/.."
SIGN=0; NOTARIZE=0; ICON_SRC=packaging/icon.png
for a in "$@"; do
  case "$a" in
    --sign) SIGN=1 ;;
    --notarize) SIGN=1; NOTARIZE=1 ;;
    *) ICON_SRC="$a" ;;
  esac
done
if [ $SIGN = 1 ] && [ -z "${SIGN_IDENTITY:-}" ]; then
  SIGN_IDENTITY=$(security find-identity -v -p codesigning | sed -n 's/.*"\(Developer ID Application:[^"]*\)".*/\1/p' | head -1)
  [ -n "$SIGN_IDENTITY" ] || { echo "error: no Developer ID Application identity in keychain" >&2; exit 1; }
fi
APP=build/Saif.app
ninja -C build saif-core
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp build/saif-core "$APP/Contents/MacOS/Saif"
cp packaging/Info.plist "$APP/Contents/Info.plist"
VERSION=$(tr -d '[:space:]' < VERSION)
plutil -replace CFBundleShortVersionString -string "$VERSION" "$APP/Contents/Info.plist"
plutil -replace CFBundleVersion -string "$VERSION" "$APP/Contents/Info.plist"
cp packaging/splash-*.png "$APP/Contents/Resources/"
if [ -f "$ICON_SRC" ]; then
  SET=$(mktemp -d)/AppIcon.iconset; mkdir -p "$SET"
  for s in 16 32 128 256 512; do
    sips -z $s $s "$ICON_SRC" --out "$SET/icon_${s}x${s}.png" >/dev/null
    sips -z $((s*2)) $((s*2)) "$ICON_SRC" --out "$SET/icon_${s}x${s}@2x.png" >/dev/null
  done
  iconutil -c icns "$SET" -o "$APP/Contents/Resources/AppIcon.icns"
else
  echo "warning: no icon at $ICON_SRC; the app will use the generic icon" >&2
fi
SPARKLE_VER=2.10.1; SPARKLE_SHA=1a856d2a9edb8e628de88121d7be04cf0e2167f8641650b78fca00b14244cf27
SPARKLE=build/sparkle
if [ $SIGN = 1 ]; then
  # Sparkle auto-update is only embedded in Developer ID builds (ad-hoc signatures fail library validation)
  if [ ! -d "$SPARKLE/Sparkle.framework" ]; then
    mkdir -p "$SPARKLE"
    curl -fsSL "https://github.com/sparkle-project/Sparkle/releases/download/$SPARKLE_VER/Sparkle-$SPARKLE_VER.tar.xz" -o "$SPARKLE/s.tar.xz"
    [ "$(shasum -a 256 "$SPARKLE/s.tar.xz" | cut -d' ' -f1)" = "$SPARKLE_SHA" ] || { echo "error: Sparkle checksum mismatch" >&2; rm -rf "$SPARKLE"; exit 1; }
    tar xf "$SPARKLE/s.tar.xz" -C "$SPARKLE"
  fi
  # EdDSA key lives in the login keychain (created once with: build/sparkle/bin/generate_keys)
  PUBKEY=$("$SPARKLE/bin/generate_keys" -p 2>/dev/null) || { echo "error: no Sparkle EdDSA key; run $SPARKLE/bin/generate_keys" >&2; exit 1; }
  plutil -insert SUPublicEDKey -string "$PUBKEY" "$APP/Contents/Info.plist"
  mkdir -p "$APP/Contents/Frameworks"
  ditto "$SPARKLE/Sparkle.framework" "$APP/Contents/Frameworks/Sparkle.framework"
  FW="$APP/Contents/Frameworks/Sparkle.framework/Versions/B"
  rm -rf "$FW/XPCServices" "$APP/Contents/Frameworks/Sparkle.framework/XPCServices"   # only needed by sandboxed apps
  for f in "$FW/Autoupdate" "$FW/Updater.app" "$APP/Contents/Frameworks/Sparkle.framework"; do
    codesign --force --options runtime --timestamp --sign "$SIGN_IDENTITY" "$f"
  done
fi
if [ $SIGN = 1 ]; then
  codesign --force --options runtime --timestamp --entitlements packaging/entitlements.plist --sign "$SIGN_IDENTITY" "$APP"
else
  codesign --force --options runtime --entitlements packaging/entitlements.plist --sign - "$APP" >/dev/null
fi
echo "built $APP"
if [ $NOTARIZE = 1 ]; then
  NOTARY_PROFILE=${NOTARY_PROFILE:-saif-notary}
  ZIP=build/Saif.zip
  ditto -c -k --keepParent "$APP" "$ZIP"
  xcrun notarytool submit "$ZIP" --keychain-profile "$NOTARY_PROFILE" --wait
  xcrun stapler staple "$APP"
  rm -f "$ZIP"; ditto -c -k --keepParent "$APP" "$ZIP"
  spctl -a -vv "$APP"
  echo "notarized $ZIP"
  # Sparkle appcast: single item for this version; the enclosure points at this release's Saif.zip
  SIG=$("$SPARKLE/bin/sign_update" "$ZIP")   # sparkle:edSignature="..." length="..."
  cat > build/appcast.xml <<XMLEND
<?xml version="1.0" encoding="utf-8"?>
<rss version="2.0" xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle">
  <channel>
    <title>Saif</title>
    <item>
      <title>$VERSION</title>
      <sparkle:version>$VERSION</sparkle:version>
      <sparkle:shortVersionString>$VERSION</sparkle:shortVersionString>
      <sparkle:minimumSystemVersion>13.0</sparkle:minimumSystemVersion>
      <sparkle:releaseNotesLink>https://github.com/saif-runtime/saif-runtime/releases/tag/$VERSION</sparkle:releaseNotesLink>
      <enclosure url="https://github.com/saif-runtime/saif-runtime/releases/download/$VERSION/Saif.zip" type="application/octet-stream" $SIG/>
    </item>
  </channel>
</rss>
XMLEND
  echo "wrote build/appcast.xml (upload it with Saif.zip to the $VERSION release)"
fi
