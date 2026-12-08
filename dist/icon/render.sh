#!/bin/sh
# Regenerates the icon files from the SVGs. Needs rsvg-convert, ImageMagick and
# png2icns:
#   docker run --rm -v "$PWD":/work -w /work debian:bookworm-slim sh -c \
#     'apt-get update -qq && apt-get install -y -qq librsvg2-bin imagemagick icnsutils && dist/icon/render.sh'
set -eu
cd "$(dirname "$0")"
ASSETS=../../crates/gui/assets
mkdir -p "$ASSETS"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# Raw RGBA, so the GUI needs no image decoder: the window icon, and the tray
# glyph whose alpha the tray fills with the state color.
rsvg-convert -w 64 -h 64 farplug.svg -o "$TMP/app64.png"
convert "$TMP/app64.png" -depth 8 "rgba:$ASSETS/icon-64.rgba"
rsvg-convert -w 32 -h 32 farplug-glyph.svg -o "$TMP/glyph32.png"
convert "$TMP/glyph32.png" -depth 8 "rgba:$ASSETS/glyph-32.rgba"

for s in 16 24 32 48 64 256; do
    rsvg-convert -w $s -h $s farplug.svg -o "$TMP/app$s.png"
done
convert "$TMP"/app16.png "$TMP"/app24.png "$TMP"/app32.png "$TMP"/app48.png \
    "$TMP"/app64.png "$TMP"/app256.png farplug.ico

# The macOS app bundle's icon. Apple's template draws the rounded square at
# 824/1024 of the canvas; drawn full-bleed it looks bigger than every other
# icon in the Dock.
for s in 16 32 128 256 512 1024; do
    inner=$(( (s * 824 + 512) / 1024 ))
    rsvg-convert -w $inner -h $inner farplug.svg -o "$TMP/mac-inner$s.png"
    convert "$TMP/mac-inner$s.png" -background none -gravity center -extent ${s}x$s "$TMP/mac$s.png"
done
png2icns farplug.icns "$TMP"/mac16.png "$TMP"/mac32.png "$TMP"/mac128.png \
    "$TMP"/mac256.png "$TMP"/mac512.png "$TMP"/mac1024.png >/dev/null
