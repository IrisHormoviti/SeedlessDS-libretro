#!/usr/bin/env python3
"""Convert the Download Play PNG art into a C header.

The PNGs under assets/dlp are the source of truth. Every PNG in that folder is
converted, so new assets are picked up automatically. Run this after editing an
asset and commit both the PNG and the regenerated libretro/dlp_assets.h.

    python3 scripts/gen-dlp-assets.py

The decoder accepts 1/2/4/8/16-bit greyscale and palette PNGs, 8/16-bit RGB and
RGBA PNGs, palette transparency, and Adam7 interlacing. That covers the formats
common editors re-save pixel art into.
"""

import os
import struct
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSET_DIR = os.path.join(ROOT, 'assets', 'dlp')
OUT = os.path.join(ROOT, 'libretro', 'dlp_assets.h')


def asset_names():
    return sorted(f[:-4] for f in os.listdir(ASSET_DIR)
                  if f.endswith('.png') and not f.startswith('.'))


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _unfilter(raw, pos, height, stride, bpp, path):
    rows = []
    prev = bytearray(stride)
    for _ in range(height):
        if pos >= len(raw):
            raise ValueError(f'{path}: truncated image data')
        filt = raw[pos]
        pos += 1
        if pos + stride > len(raw):
            raise ValueError(f'{path}: truncated image data')
        line = bytearray(raw[pos:pos + stride])
        pos += stride
        if filt == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xff
        elif filt == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xff
        elif filt == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xff
        elif filt == 4:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                up = prev[i]
                upleft = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + _paeth(left, up, upleft)) & 0xff
        elif filt != 0:
            raise ValueError(f'{path}: unknown PNG filter {filt}')
        rows.append(line)
        prev = line
    return rows, pos


