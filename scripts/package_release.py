#!/usr/bin/env python3
"""Assemble a release archive from binaries built elsewhere.

  package_release.py --launcher <MHForever[.exe]> --game <mhfu[.exe]> --fonts <fonts dir> [--fonts <dir>...]
                     --japanese-font <build>/_deps/fonts/NotoSansJP-Regular.otf
                     [--ffmpeg-dlls <dir>] [--fsr-plugins <build>/plugins/fsr] [--platform windows|linux] [--version <version>] [--out <dir>]

The version defaults to the one in `project(MHForever VERSION ...)` (CMakeLists.txt), so archives, the launcher and the
core program never drift apart; pass --version only to override it.

The archive contains our programs, the free fonts (with Noto Sans JP, which the build downloads rather than keeps in the
repository: the launcher's and the game's Japanese text), the project and third-party licenses and a player README. On Windows
it also carries FFmpeg's DLLs (--ffmpeg-dlls, the folder CMake copies them to), because the game loads them from its own
folder and a clean PC has none. It carries tools/install-helixsr.sh (Linux) or tools/install-helixsr.ps1 (Windows),
with which the launcher fetches HelixSR's FSR4 on the player's PC: HelixSR itself is never in the archive. With
--fsr-plugins it carries plugins/fsr: on Linux, the bridge built from third_party/ffx_vk_linux (Windows loads HelixSR's
DLL itself). With --sensor-service (Windows) it carries mhf-sensors.exe, the service the launcher installs with the PawnIO
driver when the player turns the CPU temperature on; PawnIO itself is never in the archive. It never contains game data:
the script refuses disc images, executables other than our programs, and anything it does not know.

Windows produces MHForever-<version>-windows-x64.zip; Linux produces MHForever-<version>-linux-x64.tar.gz.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import time
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
# Where the launcher looks for HelixSR's installer (Launcher::helixsr_script), per platform
HELIXSR_INSTALLER = {"linux": "tools/install-helixsr.sh", "windows": "tools/install-helixsr.ps1"}
FSR_BRIDGE = "libffx_vk_linux.so"
# What the bridge may need from the player's system (anything else, such as a shared SPIR-V Tools, few PCs have).
FSR_BRIDGE_NEEDS = {"libcrypto.so.3", "libdrm.so.2", "libdrm_amdgpu.so.1", "libstdc++.so.6", "libm.so.6", "libgcc_s.so.1",
                    "libc.so.6", "ld-linux-x86-64.so.2"}
LICENSES = {
    "LICENSE": ROOT / "LICENSE",
    "THIRD_PARTY.md": ROOT / "THIRD_PARTY.md",
    "licenses/psprecomp-LICENSE.txt": ROOT / "third_party/psprecomp/LICENSE",
    "licenses/ppsspp_prx-NOTICE.md": ROOT / "third_party/ppsspp_prx/NOTICE.md",
    "licenses/pokke_save_crypto-LICENSE.txt": ROOT / "third_party/pokke_save_crypto/LICENSE",
    # The online client (GPL-3.0, the same licence as the programs) and ENet, which it includes (MIT, below).
    "licenses/aemu_postoffice-NOTICE.md": ROOT / "third_party/aemu_postoffice/NOTICE.md",
    # FFmpeg's own licence and source note. On Windows the library travels as DLLs (below, with their LGPL-3 text); on
    # Linux it is linked into the programs.
    "licenses/FFmpeg-SOURCE.txt": ROOT / "third_party/ffmpeg/FFmpeg-SOURCE.txt",
    "licenses/FFmpeg-LICENSE.txt": ROOT / "third_party/ffmpeg/FFmpeg-LICENSE.txt",
}

# Platform -> (launcher name, game name, player README, archive suffix).
PLATFORMS = {
    "windows": ("MHForever.exe", "mhfu.exe", "dist/PLAYER_README.txt", "windows-x64"),
    "linux": ("MHForever", "mhfu", "dist/PLAYER_README_LINUX.txt", "linux-x64"),
}


# ENet keeps its MIT notice inside the vendored header only: the archive carries that comment as a text file.
ENET_HEADER = ROOT / "third_party/aemu_postoffice/ext/enet/enet.h"


def enet_license() -> bytes:
    """ENet's licence, from the comment at the top of `enet.h` (from "The MIT License" to the end of the comment)."""
    lines = ENET_HEADER.read_text(encoding="utf-8").splitlines()
    start = next((i for i, line in enumerate(lines) if "The MIT License" in line), None)
    end = next((i for i, line in enumerate(lines) if line.strip() == "*/"), None)
    if start is None or end is None or end <= start:
        raise SystemExit(f"error: cannot find ENet's licence in {ENET_HEADER}")
    text = "\n".join(line.strip().removeprefix("*").removeprefix(" ").rstrip() for line in lines[start:end]).strip()
    return ("ENet (zpl-c/enet v2.7.0), included in the online client\n\n" + text + "\n").encode("utf-8")


