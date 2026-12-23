<h1 align="center">
  <img src="assets/branding/banner.png" alt="MHForever" width="720">
</h1>

[![CI](https://github.com/Yusepp/MHForever/actions/workflows/ci.yml/badge.svg)](https://github.com/Yusepp/MHForever/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Yusepp/MHForever)](https://github.com/Yusepp/MHForever/releases)
[![License: GPL-3.0-or-later](https://img.shields.io/github/license/Yusepp/MHForever)](LICENSE)

**Monster Hunter Freedom Unite and Monster Hunter Freedom on Windows and Linux.**

This is Yusepp’s fork of [MHForever](https://github.com/Mango77x/MHForever).
It runs the PSP games as native 64-bit PC programs. One launcher sets up your copies, remembers the settings for
each one and starts the right program. This fork focuses on Vulkan rendering, smoother motion and optional changes
to the way you play Freedom Unite.

> Unofficial and independent of Capcom and Sony. You need your own legitimate copy of each game.
> MHForever reads the game data from your disc image. It includes no game assets or fan patches.
> “Monster Hunter” belongs to its owner and is used here to identify compatible games.

## Supported games

| Game | Release | Status |
|---|---|---|
| **Monster Hunter Freedom Unite** | Europe (`ULES01213`, v1.01), North America (`ULUS10391`, v1.01) | Playable |
| Monster Hunter Portable 2nd G | Japan (`ULJM05500`, v1.01), also with FUComplete v1.4.0 | Playable |
| **Monster Hunter Freedom** | Europe (`ULES00318`, v1.01), North America (`ULUS10084`, v1.00) | Playable |
| Monster Hunter Portable | Japan (`ULJM05066`, v1.03) | Playable |
| Freedom DX v1.8.6 | Europe, North America and Japan, including the English translation of the Japanese edition | Playable |

Both downloads include all four Freedom Unite programs and all seven Freedom programs. Check the
[release notes](https://github.com/Yusepp/MHForever/releases/latest) to see which games received changes.

## Features

- **Controls.** Use a controller or keyboard. Change the bindings in **Game settings → Controls** or press Esc
  while playing. Freedom Unite also has analog and mouse cameras and adjustable controller rumble.
- **Picture.** Choose a font under **Game settings → Display** or add a PPSSPP texture pack under **Graphics**.
  Packs are optional and supplied separately.
- **Online play** is experimental. Meet other players on a PSP ad hoc server, share a private room code or
  add friends by code and invite them from the launcher.

In **Freedom Unite**, open **Game settings** for the copy you want to change.

- **Display** sets the resolution, widescreen view and hunting HUD size. The game still advances about 30 times
  a second. Vulkan can draw the camera and characters more often, even with frame generation off.
  [Frame generation](FRAMEGEN.md) adds pictures between rendered frames. FSR4 is a separate, optional download.
- **Graphics** lets you choose a preset or adjust shadows, lighting and fog individually. High uses two shadow
  maps for near and distant scenery. Ultra adds ray tracing on supported GPUs.
- **Gameplay** includes gathering indicators, glowing mining spots (FUComplete), hold to gather or carve, key quest
  markers, a sharpness gauge, hunting horn songs and smithy trees. Options vary by edition.
- **Perf. Monitor** shows frame times and frame rates while you play.

## How to play

1. Download the [latest release of this fork](https://github.com/Yusepp/MHForever/releases/latest) for Windows or
   [Linux](BUILDING.md#running-on-linux) and extract the whole archive.
2. Open `MHForever.exe` on Windows or `./MHForever` on Linux. Add your own uncompressed `.iso` of a supported game.
   For FUComplete or Freedom DX, apply the patch to your own image first.
3. The launcher checks the image and prepares the executable locally. For Freedom DX event quests, choose the
   patch’s `FDXDAT` folder under **Game settings → Gameplay**. Press **Play**.

**Saves** use the PSP format. Import a matching save under **Game settings → Saves & Copy**. The default folders
are `Documents\MHForever\saves` on Windows and `~/.local/share/MHForever/saves` on Linux. Keep a backup before
changing editions. A save that loads in FUComplete can fail to decrypt in the original Japanese game.

**Keyboard.** The arrows move the D-pad and WASD moves the analog stick. K/L/J/I are cross/circle/square/triangle,
Q/E are L/R, Enter is Start and Backspace is Select.

**From a terminal**, use `MHForever-cli --list` to find your copies and `MHForever-cli --play ULES01213` to start
the European Freedom Unite. On Linux, run `./MHForever-cli` from the extracted folder.

## What this is

Static recompilation translates each game’s PSP instructions to C++ ahead of time. The desktop program runs that
code and provides the PSP services the game calls. The game still reads maps, music and other assets from your image.

Developed with AI assistance.

## For developers and contributors

Start with [Building from source](BUILDING.md) and [Contributing](CONTRIBUTING.md).
The [roadmap](docs/10-roadmap.md) records what has shipped in this fork.

| How it works | Games and launcher |
|---|---|
| [Overview](docs/00-overview.md) | [Freedom Unite and FUComplete](docs/06-mhfu-module.md) |
| [Architecture](docs/02-architecture.md) | [Freedom and Freedom DX](docs/16-mhf1-module.md) |
| [PSP platform](docs/03-psp-platform.md) | [Launcher, controls and Steam Deck](docs/07-launcher-ux.md) |
| [Recompiler](docs/04-recompiler.md) | [Multiplayer](docs/08-multiplayer.md) |
| [Runtime and rendering](docs/05-runtime-hle.md) | [Rooms and friends](docs/14-rooms-and-friends.md) |
| [Vulkan design history](VULKAN.md) | [Frame timing and FSR4](FRAMEGEN.md) |

## Special thanks

- **[theguyser](https://github.com/theguyser)**, author of pokke (a port of the Japanese
  release of the same game): the PSP save-data cryptography that lets MHForever read and write saves in the PSP and PPSSPP
  format comes from his project, shared with his permission, along with his time and advice.
- **[sodomon2](https://github.com/sodomon2)**, for the Linux packaging, the desktop integration and the launcher fixes that
  came with them (pull request #7), the keyboard bindings in the launcher (#9), the movies (#12) and the language choice
  (#20).
- **[ibonplix](https://github.com/ibonplix)**, for the first texture pack support (pull request #39): the PPSSPP quick hash, the
  KTX2 decoding and the launcher setting that the HD textures are built on; and for the projected shadows (#90), tuned zone
  by zone across the maps.
- **[Pablo1517](https://github.com/Pablo1517)**, for the hunting horn songs card (pull request #49), the true weapon values
  (#44), keeping the volumes changed in the in-game menu (#45), the fast supply box (#59), browsing the smithy with its
  panels open (#60, with the recompiler's instruction patches) and its improved layout (#62), and the analog camera (#68,
  with the recompiler's call patches), and for the generated region data the game's host reads the region maps through.
- **[SilverJolteon](https://github.com/SilverJolteon/FreedomDX)**, whose Freedom DX patch for Freedom (options, event quests, fixes) MHForever
  runs as its own copy of the game: the player patches their own European, North American or Japanese image with Freedom DX's xdelta and chooses its
  FDXDAT folder in Game settings. Nothing of Freedom DX is included.
- **[The FUComplete team](https://fucomplete.github.io)** ([FUComplete/Patch](https://github.com/FUComplete/Patch)), whose fan patch for the Japanese release (its English translation, events and options) MHForever
  runs as its own copy of the game: the player patches their own image with FUComplete's tool, and the launcher sets its
  options.
- **Kaneda**, for the HD text MHForever ships (the game's character map at 16 times its size and every character of
  the font, accents and Japanese included, at 8 times), and for the texture pack ideas.
- **Mobilozor**, for proving HD texture packs on MHForever first (on SteamOS), and for the audit and
  test logs shared with the project.
- **[TeamGDB's Yakumo](https://github.com/TeamGDB/Yakumo)** (MIT), whose frame interpolation MHForever's is ported from, and
  whose texture packs showed how to load them without holding the game up.
- **[PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp)**, the static recompiler framework this project is built on.
- **[PPSSPP](https://github.com/hrydgard/ppsspp)**, for the executable decryption, the texture pack format, as the reference for how the PSP behaves, and for the
  ad hoc online play its players keep alive: MHForever plays on the same servers, and the launcher's list of servers comes
  from the one PPSSPP publishes.
- **[FFmpeg](https://ffmpeg.org)**, whose libavcodec decodes the movie pictures and sound and the game's music.
- **[Kethen](https://github.com/Kethen)**, for [aemu_postoffice](https://github.com/Kethen/aemu_postoffice), the client and the
  protocol that PSP ad hoc servers speak, which MHForever's online play uses (GPL-3.0, [local changes](third_party/aemu_postoffice/NOTICE.md),
  with [ENet](https://github.com/zpl-c/enet), MIT).
- **The volunteers who run the PSP ad hoc servers** for the PPSSPP community, and in particular those MHForever lists:
  Socom (socom.cc), Madness Gaming Network (psp.mgn.pub), Games Nexus (adhoc.gamesnexus.ovh), Psi-Hate (psi-hate.com)
  and Neko PSP (cat.wjg.jp).
- **[tclamb/mhp2g-decomp](https://github.com/tclamb/mhp2g-decomp)**, the matching decompilation of *Monster Hunter Portable 2nd G*,
  whose documented formats and names helped a great deal.
- Everyone who tested the releases and reported problems on GitHub, Reddit and Discord.

The full list of third-party code and its licenses is in [THIRD_PARTY.md](THIRD_PARTY.md).

## License

GPL-3.0-or-later (see `LICENSE`). Third-party components keep their own licenses (see `THIRD_PARTY.md`).