def _sample(line, x, depth):
    bit = x * depth
    shift = 8 - depth - (bit % 8)
    return (line[bit // 8] >> shift) & ((1 << depth) - 1)


def _pixel(line, x, depth, color_type, palette, trns):
    if color_type == 3:
        idx = _sample(line, x, depth)
        if idx >= len(palette):
            raise ValueError('palette index out of range')
        r, g, b = palette[idx]
        a = trns[idx] if trns and idx < len(trns) else 255
        return r, g, b, a

    if color_type == 0:
        if depth == 16:
            sample = (line[x * 2] << 8) | line[x * 2 + 1]
            gray = sample >> 8
        else:
            sample = _sample(line, x, depth)
            maxv = (1 << depth) - 1
            gray = sample if depth == 8 else sample * 255 // maxv
        a = 255
        if trns:
            t = (trns[0] << 8) | trns[1]
            if depth < 16:
                t &= (1 << depth) - 1
            if sample == t:
                a = 0
        return gray, gray, gray, a

    if color_type == 2:
        if depth == 16:
            r = (line[x * 6] << 8) | line[x * 6 + 1]
            g = (line[x * 6 + 2] << 8) | line[x * 6 + 3]
            b = (line[x * 6 + 4] << 8) | line[x * 6 + 5]
            a = 255
            if trns and len(trns) >= 6:
                tr, tg, tb = struct.unpack('>HHH', trns[:6])
                if r == tr and g == tg and b == tb:
                    a = 0
            return r >> 8, g >> 8, b >> 8, a
        r, g, b = line[x * 3], line[x * 3 + 1], line[x * 3 + 2]
        a = 255
        if trns and len(trns) >= 6:
            tr, tg, tb = struct.unpack('>HHH', trns[:6])
            if r == (tr & 0xff) and g == (tg & 0xff) and b == (tb & 0xff):
                a = 0
        return r, g, b, a

    if color_type == 4:
        if depth == 16:
            gray = (line[x * 4] << 8) | line[x * 4 + 1]
            a = (line[x * 4 + 2] << 8) | line[x * 4 + 3]
            return gray >> 8, gray >> 8, gray >> 8, a >> 8
        gray = line[x * 2]
        return gray, gray, gray, line[x * 2 + 1]

    if color_type == 6:
        if depth == 16:
            r = (line[x * 8] << 8) | line[x * 8 + 1]
            g = (line[x * 8 + 2] << 8) | line[x * 8 + 3]
            b = (line[x * 8 + 4] << 8) | line[x * 8 + 5]
            a = (line[x * 8 + 6] << 8) | line[x * 8 + 7]
            return r >> 8, g >> 8, b >> 8, a >> 8
        r, g, b, a = line[x * 4], line[x * 4 + 1], line[x * 4 + 2], line[x * 4 + 3]
        return r, g, b, a

    raise ValueError(f'unsupported PNG colour type {color_type}')


def read_png(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError(f'{path}: not a PNG')

    pos = 8
    width = height = depth = color_type = interlace = None
    palette = None
    trns = None
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack('>I', data[pos:pos + 4])[0]
        tag = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if tag == b'IHDR':
            width, height, depth, color_type, _, _, interlace = struct.unpack(
                '>IIBBBBB', body)
        elif tag == b'PLTE':
            palette = [tuple(body[i:i + 3]) for i in range(0, len(body), 3)]
        elif tag == b'tRNS':
            trns = body
        elif tag == b'IDAT':
            idat.extend(body)
        elif tag == b'IEND':
            break

    if color_type not in (0, 2, 3, 4, 6):
        raise ValueError(f'{path}: unsupported PNG colour type {color_type}')
    if color_type in (2, 4, 6) and depth not in (8, 16):
        raise ValueError(f'{path}: unsupported PNG bit depth {depth}')
    if color_type in (0, 3) and depth not in (1, 2, 4, 8, 16):
        raise ValueError(f'{path}: unsupported PNG bit depth {depth}')
    if color_type == 3 and (not palette or depth > 8):
        raise ValueError(f'{path}: invalid palette PNG')

    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[color_type]
    bits_per_pixel = channels * depth
    bpp = max(1, (bits_per_pixel + 7) // 8)
    raw = zlib.decompress(bytes(idat))
    pixels = [0] * (width * height)

    if interlace == 0:
        passes = ((0, 0, 1, 1),)
    elif interlace == 1:
        passes = ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8),
                  (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2),
                  (0, 1, 1, 2))
    else:
        raise ValueError(f'{path}: unsupported PNG interlace method {interlace}')

    pos = 0
    for xs, ys, xstep, ystep in passes:
        pw = (width - xs + xstep - 1) // xstep
        ph = (height - ys + ystep - 1) // ystep
        if pw <= 0 or ph <= 0:
            continue
        stride = (pw * bits_per_pixel + 7) // 8
        rows, pos = _unfilter(raw, pos, ph, stride, bpp, path)
        for py, line in enumerate(rows):
            for px in range(pw):
                r, g, b, a = _pixel(line, px, depth, color_type, palette, trns)
                x = xs + px * xstep
                y = ys + py * ystep
                if a == 0:
                    pixels[y * width + x] = 0
                else:
                    pixels[y * width + x] = (a << 24) | (r << 16) | (g << 8) | b

    return width, height, pixels


def emit_png(name, width, height, pixels):
    palette = []
    lookup = {}
    indices = []
    for argb in pixels:
        if argb not in lookup:
            lookup[argb] = len(palette)
            palette.append(argb)
        indices.append(lookup[argb])
    if len(palette) > 256:
        raise ValueError(f'{name}: {len(palette)} colours, indexed art allows 256')

    lines = [
        f'static const uint32_t dlp_img_{name}_palette[{len(palette)}] = {{',
    ]
    for i in range(0, len(palette), 8):
        lines.append('\t' + ', '.join(f'0x{c:08X}u' for c in palette[i:i + 8]) + ',')
    lines.append('};')
    lines.append('')
    lines.append(f'static const uint8_t dlp_img_{name}_pixels[{len(indices)}] = {{')
    for i in range(0, len(indices), 24):
        lines.append('\t' + ', '.join(str(v) for v in indices[i:i + 24]) + ',')
    lines.append('};')
    lines.append('')
    lines.append(f'static const dlp_image_t dlp_img_{name} = {{')
    lines.append(f'\t{width}, {height}, {len(palette)},')
    lines.append(f'\tdlp_img_{name}_palette, dlp_img_{name}_pixels')
    lines.append('};')
    lines.append('')
    return lines


def main():
    out = [
        '/* Generated by scripts/gen-dlp-assets.py from PNGs under assets/dlp. */',
        '#ifndef SEEDLESSDS_DLP_ASSETS_H',
        '#define SEEDLESSDS_DLP_ASSETS_H',
        '',
        '#include <stdint.h>',
        '',
        'typedef struct dlp_image {',
        '\tuint16_t width;',
        '\tuint16_t height;',
        '\tuint16_t palette_size;',
        '\tconst uint32_t *palette;',
        '\tconst uint8_t *pixels;',
        '} dlp_image_t;',
        '',
    ]
    for name in asset_names():
        path = os.path.join(ASSET_DIR, f'{name}.png')
        try:
            width, height, pixels = read_png(path)
        except Exception as exc:
            raise SystemExit(f'{path}: {exc}')
        out.extend(emit_png(name, width, height, pixels))
    out.append('#endif')
    out.append('')
    with open(OUT, 'w') as f:
        f.write('\n'.join(out))
    print(f'wrote {OUT} ({len(asset_names())} assets)')


if __name__ == '__main__':
    sys.exit(main())