def ffmpeg_dll_names() -> list[str]:
    """The DLLs the Windows build of FFmpeg is made of, read from `set(MHF_FFMPEG_WINDOWS_DLLS ...)` in cmake/ffmpeg.cmake
    (the one place that names them, so the pin and the archive never drift apart)."""
    text = (ROOT / "cmake/ffmpeg.cmake").read_text(encoding="utf-8")
    match = re.search(r"^set\(\s*MHF_FFMPEG_WINDOWS_DLLS\s+([^)]+)\)", text, re.MULTILINE)
    if match is None:
        raise SystemExit("error: cannot read MHF_FFMPEG_WINDOWS_DLLS from cmake/ffmpeg.cmake")
    return [f"{name}.dll" for name in match.group(1).split()]


def project_version() -> str:
    """The single source of truth for the version: `project(MHForever VERSION x.y.z)` in CMakeLists.txt."""
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"^project\(\s*MHForever\s+VERSION\s+([0-9][0-9.]*)\b", text, re.MULTILINE)
    if match is None:
        raise SystemExit("error: cannot read project(MHForever VERSION ...) from CMakeLists.txt")
    return match.group(1)


def check_inputs(args, launcher_name: str, game_name: str) -> dict[str, pathlib.Path] | None:
    files: dict[str, pathlib.Path] = {launcher_name: args.launcher, game_name: args.game}
    fonts: list[pathlib.Path] = []
    for folder in args.fonts:
        if not folder.is_dir():
            print(f"error: {folder} is not a folder", file=sys.stderr)
            return None
        fonts += sorted(folder.iterdir())
    for font in fonts:
        if font.is_dir() and font.name == "hd-text":  # the HD text, a texture pack drawn with the game's font
            for image in sorted(font.iterdir()):
                if image.suffix.lower() in {".png", ".ini"}:
                    files[f"fonts/hd-text/{image.name}"] = image
        elif font.suffix.lower() in {".ttf", ".otf"} or font.name == "LICENSE" or font.name.startswith("LICENSE-"):
            files[f"fonts/{font.name}"] = font
        else:
            print(f"error: unexpected file in the fonts folder: {font.name}", file=sys.stderr)
            return None
    # Noto Sans JP is downloaded by the build (cmake/fonts.cmake); its licence is kept in the repository.
    if not args.japanese_font.is_file():
        print(f"error: missing Noto Sans JP: {args.japanese_font}", file=sys.stderr)
        return None
    files["fonts/NotoSansJP-Regular.otf"] = args.japanese_font
    files["fonts/LICENSE-NotoSansJP"] = ROOT / "third_party" / "fonts" / "noto-sans-jp" / "LICENSE"
    if args.platform == "windows":
        if args.ffmpeg_dlls is None:
            print("error: the Windows archive needs FFmpeg's DLLs: pass --ffmpeg-dlls <folder CMake copied them to>",
                  file=sys.stderr)
            return None
        for dll in ffmpeg_dll_names():
            files[dll] = args.ffmpeg_dlls / dll
        # The DLLs are an LGPL-3.0-or-later build (--enable-version3), unlike the LGPL-2.1 text every archive carries.
        files["licenses/FFmpeg-LICENSE-LGPLv3.txt"] = ROOT / "third_party/ffmpeg/FFmpeg-LICENSE-LGPLv3.txt"
    elif args.ffmpeg_dlls is not None:
        print("error: --ffmpeg-dlls is for the Windows archive; Linux links FFmpeg statically", file=sys.stderr)
        return None
    installer = HELIXSR_INSTALLER[args.platform]
    files[installer] = ROOT / "scripts/helixsr" / pathlib.PurePosixPath(installer).name
    if args.fsr_plugins is not None and not add_fsr_plugins(args, files):
        return None
    files.update(LICENSES)
    for name, path in files.items():
        if not path.is_file():
            print(f"error: missing {name}: {path}", file=sys.stderr)
            return None
        if path.suffix.lower() in {".iso", ".cso", ".zso", ".bin", ".elf", ".prx", ".pbp"}:
            print(f"error: refusing to package {path.name}", file=sys.stderr)
            return None
    return files


