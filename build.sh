#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
xcodebuild -version
xcrun --sdk iphoneos --show-sdk-version
python3 -IB prepare.py "$out/src"
pushd "$out/src" >/dev/null
xcodebuild -quiet -project Moonlight.xcodeproj -scheme Moonlight -configuration Release \
  -sdk iphoneos -destination 'generic/platform=iOS' -derivedDataPath "$out/DerivedData" \
  ARCHS=arm64 ONLY_ACTIVE_ARCH=NO CURRENT_PROJECT_VERSION=3 IPHONEOS_DEPLOYMENT_TARGET=17.0 CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO \
  DEVELOPMENT_TEAM= CODE_SIGN_IDENTITY= COMPILER_INDEX_STORE_ENABLE=NO build
mkdir "$out/Payload"
app="$out/Payload/Moonlight.app"
ditto "$out/DerivedData/Build/Products/Release-iphoneos/Moonlight.app" "$app"
plutil -extract CFBundleIdentifier raw "$app/Info.plist" | grep -x org.duostream.lab.moonlight
plutil -extract CFBundleDisplayName raw "$app/Info.plist" | grep -x 'Duo Stream'
test -f "$app/Frameworks/SDL3.framework/SDL3"
test ! -e "$app/embedded.mobileprovision"
test ! -e "$app/_CodeSignature"
for exe in "$app/Moonlight" "$app/Frameworks/SDL3.framework/SDL3"; do
  xcrun lipo "$exe" -verify_arch arm64
  xcrun vtool -show-build "$exe" | tee "$out/platform.txt"
  grep -Ei 'platform[[:space:]]+IOS[[:space:]]*$' "$out/platform.txt"
done
popd >/dev/null
test ! -e Duo-unsigned.ipa
(cd "$out" && /usr/bin/zip -qry -y Duo-unsigned.ipa Payload)
cp "$out/Duo-unsigned.ipa" .
shasum -a 256 Duo-unsigned.ipa
