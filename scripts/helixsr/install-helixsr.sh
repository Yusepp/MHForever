#!/usr/bin/env bash
# install-helixsr.sh - fetch HelixSR's Vulkan FSR 4 upscaler for MHForever (Linux x86-64).
#
# HelixSR (https://github.com/lonewolf0622/HelixSR, HelixSR Freeware License) is not shipped with MHForever: this
# script downloads its official release, checks it, copies HLX FSR 4 (which comes built) into the plugin folder and
# deletes everything else it made. Nothing outside its work folder and the plugin folder is written.
# The Windows version is install-helixsr.ps1; both take the same arguments and print the same lines.
#
# Installed (<dest>, default <MHForever data>/plugins/helixsr):
#   fsr4/amd_fidelityfx_upscaler_vk.dll       HLX FSR 4 (AMD's FSR 4.1.2 Lite network)
#   LICENSE, SOURCE.md, THIRD_PARTY_NOTICES.md, manifest.json
# A folder from an earlier MHForever that also held HLX DLSS (dlss/) is replaced whole.
#
# Usage: install-helixsr.sh --accept-licenses [--dest DIR] [--from-release DIR] [--keep-work] [--status]
#   --accept-licenses   required: you accept HelixSR's Freeware License
#   --dest DIR          the plugin folder (default: $MHF_DATA_DIR or ${XDG_DATA_HOME:-~/.local/share}/MHForever,
#                       then /plugins/helixsr)
#   --from-release DIR  take an extracted HelixSR release (no download)
#   --keep-work         keep the work folder (for debugging a failed install)
#   --status            print "installed=0|1 fsr4=0|1 version=... dest=..." and exit
#   (--fsr4-only, from when HLX DLSS could be built too, is accepted and changes nothing)
# Environment: HELIXSR_ZIP=<path> uses an already downloaded release zip (checked like a download).
#
# Output for the launcher: lines starting "@@" - "@@stage <percent> <text>", "@@done <dest>", "@@error <text>".
# Exit codes: 0 done, 1 failed, 2 license not accepted.
set -euo pipefail

# (all of it in main, read whole before it runs: the file can change while it runs - an update - without harm)
main() {
VERSION=3.4.1
ZIP_URL="https://github.com/lonewolf0622/HelixSR/releases/download/v${VERSION}/HelixSR-${VERSION}.zip"
ZIP_SHA256=31ab3fcee0aa385712c123c6717dc579c60aeaeff40f705dbe91753f96ac46da   # the release's SHA256SUMS.txt
HLX_FSR4_REL="helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll"

say()   { printf '[helixsr] %s\n' "$*"; }
stage() { printf '@@stage %s %s\n' "$1" "$2"; say "$2"; }
die()   { printf '@@error %s\n' "$*"; printf '[helixsr] error: %s\n' "$*" >&2; exit 1; }

data_dir() {
    if [ -n "${MHF_DATA_DIR:-}" ]; then printf '%s\n' "$MHF_DATA_DIR"
    else printf '%s\n' "${XDG_DATA_HOME:-$HOME/.local/share}/MHForever"; fi
}

ACCEPT=0; DEST=""; FROM=""; KEEP=0; STATUS=0
while [ $# -gt 0 ]; do
    case "$1" in
        --accept-licenses) ACCEPT=1 ;;
        --fsr4-only) ;;
        --dest) DEST=${2:?--dest needs a folder}; shift ;;
        --from-release) FROM=${2:?--from-release needs a folder}; shift ;;
        --keep-work) KEEP=1 ;;
        --status) STATUS=1 ;;
        -h|--help) sed -n '2,25p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
done
DEST=${DEST:-$(data_dir)/plugins/helixsr}

if [ $STATUS = 1 ]; then
    f=0; [ -f "$DEST/fsr4/amd_fidelityfx_upscaler_vk.dll" ] && [ -f "$DEST/manifest.json" ] && f=1
    printf 'installed=%s fsr4=%s version=%s dest=%s\n' "$f" "$f" \
        "$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$DEST/manifest.json" 2>/dev/null)" "$DEST"
    exit 0