def add_fsr_plugins(args, files: dict[str, pathlib.Path]) -> bool:
    folder = args.fsr_plugins
    files["licenses/FidelityFX-SDK-LICENSE.txt"] = ROOT / "third_party/ffx_api/LICENSE.txt"  # (its API headers)
    if args.platform == "linux":
        bridge = folder / FSR_BRIDGE
        if not bridge.is_file():
            print(f"error: missing {bridge}", file=sys.stderr)
            return False
        readelf = shutil.which("readelf")
        if readelf is not None:
            dynamic = subprocess.run([readelf, "-d", str(bridge)], capture_output=True, text=True, check=True).stdout
            needed = set(re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", dynamic))
            if needed - FSR_BRIDGE_NEEDS:
                print(f"error: {bridge} needs {', '.join(sorted(needed - FSR_BRIDGE_NEEDS))}, which most PCs lack "
                      "(build it where SPIR-V Tools is static and OpenSSL is 3.x)", file=sys.stderr)
                return False
        files[f"plugins/fsr/{FSR_BRIDGE}"] = bridge
        files["licenses/ffx-vk-linux-LICENSE.txt"] = ROOT / "third_party/ffx_vk_linux/LICENSE"
        files["licenses/ffx-vk-linux-NOTICE.md"] = ROOT / "third_party/ffx_vk_linux/NOTICE.md"
    return True


def write_zip(path: pathlib.Path, folder: str, readme: str, files: dict[str, pathlib.Path]) -> None:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.writestr(f"{folder}/README.txt", readme.replace("\n", "\r\n"))
        z.writestr(f"{folder}/licenses/enet-LICENSE.txt", enet_license().replace(b"\n", b"\r\n"))
        for name, source in files.items():
            z.write(source, f"{folder}/{name}")


def write_tarball(path: pathlib.Path, folder: str, readme: str, files: dict[str, pathlib.Path],
                  executables: set[str]) -> None:
    with tarfile.open(path, "w:gz", compresslevel=9) as t:
        readme_bytes = readme.encode("utf-8")
        info = tarfile.TarInfo(f"{folder}/README.txt")
        info.size = len(readme_bytes)
        info.mode = 0o644
        info.mtime = int(time.time())
        t.addfile(info, io.BytesIO(readme_bytes))
        enet = enet_license()
        info = tarfile.TarInfo(f"{folder}/licenses/enet-LICENSE.txt")
        info.size = len(enet)
        info.mode = 0o644
        info.mtime = int(time.time())
        t.addfile(info, io.BytesIO(enet))
        for name, source in files.items():
            info = t.gettarinfo(str(source), arcname=f"{folder}/{name}")
            if info is None:  # only symlinks can fail here, and the inputs are regular files
                continue
            info.mode = 0o755 if name in executables else 0o644
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            with source.open("rb") as handle:
                t.addfile(info, handle)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--version", default=None,
                    help="release version (default: the version in CMakeLists.txt)")
    ap.add_argument("--launcher", required=True, type=pathlib.Path)
    ap.add_argument("--game", required=True, type=pathlib.Path)
    ap.add_argument("--game-us", type=pathlib.Path, default=None,
                    help="the North America program (mhfu-us[.exe]); the archive carries one program per region")
    ap.add_argument("--game-jp", type=pathlib.Path, default=None,
                    help="the Japanese program (mhfu-jp[.exe])")
    ap.add_argument("--game-fuc", type=pathlib.Path, default=None,
                    help="the program for Japanese images patched with FUComplete (mhfu-fuc[.exe]); only with its "
                         "authors' agreement (docs/06-mhfu-module.md section 2.1)")
    ap.add_argument("--game-mhf1", type=pathlib.Path, default=None,
                    help="the Freedom program (mhf1[.exe]): another game, one program per region as for Freedom Unite")
    ap.add_argument("--game-mhf1-us", type=pathlib.Path, default=None, help="Freedom's North America program (mhf1-us[.exe])")
    ap.add_argument("--game-mhf1-jp", type=pathlib.Path, default=None,
                    help="the Japanese program of Freedom (Monster Hunter Portable, mhf1-jp[.exe])")
    ap.add_argument("--game-mhf1-fdx", type=pathlib.Path, default=None,
                    help="the Freedom DX program (mhf1-fdx[.exe]): a European image patched with Freedom DX")
    ap.add_argument("--game-mhf1-fdx-us", type=pathlib.Path, default=None,
                    help="Freedom DX on the North American image (mhf1-fdx-us[.exe])")
    ap.add_argument("--game-mhf1-fdx-jp", type=pathlib.Path, default=None,
                    help="Freedom DX on the Japanese image, original Japanese (mhf1-fdx-jp[.exe])")
    ap.add_argument("--game-mhf1-fdx-en", type=pathlib.Path, default=None,
                    help="Freedom DX on the Japanese image, English translation (mhf1-fdx-en[.exe])")
    ap.add_argument("--launcher-cli", type=pathlib.Path, default=None,
                    help="the launcher without a window (MHForever-cli[.exe]): installs and starts the game from a "
                         "terminal or Steam's game mode, without a display")
    ap.add_argument("--sensor-service", type=pathlib.Path, default=None,
                    help="Windows: the sensor service (mhf-sensors.exe) the launcher installs, with PawnIO, when the "
                         "player turns the CPU temperature on")
    ap.add_argument("--fonts", required=True, type=pathlib.Path, action="append",
                    help="a folder of fonts (repeatable)")
    ap.add_argument("--ffmpeg-dlls", type=pathlib.Path, default=None,
                    help="Windows: the folder holding FFmpeg's DLLs (CMake copies them to <build>/bin)")
    ap.add_argument("--japanese-font", required=True, type=pathlib.Path,
                    help="Noto Sans JP Regular, as cmake/fonts.cmake downloaded it (<build>/_deps/fonts/NotoSansJP-Regular.otf)")
    ap.add_argument("--fsr-plugins", type=pathlib.Path, default=None,
                    help="the plugins/fsr folder the build made (<build>/plugins/fsr): on Linux, the bridge to HelixSR's "
                         "FSR4; without it the archive has no upscaling")
    ap.add_argument("--platform", choices=sorted(PLATFORMS), default="windows",
                    help="target platform of the programs (default: windows)")
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path("."))
    args = ap.parse_args()
    if args.version is None:
        args.version = project_version()
    if not re.fullmatch(r"\d+\.\d+\.\d+(-[A-Za-z0-9.]+)?", args.version):
        print("error: --version must look like 0.1.0", file=sys.stderr)
        return 2

    launcher_name, game_name, readme_name, suffix = PLATFORMS[args.platform]
    files = check_inputs(args, launcher_name, game_name)
    if files is None:
        return 2
    programs = {game_name}
    for market, program in (("us", args.game_us), ("jp", args.game_jp), ("fuc", args.game_fuc)):
        if program is None:
            continue
        name = game_name.replace("mhfu", f"mhfu-{market}")
        files[name] = program
        programs.add(name)
        if not program.is_file():
            print(f"error: missing {name}: {program}", file=sys.stderr)
            return 2
    for variant, program in (("mhf1", args.game_mhf1), ("mhf1-us", args.game_mhf1_us), ("mhf1-jp", args.game_mhf1_jp),
                             ("mhf1-fdx", args.game_mhf1_fdx), ("mhf1-fdx-us", args.game_mhf1_fdx_us),
                             ("mhf1-fdx-jp", args.game_mhf1_fdx_jp), ("mhf1-fdx-en", args.game_mhf1_fdx_en)):
        if program is None:
            continue
        name = game_name.replace("mhfu", variant)
        if not program.is_file():
            print(f"error: missing {name}: {program}", file=sys.stderr)
            return 2
        files[name] = program
        programs.add(name)

    if args.launcher_cli is not None:
        name = launcher_name.replace("MHForever", "MHForever-cli", 1)
        if not args.launcher_cli.is_file():
            print(f"error: missing {name}: {args.launcher_cli}", file=sys.stderr)
            return 2
        files[name] = args.launcher_cli
        programs.add(name)

    if args.sensor_service is not None:
        if args.platform != "windows" or not args.sensor_service.is_file():
            print(f"error: --sensor-service needs Windows and an existing mhf-sensors.exe: {args.sensor_service}",
                  file=sys.stderr)
            return 2
        files["mhf-sensors.exe"] = args.sensor_service
        programs.add("mhf-sensors.exe")

    readme = (ROOT / readme_name).read_text(encoding="utf-8").replace("@VERSION@", args.version)
    folder = f"MHForever-{args.version}"
    args.out.mkdir(parents=True, exist_ok=True)
    if args.platform == "windows":
        path = args.out / f"{folder}-{suffix}.zip"
        write_zip(path, folder, readme, files)
    else:
        path = args.out / f"{folder}-{suffix}.tar.gz"
        write_tarball(path, folder, readme, files, {launcher_name, HELIXSR_INSTALLER["linux"]} | programs)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    (args.out / f"{path.name}.sha256").write_text(f"{digest}  {path.name}\n", encoding="utf-8")
    print(f"{path} ({path.stat().st_size / 1e6:.1f} MB)\nsha256 {digest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
