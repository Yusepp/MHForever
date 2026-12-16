# Building MHForever from source

Requirements: CMake ≥ 3.20, Ninja, Clang (Linux) or Visual Studio 2022 with clang-cl (Windows), Python 3 for repository checks.
The launcher is C++ like the rest (`-DMHF_BUILD_LAUNCHER=OFF` skips it); its TLS, crypto and screen-reader libraries
are pinned downloads built or linked statically (`cmake/friends.cmake`, `cmake/accesskit.cmake`).
The Linux CI build uses these Ubuntu packages.

```sh
sudo apt install ninja-build clang pkg-config libasound2-dev libgl1-mesa-dev libxkbcommon-dev libwayland-dev \
    libavcodec-dev libavutil-dev libssl-dev libdrm-dev spirv-tools spirv-headers
```

```sh
cmake --preset linux-clang        # or windows-clang / windows-msvc
cmake --build --preset linux-clang
ctest --preset linux-clang
```

The PSP test programs in `homebrew/` are built and run as tests when the [pspdev](https://github.com/pspdev/pspdev)
toolchain is installed (`PSPDEV` environment variable or `/opt/pspdev`). The SDL3 window/input/audio host is fetched and
built automatically (`-DMHF_WITH_SDL=OFF` to skip it).

FFmpeg is mandatory (it decodes the movies and the game's music). On Linux the build uses the FFmpeg the system already
has, through pkg-config: install its development files first (`libavcodec-dev` and `libavutil-dev` on Debian/Ubuntu,
`ffmpeg` on Arch). `-DMHF_FFMPEG=bundled` downloads a pinned release, checks its SHA-256 and builds it once, linked
statically, which is what a self-contained release archive does; Windows defaults to it. There is no option without
FFmpeg.

## Running on Linux

Extract the whole Linux archive and run `./MHForever`. SDL3 is linked into the programs and supports X11 and
Wayland. Keep the fonts and `plugins/fsr` beside the programs. Audio uses ALSA, including through PipeWire or
PulseAudio. For hardware rendering, install your GPU's Vulkan driver and the Vulkan loader.

If the launcher opens but the game exits, check `game.log` beside the launcher. The Vulkan backend checks for
Vulkan 1.3, dynamic rendering, synchronization2, shader demote, buffer device addresses and bindless descriptors.
For a rendering comparison, run the game command below with `--backend software` and then `--backend vulkan`.

To install a local build for the current user (launcher, game when it was built, fonts, desktop entry and icon):

```sh
cmake --install build/linux-clang --prefix ~/.local
```

## Developer build of Freedom Unite (local only)

This uses your own copy of the game and never produces anything that may be committed or shared
(see `CONTRIBUTING.md`).

1. Keep your ISO at hand. Players get the game's executable prepared by the launcher's installer (`MHForever --install <your.iso>`,
   see `docs/07-launcher-ux.md` §3b); developers can instead point the tools at a prepared executable (`docs/06-mhfu-module.md` §3).
2. Build the tools (`cmake --build --preset <preset>`), then generate the code:
   ```sh
   python games/mhfu/tools/prepare.py --iso <your.iso> --exe <decrypted EBOOT> --tools build/<preset>
   ```
   Output goes to `user_data/generated/<DISC_ID>/` (git-ignored).
3. Configure a separate build with the generated folder and build the `mhfu` target (large: about 1.4 million recompiled
   instructions; use all cores):
   ```sh
   cmake --preset <preset> -B build/game -DMHF_MHFU_GENERATED=user_data/generated/ULES01213 -DMHF_BUILD_TESTS=OFF
   cmake --build build/game --target mhfu
   ```
   For another edition pass `--region <id>` to `prepare.py` and use the matching generated folder and
   `-DMHF_MHFU_PROGRAM_NAME=<program>`. The build target stays `mhfu`.

   | Edition | Region folder | Program |
   |---|---|---|
   | Europe | `ULES01213` | `mhfu` |
   | North America | `ULUS10391` | `mhfu-us` |
   | Japan | `ULJM05500` | `mhfu-jp` |
   | FUComplete | `ULJM05500-FUC` | `mhfu-fuc` |

4. Run it: `build/game/games/mhfu/mhfu --iso <your.iso> --exe <decrypted EBOOT> --window`
   (`--dump-frames <dir>` saves PNGs of the screen, `--trace` logs every system call, `--seconds N` stops after N s).

Keyboard: arrows = D-pad, WASD = analog stick, K/L/J/I = cross/circle/square/triangle, Q/E = L/R, Enter = Start,
Backspace = Select. The launcher's Game settings → Controls changes them, and `--keymap "south=KeyK,east=KeyL,..."` does the
same from the command line (`--padmap` for the controller's buttons). Any controller SDL recognizes works (Xbox layout: A = cross, B = circle, X = square, Y = triangle).

### Trying online play (developers)

Online play talks to a PSP ad hoc server (PPSSPP's and aemu's protocol, `docs/08-multiplayer.md` section 1.2). It is off unless a server
is set, and nothing is contacted before the game first uses the ad hoc libraries:

- `mhfu ... --adhoc-server host[:port] [--adhoc-nick <name>] [--adhoc-mac AA:BB:CC:DD:EE:FF]`, or the environment variable
  `MHF_ADHOC_SERVER`; the launcher passes them from Settings → Online.
- `--adhoc-room CODE` (8 characters of Crockford base32, e.g. `K7QF-29XM`) plays in a private room: the game's halls are renamed so
  only players with the same code meet (`docs/14-rooms-and-friends.md` section 3).
- `MHF_TRACE_ADHOC=1` logs the ad hoc calls and, once a second, the datagrams read and sent; `=2` also dumps the start of every datagram.
- A local server to test against: build aemu_postoffice's reference server (commit in `third_party/aemu_postoffice/NOTICE.md`, directory
  `server_cpp`, C++20, clang or g++ on Linux or WSL) and run it. Its adhocctl port is 27312, the relay 27313, and `http://127.0.0.1:8888/data.json`
  shows who is connected (its log file is buffered; read the status page instead). In WSL2 build it with `steady_clock` in place of
  `high_resolution_clock`, or it drops every client when the clock is stepped (`docs/05-runtime-hle.md` section 5i).
- `MHF_ADHOC_TEST_SERVER=<host>` makes the test `psp_adhocctl_server` run two players against that server (datagrams, a stream, optionally
  `MHF_ADHOC_TEST_KEEPALIVE=1` and `MHF_ADHOC_TEST_JITTER=1`); without it the test is skipped.
- A second copy of the game on the same machine: run `mhfu.exe` again with another `--memstick` (a copy of the saves folder), `--name`,
  `--adhoc-nick` and `--adhoc-mac`, both pointing at the same server and entering the same room.
- PPSSPP as the other end: network on, the server's address set, and its "Try to use the packet relay of the server" setting forced on,
  changed with no game loaded (for a server that is not in PPSSPP's published list).

Enable the content guard once per clone. On Unix, Git needs the executable bit.

```sh
chmod +x .githooks/pre-commit
git config core.hooksPath .githooks
```

See [CONTRIBUTING.md](CONTRIBUTING.md) for the rules every change must follow.

## Making a release

Build from a clean `dev` checkout. Set the version in the root `CMakeLists.txt` before building. Use Release builds
and generate each edition separately. See the [Freedom and Freedom DX build](docs/16-mhf1-module.md) for the other
seven programs.

Run `python3 scripts/package_release.py --help` for the paths the packager accepts. Run it once per platform.
A complete release uses all of these inputs, even where the script accepts a smaller test package.

| Contents | Options |
|---|---|
| Launcher and terminal version | `--launcher`, `--launcher-cli` |
| Freedom Unite | `--game`, `--game-us`, `--game-jp`, `--game-fuc` |
| Freedom | `--game-mhf1`, `--game-mhf1-us`, `--game-mhf1-jp` |
| Freedom DX | `--game-mhf1-fdx`, `--game-mhf1-fdx-us`, `--game-mhf1-fdx-jp`, `--game-mhf1-fdx-en` |
| Fonts and licences | Repeat `--fonts` for Liberation Sans, Selawik, Sora and Manrope. Pass `--japanese-font <build>/_deps/fonts/NotoSansJP-Regular.otf`. |

### Windows

Use `--platform windows`, the `.exe` programs, `--ffmpeg-dlls` pointing to the folder containing the game’s DLLs
and `--sensor-service` pointing to `mhf-sensors.exe`. Extract the zip on Windows and check `MHForever-cli.exe --version`.

### Linux

Build with `-DMHF_FFMPEG=bundled` for static FFmpeg. Use `--platform linux` and point `--fsr-plugins` at the
portable bridge folder containing `libffx_vk_linux.so`. Extract the tarball and check `./MHForever-cli --version`.

Check both archives for the same eleven game programs, fonts, licences and absence of game data. Test the extracted
builds, verify `SHA256SUMS.txt` and publish both archives and the checksum file under the matching `vX.Y.Z` tag.
List any programs reused from an earlier release in the notes.

Release archives are always built by the maintainer on their own machine (for Linux: on a Linux install, a virtual
machine or WSL), never by CI and never by a third party, because they are programs people will run. CI only builds and
tests, and checks that the Linux archive layout still packages (it uses the core program as a stand-in for the game).

CI checks version tags (`vX.Y.Z`) and merges from `feat/*` or `feature/*` into `dev`. GitHub PRs run on close if merged.
For local merges, use `git merge --no-ff` and keep Git's default merge subject. CI looks for that subject anywhere
in the push because a fast-forward or a custom subject can look like an ordinary commit. Other pushes to `dev`
can show skipped jobs without starting a runner. Publishing the release does not repeat the tag checks.
