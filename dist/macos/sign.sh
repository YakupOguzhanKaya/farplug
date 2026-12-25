#!/bin/sh
# Signs the macOS CLI and farplug.app with the project's self-signed
# certificate. macOS ties permissions such as Accessibility to the signing
# certificate and identifier, so a grant survives updates. Ad-hoc signatures
# tie it to one build's hash, and every update would ask again.
#
#   dist/macos/sign.sh <farplug> <farplug.app>
#
# The "farplug code signing" identity must be in a keychain on the search list.
# CI loads it from the MACOS_SIGN_P12 (base64 .p12) and MACOS_SIGN_P12_PASSWORD
# secrets. For local builds, import the same .p12 into the login keychain:
#   security import farplug-codesign.p12 -T /usr/bin/codesign
set -eu
ID="farplug code signing"
codesign --force --sign "$ID" --identifier io.github.yakupoguzhankaya.farplug.cli "$1"
codesign --force --sign "$ID" "$2"
codesign --verify --deep --strict "$2"
