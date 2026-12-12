# gfx — Monsoon's GPU renderer

Immediate-mode `DrawList` (logical pixels × device scale) rendered by a
`Renderer` backend:

| Backend | API | Shaders |
|---|---|---|
| `Backend::sdl_gpu` | Direct3D 12 (Windows), Vulkan (Linux, or Windows without D3D12) | `shaders/ui.hlsl` → DXIL / SPIR-V, precompiled |
| `Backend::opengl`  | OpenGL 3.3 core, else OpenGL ES 3.0 | `shaders/ui.glsl`, compiled at runtime |

All shading math lives once in `shaders/common.h` (written in the common
subset of HLSL and GLSL), so every backend produces the same pixels (measured:
≤ 2/255 difference on < 0.02% of pixels between D3D12, Vulkan, GL and GLES).
Blending is premultiplied `ONE, 1-SRC_ALPHA` in sRGB space, like browsers.

## Using it

```cpp
auto wr = mn::gfx::create_window_and_renderer("Monsoon", 1280, 800,
              SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
mn::gfx::DrawList dl;
while (running) {
    wait_for_events_or_animation();          // render only when something changed
    if (!wr.renderer->begin_frame()) continue; // minimised / device being recreated
    float s = wr.renderer->display_scale();
    dl.reset(s);
    dl.shadow(card, 12, 24, -6, {0, 0, 0, 110}, {0, 10});
    dl.rect(card, Paint::linear(180, top, bottom), 12, Border{1, hairline});
    dl.glyphs(atlas, glyph_quads, text_color);   // font module output
    wr.renderer->render(dl, background);
    wr.renderer->end_frame();
}
```

* **Window flags**: SDL_GPU needs none; OpenGL needs `SDL_WINDOW_OPENGL`.
  `create_window_and_renderer` handles the fallback (recreates the window with
  `SDL_WINDOW_OPENGL` when no SDL_GPU device can be created).
* **Threads**: all `Renderer` calls on the window's thread. A `DrawList` can be
  recorded anywhere, then passed to `render()`.
* **Text**: the font module rasterises into an R8 atlas created with
  `create_texture(w, h, TextureFormat::r8)` and updated with
  `update_texture()`; pass `GlyphQuad{dst rect (logical px), uv rect (0..1)}`
  spans to `DrawList::glyphs()`. Snap glyph origins to device pixels for
  crisp text (1 texel = 1 device pixel at `dst * device_scale`).
* **Textures**: RGBA8 input is straight alpha and premultiplied on upload. A
  CPU copy of every texture is kept so device loss (`reset_device()`) restores
  them transparently.
* **Screenshots**: `capture_png(path)` after `end_frame()` re-renders the last
  frame off-screen and writes a PNG (own DEFLATE encoder, `png.hpp`).

Environment overrides: `MONSOON_GFX_BACKEND=gl|gpu`, `MONSOON_GL_ES=1`
(force OpenGL ES), `MONSOON_GPU_DEBUG=1` (SDL_GPU validation layers).

## Shaders

Edit `shaders/common.h`, `ui.hlsl` or `ui.glsl`, then regenerate the embedded
headers (committed, so normal builds need no shader compiler):

```
python src/gfx/shaders/compile.py --dxc C:/path/to/dxc.exe
```

DXC comes from the official DirectXShaderCompiler release (includes SPIR-V
codegen and `dxil.dll`, which signs the DXIL).

## Demo

```
monsoon_gfx_demo                                       # interactive (V: vsync, R: reset device)
monsoon_gfx_demo --screenshot out.png --size 1280x800 --backend gpu|vulkan|gl [--scale 2] [--frames N]
monsoon_gfx_demo --bench 1000 --backend gpu            # 10k rects + 5k glyphs per frame
```

## Known limitations

* Translucent strokes double-blend where a polyline overlaps itself (joins
  are drawn as overlapping pieces); opaque strokes are exact.
* Path fills use a one-pixel outer AA fringe: edges are ~¼ px bolder than an
  exact box filter. SDF shapes (rects, circles, shadows, lines) are exact.
* Nested rounded clips keep only the innermost radius.
* One texture per draw call: alternating images and text atlases splits batches.
