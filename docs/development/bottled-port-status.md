# Bottled Shaders features in the Vulkan renderer

For developers porting the features this fork adds on top of Community Shaders. It lists what doesn't run in the render graph yet, why, and
which kind of port each one needs. [porting-features.md](./porting-features.md) explains how a port is written.

A feature without a port overrides `Feature::HasRenderGraphPort()` to return `false`. It then installs no hooks, creates no resources and sets no
shader define. Its settings still load and save, and the menu says it isn't available in the Vulkan renderer yet. Delete the override, and the
feature's row here, when its port lands.

## Not ported

| Feature | What it relied on | The port is |
|---|---|---|
| Snow Cover, Ice Cover | Textures bound for `Lighting.hlsl`, `BSLightingShader::SetupGeometry` | Frame textures and Lighting key bits. `Integrations/TerrainShadows/` and `Integrations/TerrainVariation/` show both |
| Snow Deformation | `SetupGeometry` on Lighting and Utility, a depth pass after `Main::RenderDepth` | Compute passes for the trail map, a frame texture, and the same displacement in the depth and colour builds |
| Radiance Cascades | Compute in `Prepass`, a voxel grid drawn with D3D11 | Compute passes; the voxel grid needs a view set ([view-sets.md](./view-sets.md)) or the ray scene ([ray-scene.md](./ray-scene.md)) |
| Radiance Reflections | Compute after Radiance Cascades | Compute passes, after Radiance Cascades |
| Neural Rendering | Compute, `SetupGeometry`, draws in `RenderPassImmediately` | Compute passes and a per-object record value |
| Capsule Shadows | Compute into the shadow mask | One compute pass. Its capsules come from actors, so they need a snapshot block |
| Particle Simulation | Compute and draws inside `RenderEffects` | Compute passes and a draw family |
| Heat Haze, Rainbows, Procedural Lightning, Procedural Night Sky | Draws inside `RenderEffects` | A pass each at the same point of the frame, with sky and weather values from a snapshot block |
| Camera FX, Night Eye | Passes around `Main::PostProcessing` and the interface | Stages in Post Processing's chain |
| Fur Shells | Repeated draws of a shape in `DrawIndexed` | A draw family |
| Soft Body | Extra vertex data bound in `SetupGeometry` | A vertex stream in the scene renderer, in the depth, shadow and colour builds |

## Replaced by the scene renderer

| Feature | Replaced by |
|---|---|
| HiZ Occlusion | Drawcall Limit Fix culls every view on the GPU against its own depth pyramid |
| Tree Instancing | Drawcall Limit Fix draws all scene objects with indirect draws |
| Reverse Z | Nothing: the renderer uses standard depth. It would have to change in the graph's cameras, pipelines and shaders at once |

These stay in the tree only so their settings survive. Remove them once upstream has merged the renderer.

## Waiting for another plugin

Light Bleed Fix reads cubemaps that `LightBleedFix.dll` binds on the D3D11 context. The renderer has no such context, so the plugin has to
publish them another way first.

## Missing from ported features

These parts of a running feature have no port yet.

| Feature | Missing |
|---|---|
| Effects 11 | Passes that run before the upscaler; `enbeffectprepass.fx`, `enbsunsprite.fx` and `enbunderwater.fx`; encrypted KIEFX presets such as Silent Horizons; ambient occlusion and indirect light amounts driven by the preset |
| Upscaling | DLSS sharpening, motion vector dilation and reactive masks; the runtime FSR 4 choice; the Reflex FPS cap at any value; frame generation options for menus, low refresh rates and VRR; the Debug section |
| Exponential Height Fog | Valley mist, weather colour on the world map, the fog history reset when the weather jumps |
| Light Limit Fix | Fire Color saturation, tint and brightness on placed fires |
| Interior Sun | Its own depth slices for interior volumetric light |
| TruePBR | Foliage subsurface scattering latch |
| Deferred | Debug View |
| Lighting shader | The cheaper lite and reflections variants |

Screen Space GI and Procedural Aurora run as Community Shaders has them. Screen Space GI stands in for Radiance Cascades.

## Compiling a ported shader with DXC

Compute and fullscreen programs build as HLSL 2021 and the scene shaders as HLSL 2018, so code that FXC accepts can fail:

- `?:`, `&&` and `||` take scalars only in HLSL 2021. Use `lerp` with `step`, `select`, `and`, `or`, or `all`/`any`.
- Qualify a constant of a namespace that is reopened in another file.
- The offline FXC checks don't cover this. Build each variant with DXC too.
