#!/usr/bin/env bash
# install-helixsr.sh - fetch and build HelixSR's Vulkan upscalers for MHForever (Linux x86-64).
#
# HelixSR (https://github.com/lonewolf0622/HelixSR, HelixSR Freeware License) is not shipped with MHForever: this
# script downloads its official release, checks it, runs its own setup (which downloads NVIDIA's DLSS 310.7.0 DLL from
# NVIDIA and builds the DLSS network and its Vulkan kernels on this PC), copies what MHForever loads into the plugin
# folder and deletes everything else it made. Nothing outside its work folder and the plugin folder is written.
# The Windows version is install-helixsr.ps1; both take the same arguments and print the same lines.
#
# Installed (<dest>, default <MHForever data>/plugins/helixsr):
#   dlss/helixsr.dll, dlss/helixsr.ini        HLX DLSS (NVIDIA's DLSS network, built here: for this PC only)
#   fsr4/amd_fidelityfx_upscaler_vk.dll       HLX FSR 4 (AMD's FSR 4.1.2 Lite network)
#   LICENSE, SOURCE.md, THIRD_PARTY_NOTICES.md, manifest.json
#
# Usage: install-helixsr.sh --accept-licenses [--fsr4-only] [--dest DIR] [--from-release DIR] [--keep-work] [--status]
#   --accept-licenses   required: you accept HelixSR's Freeware License and NVIDIA's DLSS SDK license
#                       (https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt) for the DLL the setup downloads
#                       (with --fsr4-only: HelixSR's license only)
#   --fsr4-only         install HLX FSR 4 alone (it comes built: no NVIDIA download, no build, a minute or two); an
#                       HLX DLSS already installed is kept
#   --dest DIR          the plugin folder (default: $MHF_DATA_DIR or ${XDG_DATA_HOME:-~/.local/share}/MHForever,
#                       then /plugins/helixsr)
#   --from-release DIR  take an extracted HelixSR release whose setup has already been run (no download, no build)
#   --keep-work         keep the work folder (for debugging a failed build)
#   --status            print "installed=0|1 dlss=0|1 fsr4=0|1 version=... dest=..." and exit
# Environment: HELIXSR_ZIP=<path> uses an already downloaded release zip (checked like a download).
#
# Output for the launcher: lines starting "@@" - "@@stage <percent> <text>", "@@done <dest>", "@@error <text>".
# Exit codes: 0 done, 1 failed, 2 licenses not accepted.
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

ACCEPT=0; DEST=""; FROM=""; KEEP=0; STATUS=0; FSR4_ONLY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --accept-licenses) ACCEPT=1 ;;
        --fsr4-only) FSR4_ONLY=1 ;;
        --dest) DEST=${2:?--dest needs a folder}; shift ;;
        --from-release) FROM=${2:?--from-release needs a folder}; shift ;;
        --keep-work) KEEP=1 ;;
        --status) STATUS=1 ;;
        -h|--help) sed -n '2,26p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
done
DEST=${DEST:-$(data_dir)/plugins/helixsr}

has_dlss() { [ -f "$DEST/dlss/helixsr.dll" ] && [ -f "$DEST/manifest.json" ]; }
has_fsr4() { [ -f "$DEST/fsr4/amd_fidelityfx_upscaler_vk.dll" ] && [ -f "$DEST/manifest.json" ]; }
if [ $STATUS = 1 ]; then
    d=0; f=0; has_dlss && d=1; has_fsr4 && f=1
    if [ $d = 1 ] && [ $f = 1 ]; then i=1; else i=0; fi
    printf 'installed=%s dlss=%s fsr4=%s version=%s dest=%s\n' "$i" "$d" "$f" \
        "$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$DEST/manifest.json" 2>/dev/null)" "$DEST"
    exit 0
fi
if [ $ACCEPT = 0 ]; then
    printf '@@error licenses not accepted\n'
    say "HelixSR's Freeware License and NVIDIA's DLSS SDK license must be accepted: run with --accept-licenses"
    exit 2
fi

[ "$(uname -m)" = x86_64 ] || die "HelixSR needs an x86-64 PC"
command -v python3 >/dev/null || die "python3 is needed to unpack the release"
if command -v curl >/dev/null; then fetch() { curl -fL --retry 3 --retry-delay 2 -o "$2" "$1"; }
elif command -v wget >/dev/null; then fetch() { wget -q -O "$2" "$1"; }
else die "curl or wget is needed"; fi

# --- the work folder: everything the build makes, deleted at the end (the setup's own data and caches included) ---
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
need_kb=3000000; [ $FSR4_ONLY = 1 ] && need_kb=1000000
[ "${avail_kb:-0}" -ge $need_kb ] || die "about $((need_kb / 1000000)) GB of free disk space is needed next to $DEST"
ram_mb=$(awk '/^MemAvailable:/ {print int($2/1024)}' /proc/meminfo 2>/dev/null || echo 0)
[ $FSR4_ONLY = 1 ] || [ "${ram_mb:-0}" -ge 4000 ] || say "warning: only ${ram_mb} MB of memory is free; the build may be slow or fail"

if [ -n "$FROM" ]; then
    REL=$(cd "$FROM" && pwd)
    [ -f "$REL/HelixSR/helixsr.dll" ] || die "not a HelixSR release folder: $FROM"
