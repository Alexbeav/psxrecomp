# Scene renderer

The scene renderer redraws the game's own 3D scenes on the graphics card. It
reads scene capture (`docs/scene_capture.md`), rebuilds a world with a camera
from it, and draws that world with Direct3D 9. It needs no per-game code. The
game runs and draws as always; the renderer only covers its picture while a 3D
scene shows, and steps aside for menus, movies and loading.

Mod: `psx.enhancement.scene-render` ("3D Scene Renderer"), built in, off by
default, every game, Windows only.

| Option | What it does |
|---|---|
| Renderer | Plain: the game's own colours. Path traced: through an RTX Remix runtime the player supplies. |
| Smooth motion | Draws moments between game frames: the camera and the objects really move, pictures are not blended. Adds one game frame of delay to the picture. |
| Frame limit | 30 to 360, or unlimited |
| Fill the window | The 3D scene is as wide as the window, up to 2:1 when the sides are drawn; off keeps 4:3 |
| Draw the sides | With Fill the window: the game is told its picture is wider, so it draws what lies beside it. Off in netplay. |
| Clear the depth fog | Takes the fog that hides a short draw distance out of the game's colours. Off in netplay. |
| Keep the level visible | Draws parts of the level the game showed before and dropped for distance |
| Light strength, Baked shading | Path traced only |

## How it works

| Part | File | Job |
|---|---|---|
| World | `scene_world.cpp` | Camera, positions, remembered level, motion between frames |
| Drawing | `scene_d3d9.cpp` | Textures from video memory, batches, lights, Direct3D 9 |
| Live | `scene_live.cpp` | Window over the game, render thread, frame limit |
| Mod | `mod_builtin_scene_render.c` | Options |
| Recordings | `tools/scene_view` | Plays a scene recording without the game |

**Camera.** The level rests, so the rotation most vertices of a frame share is
the world-to-view rotation. Its row lengths are the picture scale the game
folds into it. A mesh may have an origin of its own (a room, a door): a mesh
that rested at a known place, recognised by its corners, places the eye, and
the eye places the others. One that stays at its place for four frames is part
of the level. When nothing known is in sight, or one mesh far larger than all
that rests keeps moving, a new level begins.

**Corners on one pixel.** Far corners of different meshes can land on one
pixel. A polygon takes the candidates that lie closest together, were projected
close together and share a transform.

**Copies of the picture.** Games draw their last picture over the new one for
blur or a tint. What is painted over the old picture before the scene is not
drawn. A copy is drawn as what it does to the picture under it, in the game's
order: the picture times its colour (128 is 1) in the GPU's blend mode, by a
darkening and a brightening pass. So Metal Gear Solid's green night vision
tints the 3D scene and leaves the HUD drawn after it, and a blur at the neutral
colour changes nothing. A copy that reaches the side of the 4:3 picture reaches
the side of the window. Two copies over each other are applied in turn; a copy
moved by a few pixels for a blur is treated as unmoved. The GPU blends only the texels whose
bit 15 is set, draws the rest opaque and leaves out texels of 0000. So the
blend applies to the share of bit-15 texels, and the tint to the share of
drawn texels, in what the copy reads (through its texture window) from the
VRAM at the end of the frame.

**Textures** are the part of a page a polygon uses, 32 to 256 texels wide, so
that other things loaded into the page do not change them. The name of one for
Remix is the XXH3 of its pixels, 8 bits each of B, G, R, A.

**Corners without a projection.** Games cut near polygons into smaller ones
and average the new corners in screen space. A corner in the middle of an edge with known ends is placed
there, round after round. For the rest: on a flat surface 1/z is linear in
the picture, so it is fitted per connected patch of one material.

**Remembered level.** Level polygons keep their world position and are drawn
when the game leaves them out: beyond its 4:3 picture or its distance. Pieces
of a near polygon are replaced by the whole one when it is remembered, in the
colours of the pieces. A
remembered polygon is forgotten when the game shows something behind it (an
opened door), and is not drawn from its back.

**Depth fog.** Games fade what is far with the GTE's depth cue. With `clear_fog`
the colour steps of the GTE see no cue when the value came from a projection
whose cue grows with depth; IR0 and MAC0 themselves stay as the hardware makes
them, and a value the game loads itself (a flash, a fade) works as always. The
game's own colours, and so the recovered lights, are then those close up. Plain
draws a lighter fog of the same colour, full 2.5 times further out; path traced
leaves fog to Remix. Not tried yet: plain fog on a game whose sky is 3D.

**Dark of distance.** Many games paint what is far black to hide where the level
ends. How dark at which depth is learnt from polygons seen from two depths, so
it takes a short walk. From then on a far polygon gets half the colour it has
close up: its own where it has been seen close, otherwise the mean of its
material. The lights are still fitted to the game's own colours.

