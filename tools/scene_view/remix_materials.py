"""Makes Remix surface materials (relief, shine) from dumped textures.
remix_materials.py <texture folder> <folder>/rtx-remix/mods/surfaces [water name ...]
Needs numpy and Pillow. The result is made from the player's own game: do not share it."""
import glob, os, struct, sys
import numpy as np
from PIL import Image, ImageFilter

def dds(path, a, fmt):
    a = np.clip(np.round(a * 255), 0, 255).astype(np.uint8)
    levels = []
    while True:
        levels.append(a.tobytes())
        h, w = a.shape[:2]
        if h == 1: break
        a = a.reshape(h // 2, 2, w // 2, 2, -1).astype(np.float32).mean((1, 3)).round().astype(np.uint8)
    h = w = int(round((len(levels[0]) / (2 if fmt == 49 else 1)) ** 0.5))
    bpp = 2 if fmt == 49 else 1
    head = struct.pack('<7I44x', 124, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000, h, w, w * bpp, 0, len(levels))
    head += struct.pack('<2I4s5I', 32, 4, b'DX10', 0, 0, 0, 0, 0) + struct.pack('<5I', 0x1000 | 0x8 | 0x400000, 0, 0, 0, 0)
    open(path, 'wb').write(b'DDS ' + head + struct.pack('<5I', fmt, 3, 0, 1, 0) + b''.join(levels))

def octa(nx, ny, nz):
    s = np.abs(nx) + np.abs(ny) + np.abs(nz)
    x, y = nx / s, ny / s
    return np.stack([(x + y) * .5 + .5, (x - y) * .5 + .5], -1)

def normal(height, strength):
    du = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * strength
    dv = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * strength
    n = np.sqrt(du * du + dv * dv + 1)
    return octa(-du / n, dv / n, 1 / n)

src, out = sys.argv[1:3]
WATER = '5D800C039ABA17ED'    # the sheet scene_d3d9.cpp lays over water
os.makedirs(out + '/t', exist_ok=True)
mats = []
for f in sorted(glob.glob(src + '/*.bmp')):
    name = os.path.basename(f)[:-4]
    raw = np.frombuffer(open(f, 'rb').read()[54:], np.uint8)
    n = int(round((len(raw) / 4) ** .5))
    rgb = raw.reshape(n, n, 4)[:, :, 2::-1].astype(np.float32) / 255
    if name == WATER: continue
    if 1:
        lum = rgb @ np.array([.3, .59, .11], np.float32)
        big = Image.fromarray((lum * 255).astype(np.uint8)).resize((n * 4, n * 4), Image.BICUBIC).filter(ImageFilter.GaussianBlur(2))
        h = np.asarray(big, np.float32) / 255
        shown = lum[lum > 0]
        if shown.size < 16: continue
        lo, hi = np.percentile(shown, (5, 95)); span = max(hi - lo, .06)
        dds(f'{out}/t/{name}_n.dds', normal(h / span, 1.6), 49)
        g = np.clip((h - lo) / span, 0, 1)
        dds(f'{out}/t/{name}_r.dds', .75 - .4 * g * g, 61)
    mats.append(f'''        def Material "mat_{name}"
        {{
            token outputs:mdl:surface.connect = </RootNode/Looks/mat_{name}/Shader.outputs:out>
            def Shader "Shader"
            {{
                uniform token info:implementationSource = "sourceAsset"
                uniform asset info:mdl:sourceAsset = @AperturePBR_Opacity.mdl@
                uniform token info:mdl:sourceAsset:subIdentifier = "AperturePBR_Opacity"
                asset inputs:normalmap_texture = @./t/{name}_n.dds@ (colorSpace = "raw")
                asset inputs:reflectionroughness_texture = @./t/{name}_r.dds@ (colorSpace = "raw")
                token outputs:out
            }}
        }}
''')
name = WATER
r = np.random.default_rng(7); N = 128
fy, fx = np.meshgrid(np.fft.fftfreq(N) * N, np.fft.fftfreq(N) * N, indexing='ij')
k = np.hypot(fx, fy); amp = np.where((k > 1) & (k < 24), 1 / np.maximum(k, 1) ** 1.6, 0)
h = np.fft.ifft2(amp * np.exp(2j * np.pi * r.random((N, N)))).real; h /= h.std()
dds(f'{out}/t/{name}_n.dds', normal(h, 0.5), 49)
mats.append(f'''        def Material "mat_{name}"
        {{
            token outputs:mdl:surface.connect = </RootNode/Looks/mat_{name}/Shader.outputs:out>
            def Shader "Shader"
            {{
                uniform token info:implementationSource = "sourceAsset"
                uniform asset info:mdl:sourceAsset = @AperturePBR_Translucent.mdl@
                uniform token info:mdl:sourceAsset:subIdentifier = "AperturePBR_Translucent"
                asset inputs:normalmap_texture = @./t/{name}_n.dds@ (colorSpace = "raw")
                float inputs:ior_constant = 1.5
                color3f inputs:transmittance_color = (0.95, 1, 1)
                float inputs:thin_wall_thickness = 0.1
                bool inputs:thin_walled = 1
                token outputs:out
            }}
        }}
''')
open(out + '/mod.usda', 'w', newline='\n').write('#usda 1.0\n(\n    customLayerData = {\n        string lightspeed_layer_type = "replacement"\n    }\n    upAxis = "Y"\n)\n\ndef Xform "RootNode"\n{\n    def Scope "Looks"\n    {\n' + ''.join(mats) + '    }\n}\n')
print(len(mats), 'materials')