elif [ $FSR4_ONLY = 1 ]; then
    # --- HLX FSR 4 alone: it comes built, only it is taken out of the release ---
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
else
    # --- download and check the release ---
    ZIP="${HELIXSR_ZIP:-$WORK/HelixSR-$VERSION.zip}"
    if [ -z "${HELIXSR_ZIP:-}" ]; then
        stage 2 "downloading HelixSR $VERSION (about 280 MB)"
        fetch "$ZIP_URL" "$ZIP" || die "the HelixSR download failed"
    fi
    printf '%s  %s\n' "$ZIP_SHA256" "$ZIP" | sha256sum -c --status || die "the HelixSR release does not match its checksum"
    stage 10 "unpacking HelixSR"
    # (zipfile drops the Unix permissions the release stores: put the executable bits back, its tools need them)
    python3 -I -c 'import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for i in z.infolist():
    p = z.extract(i, sys.argv[2])
    mode = i.external_attr >> 16
    if mode & 0o111 and not i.is_dir():
        os.chmod(p, mode & 0o755)' "$ZIP" "$WORK/pkg" || die "could not unpack the HelixSR release"
    [ -z "${HELIXSR_ZIP:-}" ] && rm -f "$ZIP"
    REL="$WORK/pkg/HelixSR-$VERSION"
    [ -f "$REL/helixsr-setup.sh" ] || die "unexpected release layout"
    chmod +x "$REL/helixsr-setup.sh"

    # --- Proton or Wine for Microsoft's shader compiler: the setup looks in Steam's usual folders and the PATH; a
    #     Flatpak Steam's Proton is offered to it through the PATH ---
    mkdir -p "$WORK/bin"
    if ! command -v wine >/dev/null; then
        for p in "$HOME"/.var/app/com.valvesoftware.Steam/data/Steam/steamapps/common/Proton*/files/bin/wine \
                 "$HOME"/.var/app/com.valvesoftware.Steam/data/Steam/compatibilitytools.d/*/files/bin/wine; do
            if [ -x "$p" ]; then ln -sf "$p" "$WORK/bin/wine"; break; fi
        done
    fi

    # --- the build: HelixSR's setup with its data and caches in the work folder, its portable Python (no package
    #     installs), NVIDIA's DLL accepted, the Vulkan kernels, no frame generation, no game installs (stdin closed).
    #     Not built: Preset K and HLX FSR 4 Full (D3D12 only: unusable in MHForever's Vulkan renderer); --yes keeps
    #     the setup's "build Preset K?" answer at No ---
    stage 15 "building HLX DLSS (NVIDIA's DLSS network and its Vulkan kernels: this takes a while)"
    set +e
    mkdir -p "$WORK/tmp"
    (cd "$REL" && PATH="$WORK/bin:$PATH" XDG_DATA_HOME="$WORK/data" XDG_CACHE_HOME="$WORK/cache" TMPDIR="$WORK/tmp" \
        HELIXSR_FORCE_PORTABLE=1 ./helixsr-setup.sh --vulkan --yes --no-fg < /dev/null 2>&1) |
        while IFS= read -r line; do
            printf '%s\n' "$line"
            # the setup's progress bars: "[helixsr-setup] [####----]   41%  0:12  label"
            if [[ "$line" =~ \]\ +([0-9]+)%\ +[0-9:]+\ +(.*)$ ]]; then
                printf '@@stage %d %s\n' $((15 + BASH_REMATCH[1] * 80 / 100)) "${BASH_REMATCH[2]}"
            fi
        done
    rc=${PIPESTATUS[0]}
    set -e
    [ "$rc" = 0 ] || die "HelixSR's setup stopped (exit $rc)"
fi

# --- check what was built (with --fsr4-only: an HLX DLSS installed before is kept as it is) ---
stage 96 "checking the build"
DLL="$REL/HelixSR/helixsr.dll"
INI="$REL/HelixSR/helixsr.ini"
FSR4="$REL/$HLX_FSR4_REL"
[ -f "$FSR4" ] || die "HLX FSR 4's Vulkan DLL is missing from the release"
if [ $FSR4_ONLY = 1 ]; then
    DLL="$DEST/dlss/helixsr.dll"; INI="$DEST/dlss/helixsr.ini"
else
    # (the setup writes helixsr_setup.json when it has built the network; the release's own helixsr.dll names
    # hx_vk_pak too, so that alone does not tell a built one)
    [ -f "$REL/helixsr_setup.json" ] || die "HelixSR's network is not built (no helixsr_setup.json)"
    grep -q '"vulkan": *true' "$REL/helixsr_setup.json" || die "the network was built without its Vulkan kernels"
    grep -aq 'hx_vk_pak' "$DLL" || die "helixsr.dll carries no Vulkan kernels (the network was not built with --vulkan)"
fi

# --- install: a complete new folder, then swapped in ---
stage 98 "installing into $DEST"
NEW="$WORK/install"
mkdir -p "$NEW/fsr4"
if [ -f "$DLL" ]; then
    mkdir -p "$NEW/dlss"
    cp "$DLL" "$NEW/dlss/helixsr.dll"
    [ -f "$INI" ] && cp "$INI" "$NEW/dlss/helixsr.ini"
fi
cp "$FSR4" "$NEW/fsr4/amd_fidelityfx_upscaler_vk.dll"
for f in LICENSE SOURCE.md THIRD_PARTY_NOTICES.md; do
    [ -f "$REL/$f" ] && cp "$REL/$f" "$NEW/$f"
done
cat > "$NEW/manifest.json" <<EOF
{
  "version": "$VERSION",
  "installed": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "dlss_sha256": "$([ -f "$NEW/dlss/helixsr.dll" ] && sha256sum "$NEW/dlss/helixsr.dll" | cut -d' ' -f1)",
  "fsr4_sha256": "$(sha256sum "$NEW/fsr4/amd_fidelityfx_upscaler_vk.dll" | cut -d' ' -f1)",
  "note": "dlss/helixsr.dll contains NVIDIA's DLSS network built on this PC: do not share it"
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