fi
if [ $ACCEPT = 0 ]; then
    printf '@@error licenses not accepted\n'
    say "HelixSR's Freeware License must be accepted: run with --accept-licenses"
    exit 2
fi

[ "$(uname -m)" = x86_64 ] || die "HelixSR needs an x86-64 PC"
command -v python3 >/dev/null || die "python3 is needed to unpack the release"
if command -v curl >/dev/null; then fetch() { curl -fL --retry 3 --retry-delay 2 -o "$2" "$1"; }
elif command -v wget >/dev/null; then fetch() { wget -q -O "$2" "$1"; }
else die "curl or wget is needed"; fi

# --- the work folder: everything the install makes, deleted at the end ---
mkdir -p "$(dirname "$DEST")"
WORK=$(mktemp -d "$(dirname "$DEST")/.helixsr-work.XXXXXX")
LOG="$(dirname "$DEST")/helixsr-install.log"
cleanup() {
    local rc=$?
    # (back to the first output: on a Cancel the tee below is gone, and writing to it would end the script here)
    trap '' PIPE; exec 1>&3 2>&4
    if [ $KEEP = 1 ]; then say "work folder kept: $WORK"; else rm -rf "$WORK"; fi
    [ $rc = 0 ] || say "log: $LOG"
}
trap cleanup EXIT
# (stopped - the launcher's Cancel - or the output gone: the work folder still goes)
trap 'exit 143' TERM INT; trap 'exit 141' PIPE
: > "$LOG"
exec 3>&1 4>&2 > >(tee -a "$LOG") 2>&1

avail_kb=$(df -Pk "$WORK" | awk 'NR==2 {print $4}')
[ "${avail_kb:-0}" -ge 1000000 ] || die "about 1 GB of free disk space is needed next to $DEST"

if [ -n "$FROM" ]; then
    REL=$(cd "$FROM" && pwd)
else
    # --- download and check the release; only HLX FSR 4 and the license files are taken out of it ---
    ZIP="${HELIXSR_ZIP:-$WORK/HelixSR-$VERSION.zip}"
    if [ -z "${HELIXSR_ZIP:-}" ]; then
        stage 2 "downloading HelixSR $VERSION (about 280 MB)"
        fetch "$ZIP_URL" "$ZIP" || die "the HelixSR download failed"
    fi
    printf '%s  %s\n' "$ZIP_SHA256" "$ZIP" | sha256sum -c --status || die "the HelixSR release does not match its checksum"
    stage 80 "unpacking HLX FSR 4"
    python3 -I -c 'import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
prefix = sys.argv[3] + "/"
for name in [sys.argv[4], "LICENSE", "SOURCE.md", "THIRD_PARTY_NOTICES.md"]:
    if prefix + name in z.namelist():
        z.extract(prefix + name, sys.argv[2])' "$ZIP" "$WORK/pkg" "HelixSR-$VERSION" "$HLX_FSR4_REL" ||
        die "could not unpack the HelixSR release"
    [ -z "${HELIXSR_ZIP:-}" ] && rm -f "$ZIP"
    REL="$WORK/pkg/HelixSR-$VERSION"
fi
FSR4="$REL/$HLX_FSR4_REL"
[ -f "$FSR4" ] || die "HLX FSR 4's Vulkan DLL is missing from the release"

# --- install: a complete new folder, then swapped in ---
stage 98 "installing into $DEST"
NEW="$WORK/install"
mkdir -p "$NEW/fsr4"
cp "$FSR4" "$NEW/fsr4/amd_fidelityfx_upscaler_vk.dll"
for f in LICENSE SOURCE.md THIRD_PARTY_NOTICES.md; do
    [ -f "$REL/$f" ] && cp "$REL/$f" "$NEW/$f"
done
cat > "$NEW/manifest.json" <<EOF
{
  "version": "$VERSION",
  "installed": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "fsr4_sha256": "$(sha256sum "$NEW/fsr4/amd_fidelityfx_upscaler_vk.dll" | cut -d' ' -f1)"
}
EOF
if [ -e "$DEST" ]; then
    mv "$DEST" "$WORK/previous"
fi
mv "$NEW" "$DEST"
printf '@@done %s\n' "$DEST"
say "done: $DEST"
}

main "$@"
