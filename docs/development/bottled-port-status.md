# Bottled Shaders features in the Vulkan renderer

For developers working on the features this fork adds on top of Community Shaders. All of them run in the render graph, except the ones the
renderer replaces and the parts listed here. [porting-features.md](./porting-features.md) explains how a port is written.

A feature without a port overrides `Feature::HasRenderGraphPort()` to return `false`. It then installs no hooks, creates no resources and sets no
shader define. Its settings still load and save, and the menu says it isn't available in the Vulkan renderer yet.

## Replaced by the scene renderer

| Feature | Replaced by |
|---|---|
| HiZ Occlusion | Drawcall Limit Fix culls every view on the GPU against its own depth pyramid |
| Tree Instancing | Drawcall Limit Fix draws all scene objects with indirect draws |

These stay in the tree only so their settings survive. Remove them once upstream has merged the renderer.

## Done another way

Light Bleed Fix (`LightBleedFix.dll`) draws depth cubes round the lights it marks on the D3D11 context, which draws no scene here. Community
Shaders makes the cubes itself from the walls, floors and doors in a light's reach, for the sixteen marked lights nearest to the camera.

Reverse Z belongs to the depth target. While it is on, every `D32_FLOAT_S8X24` target is reversed and every other depth (shadow maps, occlusion
maps, terrain pages) is standard. `RenderGraph::ReversedDepth` mirrors the pipelines, clears, viewports and cameras of those targets, and culling
stays in standard depth: the depth pyramids store `1 - depth`. A shader that reads the scene depth goes through `SharedData::GetScreenDepth` or
`FrameBuffer::ToStandardDepth`, and compares with `FrameBuffer::FarPlaneDepth` to find the sky.

## Missing from ported features

This part of a running feature has no port.

| Feature | Missing |
|---|---|
| Effects 11 | Encrypted KIEFX presets such as Silent Horizons: their extender hands out compiled D3D11 effects, and the graph needs the source ([org-fx-runtime.md](./org-fx-runtime.md)) |

Screen Space GI stands down while Radiance Cascades is installed. Procedural Aurora steps aside while Procedural Night Sky draws its own aurora.

## Compiling a ported shader with DXC

Compute and fullscreen programs build as HLSL 2021 and the scene shaders as HLSL 2018, so code that FXC accepts can fail:

- `?:`, `&&` and `||` take scalars only in HLSL 2021. Use `lerp` with `step`, `select`, `and`, `or`, or `all`/`any`.
- Qualify a constant of a namespace that is reopened in another file.
- The offline FXC checks don't cover this. Build each variant with DXC too.
