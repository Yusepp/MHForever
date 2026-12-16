# 00 — Overview and scope

## 1. What MHForever is

One native SDL3 launcher starts eleven programs on 64-bit Windows and Linux. Each program runs a particular
edition of a PSP game. The launcher checks the player's image against the supported editions, prepares the
executable and remembers the settings for that copy.

- [Freedom Unite](06-mhfu-module.md) (`games/mhfu`) covers Europe, North America, Japan and FUComplete.
- [Freedom](16-mhf1-module.md) (`games/mhf1`) covers the same three regions and four Freedom DX editions.

The [recompiler](04-recompiler.md) translates the game to C++ ahead of time. The [PSP runtime](05-runtime-hle.md)
provides the system calls and can interpret code missed by static analysis. Each game supplies its own symbol maps,
hooks and enhancements. The launcher and game programs read the player's files locally.

## 2. What it is not

- Not a general PSP emulator (it does not load arbitrary ISOs; only titles with a module).
- Not a remake or clean-room reimplementation.
- It does not include or download game assets.

## 3. Why static recompilation (and not manual decompilation)

| Approach | Example | Cost | Result |
|---|---|---|---|
| Matching decompilation | Ship of Harkinian (Ocarina of Time), SM64 | Years per game | Readable source, best for mods |
| **Static recompilation** | Zelda64Recomp (N64Recomp), Ace Combat X (PSP), GTA VCS (PSPRecomp) | Weeks-months per game | Native executable; code is a literal translation |
| Emulation | PPSSPP | Already exists | Not what we want |

Recompilation is the only approach that scales to "several games". The existing 2nd G decompilation (`tclamb/mhp2g-decomp`)
is used as a **knowledge source** (names, structures), not as the base of the port.

## 4. Glossary

- **Allegrex**: the PSP's MIPS32 CPU. **VFPU**: its vector coprocessor (COP2).
- **GE**: Graphics Engine, the PSP GPU (32-bit command lists).
- **HLE**: High-Level Emulation; reimplementing OS functions (sceKernel*, sceIo*…) on the host instead of emulating hardware.
- **NID**: 32-bit identifier of each function imported from a PSP system library.
- **EBOOT.BIN / BOOT.BIN**: main executable in `PSP_GAME/SYSDIR/`. EBOOT is usually encrypted; BOOT.BIN is an unencrypted copy
  in some early games and zero-filled in later ones (zero-filled in FU EU).
- **Overlay**: a block of code+data loaded at runtime into a fixed address region, replacing another overlay. FU uses ~300.
- **Profile / game module**: everything title-specific (`games/<id>/`).
- **Region**: a market variant of the game with its own disc ID (ULES01213, ULUS10391, ULJM05500…).
- **Ad-hoc**: the PSP's local wireless multiplayer, which we tunnel over the internet.

## 5. Where to go next

- [Build the tools and a game](../BUILDING.md) or follow a disc image through the [architecture](02-architecture.md).
- [Frame timing](../FRAMEGEN.md) explains the difference between a game tick, a rendered frame and a generated picture.
- [Launcher settings](07-launcher-ux.md) and [multiplayer](08-multiplayer.md) cover controls, saves and online play.
- The [roadmap](10-roadmap.md) tracks completed work and open questions.
