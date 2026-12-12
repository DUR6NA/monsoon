# Bundled fonts

These fonts are compiled into `monsoon_font` (see `src/font/embed_fonts.cmake`)
and exposed through `mn::font::embedded_fonts()`. All are licensed under the
SIL Open Font License 1.1; the license texts are next to the fonts.

| File | Family / weight | Version | Source |
|------|-----------------|---------|--------|
| `Inter-Regular.ttf` | Inter 400 | 4.1 | https://github.com/rsms/inter/releases/tag/v4.1 (`Inter-4.1.zip`, `extras/ttf/`) |
| `Inter-Medium.ttf` | Inter 500 | 4.1 | same |
| `Inter-SemiBold.ttf` | Inter 600 | 4.1 | same |
| `Inter-Bold.ttf` | Inter 700 | 4.1 | same |
| `JetBrainsMono-Regular.ttf` | JetBrains Mono 400 | 2.304 | https://github.com/JetBrains/JetBrainsMono/releases/tag/v2.304 (`fonts/ttf/`) |

Licenses: `Inter-LICENSE.txt` (Inter), `JetBrainsMono-OFL.txt` (JetBrains Mono).

To add a font, drop the file here and add it to the `_fonts` list in
`src/font/CMakeLists.txt`.
