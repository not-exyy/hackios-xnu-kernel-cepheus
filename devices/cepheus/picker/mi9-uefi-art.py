"""Generate native picker sprites from simple shapes or local reference artwork."""
import subprocess
import sys

from PIL import Image, ImageDraw, ImageFont


def portable_art():
    """Draw a robot, a silver disk, a selection arrow and two power controls."""
    plate = Image.new('RGB', (288, 288))
    ImageDraw.Draw(plate).rounded_rectangle((0, 0, 287, 287), 20, fill='#808080')
    arrow = Image.new('RGB', (96, 96))
    draw = ImageDraw.Draw(arrow)
    draw.ellipse((17, 17, 79, 79), outline='white', width=4)
    draw.line([(32, 48), (48, 32), (64, 48)], fill='white', width=5, joint='curve')
    draw.line((48, 34, 48, 65), fill='white', width=5)
    actions = Image.new('RGB', (268, 96))
    draw = ImageDraw.Draw(actions)
    draw.arc((21, 21, 75, 75), 306, 588, fill='white', width=5)
    draw.polygon([(34, 14), (34, 37), (15, 28)], fill='white')
    draw.arc((193, 21, 247, 75), 295, 605, fill='white', width=5)
    draw.line((220, 14, 220, 46), fill='white', width=5)
    # Draw at double resolution for smooth antennae and case edges.
    head = Image.new('RGBA', (606, 366))
    draw = ImageDraw.Draw(head)
    for x, dx in ((148, 50), (458, -50)):
        draw.line((x, 17, x + dx, 103), fill='#46da81', width=22)
        draw.ellipse((x-11, 6, x+11, 28), fill='#46da81')
    draw.pieslice((10, 62, 596, 644), 180, 360, fill='#46da81')
    for x in (179, 427):
        draw.ellipse((x-19, 209, x+19, 247), fill='#14231c')
    left = head.resize((303, 183), Image.Resampling.LANCZOS)
    case = Image.new('RGBA', (372, 348), '#232323')
    draw = ImageDraw.Draw(case)
    draw.rounded_rectangle((102, 70, 281, 289), 14, fill='#74777a', outline='#dedede', width=2)
    draw.rounded_rectangle((104, 71, 279, 276), 12, fill='#b2b4b6')
    for x in range(111, 274):
        shade = 214 - (x - 116) // 5
        draw.line((x, 73, x, 267), fill=(shade, shade+1, shade+3))
    draw.rounded_rectangle((104, 264, 279, 287), 11, fill='#74777a', outline='#9b9b9b', width=2)
    draw.line((121, 273, 260, 273), fill='#515354', width=3)
    draw.text((192, 166), 'iOS', font=ImageFont.load_default(size=60), fill='#696b6e', anchor='mm')
    right = case.resize((186, 174), Image.Resampling.LANCZOS)
    return [plate.crop((0, 0, 21, 21)), arrow, actions, left, right]


def read_image(path, mode, size):
    with Image.open(path) as src:
        if src.mode != mode or src.size != size:
            raise ValueError(f'{path.name} must be {size[0]}x{size[1]} {mode}')
        return src.copy()


def local_art(folder):
    atlas = read_image(folder / 'picker-reference.png', 'RGB', (2560, 1600))
    regions = [(1293, 635, 21, 21), (1389, 960, 96, 96), (1146, 1426, 268, 96)]
    return [atlas.crop((x, y, x+w, y+h)) for x, y, w, h in regions] + [
        read_image(folder / 'android-head_3D.png', 'RGBA', (303, 183)),
        read_image(folder / 'ios-disk.png', 'RGBA', (186, 174)),
    ]


def generate(path, clang, folder=None, font_path=None, face=10):
    if sys.byteorder != 'little':
        raise ValueError('The host renderer requires little-endian pixels')
    if folder:
        textures = local_art(folder)
        font = ImageFont.truetype(str(font_path), 21, index=face)
        labels = ('Android', 'iOS 27.2.1')
    else:
        textures = portable_art()
        font = ImageFont.load_default(size=18)
        labels = ('Android', 'iOS 27.2.1')
    header = []
    with (path / 'mi9-textures.bin').open('wb') as out:
        def mark(name):
            header.append(f'#define {name} {out.tell() // 4}u')

        names = ('CORNER', 'ARROW', 'ACTIONS', 'ANDROID_LOGO', 'IOS_DISK')
        for key, texture in zip(names, textures):
            mark(key)
            out.write(texture.tobytes('raw', 'BGRX' if texture.mode == 'RGB' else 'BGRA'))
        mark('LABELS')
        for label in labels:
            mask = font.getmask(label, mode='L')
            w, h = mask.size
            if w > 112 or h > 20:
                raise ValueError('Font exceeds the 112x20 caption area')
            stamp = bytearray(288 * 32 * 4)
            for i, value in enumerate(bytes(mask)):
                j = 4 * ((i // w + (32-h)//2) * 288 + i % w + (288-w)//2)
                stamp[j:j+4] = bytes((value, value, value, 255))
            out.write(stamp)
        mark('TEXTURE_WORDS')
    (path / 'mi9-textures.h').write_text('\n'.join(header) + '\n')
    subprocess.run([clang, '-O2', '-Wall', '-Werror', '-std=c11', 'mi9-uefi-render.c',
                    '-o', 'render'], cwd=path, check=True)
    with (path / 'mi9-art.h').open('w') as stream:
        subprocess.run(['./render'], cwd=path, stdout=stream, check=True)
