#!/usr/bin/env bash
# build-appimage.sh - package a Release build of FoxSDR as a single-file
# AppImage.
#
# THE PAYLOAD MATCHES THE PLAIN TARBALL, deliberately: the same files
# .github/workflows/build.yml's "Package" step already stages (the cascade
# binary and the resources/bandplans it reads at runtime) plus the licensing
# text a distributable build must carry (LICENSE, THIRD-PARTY-LICENSES.txt,
# POSTINSTALL.txt). This is packaging, not a new build system - it does not
# link anything, does not bundle SoapySDR/OpenSSL/ALSA/OpenGL, and does not
# change what the binary needs on the host. See installer/linux/AppRun for why.
#
# WHY APPIMAGE_EXTRACT_AND_RUN=1. appimagetool is itself shipped as an
# AppImage, and mounting one needs FUSE - which WSL does not have. Extracting
# it to a temp directory and running the extracted binary needs no mount at
# all, and is exactly what that environment variable tells appimagetool's own
# runtime to do for itself before it does anything else. The AppImage this
# script PRODUCES is a normal type-2 AppImage; APPIMAGE_EXTRACT_AND_RUN is
# only needed to run appimagetool, and to run this script's OWN output later
# on a FUSE-less machine (see the "how to test" note at the bottom).
#
# USAGE
#   installer/linux/build-appimage.sh [BUILD_DIR]
# BUILD_DIR defaults to "build" (relative to the repo root, or an absolute
# path) and must already contain a built `cascade` (cmake --build build).
#
# ARCHITECTURE. The script detects the host architecture with `uname -m` and
# picks a matching appimagetool build and output name - it does not take an
# --arch flag, because it packages whatever `cascade` was already built for
# on THIS machine (cross-packaging a foreign arch's binary would silently
# produce an AppImage that reports the wrong ARCH to itself). Only x86_64 and
# aarch64 are known to this script; anything else is refused rather than
# guessed at.
#
# OUTPUT
#   dist/FoxSDR-<version>-x86_64.AppImage   (on an x86_64 host)
#   dist/FoxSDR-<version>-aarch64.AppImage  (on an aarch64 host, e.g. a
#                                            Raspberry Pi or an Arm CI runner)
#
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${1:-$REPO_ROOT/build}"
case "$BUILD_DIR" in
    /*) : ;;
    *) BUILD_DIR="$REPO_ROOT/$BUILD_DIR" ;;
esac

CASCADE_BIN="$BUILD_DIR/cascade"
if [ ! -x "$CASCADE_BIN" ]; then
    echo "build-appimage.sh: no built 'cascade' at $CASCADE_BIN - run cmake --build first" >&2
    exit 1
fi

VERSION="$(sed -n 's/^project(cascade VERSION \([0-9.]*\).*/\1/p' "$REPO_ROOT/CMakeLists.txt")"
if [ -z "$VERSION" ]; then
    echo "build-appimage.sh: could not read the version out of CMakeLists.txt" >&2
    exit 1
fi

DIST_DIR="$REPO_ROOT/dist"
APPDIR="$DIST_DIR/AppDir"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin/resources/bandplans" \
         "$APPDIR/usr/share/licenses/foxsdr" \
         "$APPDIR/usr/share/doc/foxsdr"

