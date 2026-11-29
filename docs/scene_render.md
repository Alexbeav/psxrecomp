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
| Fill the window | The 3D scene is as wide as the window; off keeps 4:3 |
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

**Camera.** Level geometry is projected through one matrix that nothing else
shares, so the transform most vertices of a frame used is the world-to-view
matrix. Its row lengths are the picture scale the game folds into it.

**Corners without a projection.** Games cut near polygons into smaller ones
and average the new corners in screen space. On a flat surface 1/z is linear in
the picture, so it is fitted per connected patch of one material.

**Lights.** PS1 games paint light into vertex colours. The brightest spots of
the level that stay bright become sphere lights, and the painted shading is
mixed out by the amount set.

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

## Measured

Alien Resurrection (Europe, SLES-02913) live, RTX Remix, 1280x720, RTX 3070,
recorded input route, shaders cached: 117 to 148 presents a second in 3D
scenes. The game's own scenes came at about 15 a second in that run, and one
update cost 0.5 to 1.1 ms. Not tested yet: the window inside a real game
window, resizing, and the options in the menu.

## Known limits

- A polygon the game never drew cannot be remembered: the distance grows as
  the level is seen.
- Some estimated corners miss and leave holes or slivers close to the camera.
- Lines are not path traced.
- Animated surfaces such as water are not recognised yet.
