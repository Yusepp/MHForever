# Fonts

Free fonts used in place of the system fonts of the original hardware (which are never included, see CONTRIBUTING.md).

| Folder | Font | Version | License | Source |
|---|---|---|---|---|
| `liberation-sans/` | Liberation Sans Regular | 2.1.5 | SIL Open Font License 1.1 (`LICENSE`) | https://github.com/liberationfonts/liberation-fonts (TTF as distributed by Debian `fonts-liberation` 1:2.1.5) |
| `noto-sans-jp/` | Noto Sans JP Regular (the Japanese text sceLibFont draws where Liberation Sans has no glyph). Only the licence is stored here: the 4.5 MB font is downloaded by the build and checked against its SHA-256 (`cmake/fonts.cmake`) | 2.004 | SIL Open Font License 1.1 (`LICENSE`, copied as `LICENSE-NotoSansJP`) | https://github.com/notofonts/noto-cjk, tag `Sans2.004`, `Sans/SubsetOTF/JP/NotoSansJP-Regular.otf` |
| `selawik/` | Selawik Regular and Bold (`selawk.ttf`, `selawkb.ttf`): the performance overlay's font, Microsoft's open replacement for Segoe UI. Its arrows come from Liberation Sans | 1.01 | SIL Open Font License 1.1 (`LICENSE-Selawik`) | https://github.com/microsoft/Selawik, release `1.01`, `Selawik_Release.zip` |

The build copies these files next to each executable, into `fonts/`.
| `sora/` | Sora 400, 600, 700, 800 (`Sora-<weight>.ttf`): the launcher's display font | 2.000 (Fontsource 5.3.0, Latin subset) | SIL Open Font License 1.1 (`LICENSE-Sora`) | https://fontsource.org/fonts/sora, `@fontsource/sora` 5.3.0 `files/sora-latin-<weight>-normal.woff`, unwrapped from WOFF 1.0 to TTF without changes (the tables are only decompressed) |
| `manrope/` | Manrope 400, 500, 600, 700, 800 (`Manrope-<weight>.ttf`): the launcher's body font | 4.504 (Fontsource 5.3.0, Latin subset) | SIL Open Font License 1.1 (`LICENSE-Manrope`) | https://fontsource.org/fonts/manrope, `@fontsource/manrope` 5.3.0 `files/manrope-latin-<weight>-normal.woff`, unwrapped as above |