# --- the payload: the same files the CI tarball stages, plus attribution ---
cp "$CASCADE_BIN" "$APPDIR/usr/bin/cascade"
cp "$REPO_ROOT"/resources/bandplans/*.json "$APPDIR/usr/bin/resources/bandplans/"
# The first-run setup's data (0.99.121): resources/setup beside the programs, the same rule as resources/bandplans (SetupData::defaultDir). A tree without the folder
# is a note, not a failure: setup then says it cannot judge plugins and goes on.
if [ -d "$REPO_ROOT/resources/setup" ]; then
    mkdir -p "$APPDIR/usr/bin/resources/setup"
    cp "$REPO_ROOT"/resources/setup/*.json "$APPDIR/usr/bin/resources/setup/"
else
    echo "build-appimage.sh: resources/setup not found: the AppImage is built WITHOUT the first-run setup's data files" >&2
fi
cp "$REPO_ROOT/LICENSE" "$APPDIR/usr/share/licenses/foxsdr/LICENSE"
cp "$REPO_ROOT/installer/THIRD-PARTY-LICENSES.txt" \
   "$APPDIR/usr/share/licenses/foxsdr/THIRD-PARTY-LICENSES.txt"
cp "$REPO_ROOT/installer/POSTINSTALL.txt" "$APPDIR/usr/share/doc/foxsdr/POSTINSTALL.txt"

# --- the NEW WINDOW, when the build has it (src/slint/foxsdr-slint, with the toolkit's library beside it by the build's own POST_BUILD copy): beside cascade, which stays as
# Legacy, with the launcher that chooses between them (installer/linux/foxsdr; AppRun runs it) and the toolkit's licence texts. FOXSDR_SLINT_SDK names the toolkit's folder
# (its licenses/ are shipped); without it the licence of the toolkit would not travel with its library, so the step refuses. ---
SLINT_BIN="$BUILD_DIR/src/slint/foxsdr-slint"
if [ -x "$SLINT_BIN" ]; then
    if [ -z "${FOXSDR_SLINT_SDK:-}" ] || [ ! -f "$FOXSDR_SLINT_SDK/licenses/LICENSE.md" ]; then
        echo "build-appimage.sh: $SLINT_BIN is built; set FOXSDR_SLINT_SDK to the Slint toolkit folder (its licenses/ travel with libslint_cpp.so)" >&2
        exit 1
    fi
    cp "$SLINT_BIN" "$APPDIR/usr/bin/foxsdr-slint"
    cp "$BUILD_DIR/src/slint/libslint_cpp.so" "$APPDIR/usr/bin/libslint_cpp.so"
    strip --strip-unneeded "$APPDIR/usr/bin/libslint_cpp.so"
    install -m 0755 "$SCRIPT_DIR/foxsdr" "$APPDIR/usr/bin/foxsdr"
    mkdir -p "$APPDIR/usr/share/licenses/foxsdr/slint"
    cp "$FOXSDR_SLINT_SDK/licenses/LICENSE.md" "$FOXSDR_SLINT_SDK/licenses/THIRDPARTY.md" "$APPDIR/usr/share/licenses/foxsdr/slint/"
fi

# --- the AppImage shell: desktop entry, icon and AppRun, all at AppDir root ---
install -m 0644 "$SCRIPT_DIR/foxsdr.desktop" "$APPDIR/foxsdr.desktop"
install -m 0644 "$REPO_ROOT/resources/icon/foxsdr-256.png" "$APPDIR/foxsdr.png"
install -m 0755 "$SCRIPT_DIR/AppRun" "$APPDIR/AppRun"

# FOXSDR_APPDIR_ONLY=1 stops here: the AppDir is staged and can be run as it is ($APPDIR/AppRun), which is what a machine that may not fetch appimagetool does to check the payload.
if [ "${FOXSDR_APPDIR_ONLY:-}" = "1" ]; then
    echo "build-appimage.sh: AppDir staged at $APPDIR (FOXSDR_APPDIR_ONLY=1: no appimagetool, no AppImage)"
    exit 0
fi

# --- appimagetool, pinned by version and verified by sha256 before it is
# trusted to run at all - this is code that packages a release, so a
# tampered-with or mismatched download must be refused rather than executed.
# Each architecture ships as its own separate appimagetool binary upstream
# (AppImage/appimagetool release assets), so the URL, the pinned hash, the
# cache filename and the output filename all key off `uname -m`.
APPIMAGETOOL_VERSION="1.9.1"
HOST_ARCH="$(uname -m)"
case "$HOST_ARCH" in
    x86_64)
        APPIMAGE_ARCH="x86_64"
        APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"
        ;;
    aarch64|arm64)
        APPIMAGE_ARCH="aarch64"
        APPIMAGETOOL_SHA256="f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158"
        ;;
    *)
        echo "build-appimage.sh: unsupported host architecture '$HOST_ARCH' - only x86_64 and aarch64 are known to this script" >&2
        exit 1
        ;;
esac
APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/${APPIMAGETOOL_VERSION}/appimagetool-${APPIMAGE_ARCH}.AppImage"
APPIMAGETOOL_CACHE="$DIST_DIR/appimagetool-${APPIMAGE_ARCH}.AppImage"

if [ ! -x "$APPIMAGETOOL_CACHE" ] || ! echo "$APPIMAGETOOL_SHA256  $APPIMAGETOOL_CACHE" | sha256sum -c - >/dev/null 2>&1; then
    echo "build-appimage.sh: fetching appimagetool $APPIMAGETOOL_VERSION ($APPIMAGE_ARCH)"
    curl -fL -o "$APPIMAGETOOL_CACHE.tmp" "$APPIMAGETOOL_URL"
    if ! echo "$APPIMAGETOOL_SHA256  $APPIMAGETOOL_CACHE.tmp" | sha256sum -c -; then
        echo "build-appimage.sh: appimagetool download did not match the pinned sha256 - refusing to use it" >&2
        rm -f "$APPIMAGETOOL_CACHE.tmp"
        exit 1
    fi
    mv "$APPIMAGETOOL_CACHE.tmp" "$APPIMAGETOOL_CACHE"
    chmod +x "$APPIMAGETOOL_CACHE"
fi

OUTPUT="$DIST_DIR/FoxSDR-${VERSION}-${APPIMAGE_ARCH}.AppImage"
rm -f "$OUTPUT"

# FUSE is not available in WSL (or many CI containers), so appimagetool is
# told to extract-and-run itself rather than mount its own AppImage.
APPIMAGE_EXTRACT_AND_RUN=1 ARCH="$APPIMAGE_ARCH" "$APPIMAGETOOL_CACHE" "$APPDIR" "$OUTPUT"

echo "build-appimage.sh: wrote $OUTPUT"
echo "build-appimage.sh: to run the result on a machine with no FUSE:"
echo "  APPIMAGE_EXTRACT_AND_RUN=1 $OUTPUT --version"