**Lights.** PS1 games paint light into vertex colours. Sphere lights start at
the brightest spots and their strengths are fitted, per colour and in linear
light, so that together they shine on the level as the painted shading says.
At most 160 lights,
nearest first. What is in view decides the lights that reach it; the others drift
to the mean of those, so an alarm or a blackout reaches the whole room. Remix
stops updating a light that does not move: `rtx.conf` needs
`rtx.numFramesToKeepLights = 1000000` and `rtx.suppressLightKeeping = True`, or
lights keep their first colour. A light sits as high above its surface as the
painted spot it was found at is wide: a point light h above a wall lights it
half as much at 0.766 h, so h is the distance at which the painted brightness
around the spot halves on the same surface, divided by 0.766, between the
lift (9% of the view distance) and half the light spacing. Closer, a light
makes a small spot far brighter than the game painted, which showed as a hot
spot on Alien Resurrection's closed door and as white blobs in Metal Gear
Solid. However dim the place around it, no light is stronger than makes the
spot right below it as bright as it is painted (`scene_lights.h`). How much of the painted shading stays on the
surfaces as well is set by an exponent. Remix weakens vertex colours by default;
`rtx.conf` turns that off (`vertexColorStrength`, `vertexColorIsBakedLighting`).

**Light of what moves.** A game lights its characters by other means than the
level. Parts that touch count as one body; where the level's lights give a body
less than its painted shading, it gets a light of its own for the rest, above it
on the camera's side. At most the six nearest bodies.

**Normals.** Corners that share a place share a normal, rounded over neighbours
less than about 63 degrees apart (84 for what moves), so faceted shapes shade
smoothly and edges stay.

**What the GPU leaves out.** Triangles wider than 1023 or higher than 511 pixels
are not drawn when they are semi-transparent or not all of their corners are
known. Others are, since a near wall is only too large for the GPU.

**Direct3D 9** because that is the interface RTX Remix takes. Without Remix
the same calls draw the plain picture.

## RTX Remix

The player chooses the `d3d9.dll` of a Remix runtime that sits in its own
folder with its files. Remix reads `rtx.conf` and `dxvk.conf` from the folder
the game starts in. Settings used in the tests are in `docs/scene_render/`.

The first run compiles shaders for minutes. The Remix build tested covers the
picture with a wait screen meanwhile and runs near 30 frames a second until it
ends. Later runs load the shaders from a cache beside the game. Debug builds
can stop during that first compile because their watchdog takes the stall for
a hang; set `PSX_STARVATION_TIMEOUT_US=0` for that run.

## Debug

`PSX_SCENE_LIVE_TEST="<path of d3d9.dll>"` or `"system"` starts the renderer
in a window of its own in a run that has none. The debug server's `scene_live`
returns its counters; with `"shot":"<file.bmp>"` it writes the next picture.

`PSX_SCENE_LIVE_TEXTURES="<folder>"` writes every texture of such a run to
`<name>.bmp`. `tools/scene_view/remix_materials.py` makes a Remix mod from them:
relief and shine guessed from each texture's light and dark, and clear water for
the sheet below. Set `rtx.enableReplacementAssets = True`. Both are made from
the player's own game and are not shared.

## Water

Near-level see-through level surfaces below the eye are taken as water, and a
flat sheet is laid over each pool of them (option `water`). Its texture is
always `5D800C039ABA17ED`, so one material serves every game; `rtx.conf` names
it in `rtx.animatedWaterTextures` for moving waves. Without the material it is
a plain tinted sheet. Seen in Metal Gear Solid (USA); Alien Resurrection has
no such pool in the recorded part.

## Measured

Alien Resurrection (Europe, SLES-02913) live, RTX Remix, 1280x720, RTX 3070,
recorded input route, shaders cached: 105 to 129 presents a second in 3D
scenes with 160 lights; one update cost 2.4 to 4.7 ms. Metal Gear Solid (USA):
77 to 80 in the dock. The test machine ran the game itself below
full speed. Not tested yet: the window inside a real game
window, resizing, and the options in the menu.

## Known limits

- A polygon the game never drew cannot be remembered: the distance grows as
  the level is seen, or with a draw distance mod for the game.
- With Draw the sides or Clear the depth fog, recorded input can drift.
- Some estimated corners miss and leave holes or slivers close to the camera.
- Small far polygons are drawn from pixel positions; a few are linked wrongly
  until the camera comes closer.
- Remix 1.6.1 did not start on NVIDIA driver 610.88 and asks for 616.92; the
  older build tested does.
- Lines are not path traced.
- Any other large level see-through surface, such as glass floors, also counts as
  water; set the option off there.
