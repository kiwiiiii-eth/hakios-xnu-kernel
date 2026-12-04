#!/usr/bin/env python3
"""mkbootlogo.py: the boot screen's mark -- a square frame with a plus on its top-right corner and an apple inside --
drawn here (the apple from one symmetric outline and a leaf: no maker's artwork), rendered by rsvg-convert, and written
as xnuloader/bootscreen_logo.h: 8-bit coverage, run-length coded as tools/mkbootscreen.py's pictures, with where it
goes and where the progress bar goes on the 6T's 1080 x 2340 (xnuloader/bootscreen.c; the kernel draws the same bar on
from there: MiniIOMobileFramebuffer.cpp, bootbar).

usage: mkbootlogo.py [OUT] [--mark PNG] [--preview PNG]      needs rsvg-convert (librsvg)
  --mark PNG   a picture of the mark to use instead (white on black, or on transparency), scaled to MARK_W wide and
               centred where the drawn one goes; its brightness becomes the coverage
"""
import os, struct, subprocess, sys, tempfile, zlib

W, H = 1080, 2340
K = 1.6                                   # the proportions are a 1672-wide picture's (frame 180, stroke 17, bar 417 x 21)
S, T = 180 * K, 17 * K                    # the frame's side and stroke
CX, CY = W / 2, 1060
X0, Y0 = CX - S / 2 + 5 * K, CY - S / 2   # nudged right: the plus sticks out on that side, so the whole looks centred
X1, Y1 = X0 + S, Y0 + S
GAP, ARM = T * 1.05, 39 * K
PX, PY = X1 - T / 2, Y0 + T / 2           # the plus sits on the frame's corner
BAR_W, BAR_H = 460, 10                     # thin and short (12-04: the picture's proportions, 667 x 34, too heavy)
BAR_X, BAR_Y = (W - BAR_W) // 2, 1330
BODY = ("M0 -0.30 C0.10 -0.42 0.44 -0.47 0.51 -0.17 C0.58 0.11 0.45 0.41 0.27 0.50 "
        "C0.18 0.55 0.08 0.52 0 0.48 C-0.08 0.52 -0.18 0.55 -0.27 0.50 "
        "C-0.45 0.41 -0.58 0.11 -0.51 -0.17 C-0.44 -0.47 -0.10 -0.42 0 -0.30 Z")
LEAF = "M0.03 -0.37 C0.03 -0.53 0.13 -0.61 0.26 -0.65 C0.26 -0.51 0.16 -0.39 0.03 -0.37 Z"


def rect(x, y, w, h): return f'<rect x="{x:.2f}" y="{y:.2f}" width="{w:.2f}" height="{h:.2f}"/>'


def mark_svg(left, top, w, h, background=''):
    ax, ay, sc = X0 + S * 0.5 - T * 0.15, Y0 + S * 0.56, S * 0.50
    shapes = [rect(X0, Y0, PX - ARM - GAP - X0, T), rect(X0, Y0, T, S), rect(X0, Y1 - T, S, T),
              rect(X1 - T, PY + ARM + GAP, T, Y1 - (PY + ARM + GAP)),
              rect(PX - ARM, PY - T / 2, 2 * ARM, T), rect(PX - T / 2, PY - ARM, T, 2 * ARM),
              f'<g transform="translate({ax:.2f},{ay:.2f}) scale({sc:.2f})"><path d="{BODY}"/><path d="{LEAF}"/></g>']
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="{left} {top} {w} {h}">'
            f'{background}<g fill="#fff">{"".join(shapes)}</g></svg>')


def png_alpha(path, channel=3):
    """one channel of an 8-bit RGBA PNG (what rsvg-convert writes; 3: the alpha), rows top to bottom"""
    data = open(path, 'rb').read()
    pos, idat, w = 8, b'', 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, colour = struct.unpack('>IIBB', body[:10])
            assert depth == 8 and colour in (0, 2, 6), 'not 8-bit grey, RGB or RGBA'
            bpp = {0: 1, 2: 3, 6: 4}[colour]
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    raw, stride = zlib.decompress(idat), w * bpp
    if channel >= bpp:                    # no alpha: all of it is opaque
        return w, h, bytes([255]) * (w * h)
    prev, out = bytearray(stride), bytearray()
    for y in range(h):
        f, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out += line[channel::bpp]
        prev = line
    return w, h, bytes(out)


def rle(alpha):
    out, run, last = bytearray(), 0, None
    for v in alpha:
        if v == last and run < 255:
            run += 1
        else:
            if last is not None:
                out += bytes((run, last))
            last, run = v, 1
    out += bytes((run, last))
    return bytes(out)


MARK_W = 345                              # (the given picture's whole mark was this wide on the 6T: its scale)
STROKE_SCALE = 0.6                        # the frame's and the plus's lines, thinner than the picture's (12-04: too heavy)
PLUS_SCALE = 0.75                         # the plus's arms, shorter
ROOM = 28                                 # the room above and below the apple, inside the frame, on the 6T


def picture_mark(path, tmp):
    """(left, top, w, h, coverage) of the mark from a given picture of it: the apple taken from it as it is, the
    frame and the plus measured on it and drawn again with lines STROKE_SCALE as thick, the plus PLUS_SCALE as long,
    the frame square about the apple with ROOM above and below it (as much left as right); all of it SS times the size wanted, cut at half brightness and brought
    down SS x SS to a pixel -- sharp edges, smoothed by the area they cover"""
    import base64
    SS = 4
    pw, ph, red = png_alpha(path, 0)
    _, _, alpha = png_alpha(path, 3)
    lit = lambda x, y: red[y * pw + x] * alpha[y * pw + x] // 255 >= 128
    pts = [(x, y) for y in range(ph) for x in range(pw) if lit(x, y)]
    fl, ft_any, fr_any, fb = min(p[0] for p in pts), min(p[1] for p in pts), max(p[0] for p in pts), max(p[1] for p in pts)
    t = 0                                 # the stroke: the left side's width halfway down
    while lit(fl + t, (ft_any + fb) // 2 + 20):
        t += 1
    col = [lit(fl + t + 8, y) for y in range(ph)]           # the top side: the first lit row of a column inside
    ft = col.index(True)
    side = fb + 1 - ft                    # the frame's height = its width (square)
    k = MARK_W / (fr_any + 1 - fl)        # the picture's pixels -> the 6T's
    inset = t + 4                         # the apple: what is lit inside the frame
    ins = [(x, y) for (x, y) in pts if fl + inset <= x < fl + side - inset and ft + inset <= y < fb - inset]
    ax0, ax1 = min(p[0] for p in ins), max(p[0] for p in ins) + 1
    ay0, ay1 = min(p[1] for p in ins), max(p[1] for p in ins) + 1
    acx, acy = (ax0 + ax1) / 2, (ay0 + ay1) / 2
    # the new frame, on the 6T, about the apple's middle
    T2 = t * STROKE_SCALE * k
    S2 = (ay1 - ay0) * k + 2 * ROOM + 2 * T2
    gap, arm = T2 * 1.15, 38 * PLUS_SCALE * k
    cx, cy = W / 2 + 8, 1040              # where the frame's middle goes
    x0, y0 = cx - S2 / 2, cy - S2 / 2
    x1, y1 = x0 + S2, y0 + S2
    px, py = x1 - T2 / 2, y0 + T2 / 2
    left, top = int(x0) - 4, int(py - arm) - 4
    w, h = int(px + arm) + 5 - left, int(y1) + 5 - top
    def R(x, y, ww, hh): return f'<rect x="{(x - left) * SS:.2f}" y="{(y - top) * SS:.2f}" width="{ww * SS:.2f}" height="{hh * SS:.2f}"/>'
    rects = [R(x0, y0, px - arm - gap - x0, T2), R(x0, y0, T2, S2), R(x0, y1 - T2, S2, T2),
             R(x1 - T2, py + arm + gap, T2, y1 - (py + arm + gap)), R(px - arm, py - T2 / 2, 2 * arm, T2), R(px - T2 / 2, py - arm, T2, 2 * arm)]
    # the apple: the picture placed so that its apple's middle is the frame's, shown only within the apple's box
    m = 3
    ox, oy = (cx - acx * k - left) * SS, (cy - acy * k - top) * SS
    href = 'data:image/png;base64,' + base64.b64encode(open(path, 'rb').read()).decode()
    clip = (f'<clipPath id="a"><rect x="{ox + (ax0 - m) * k * SS:.2f}" y="{oy + (ay0 - m) * k * SS:.2f}" '
            f'width="{(ax1 - ax0 + 2 * m) * k * SS:.2f}" height="{(ay1 - ay0 + 2 * m) * k * SS:.2f}"/></clipPath>')
    svg = (f'<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" width="{w * SS}" '
           f'height="{h * SS}"><defs>{clip}</defs><rect width="{w * SS}" height="{h * SS}" fill="#000"/>'
           f'<image clip-path="url(#a)" x="{ox:.2f}" y="{oy:.2f}" width="{pw * k * SS:.2f}" height="{ph * k * SS:.2f}" '
           f'preserveAspectRatio="none" xlink:href="{href}"/><g fill="#fff">{"".join(rects)}</g></svg>')
    sp, pp = os.path.join(tmp, 'given.svg'), os.path.join(tmp, 'given.png')
    open(sp, 'w').write(svg)
    subprocess.run(['rsvg-convert', sp, '-o', pp], check=True)
    _, _, big = png_alpha(pp, 0)
    bw = w * SS
    cut = bytes(1 if v >= 128 else 0 for v in big)
    cov = bytearray(w * h)
    for y in range(h):
        rows = [cut[(y * SS + j) * bw:(y * SS + j + 1) * bw] for j in range(SS)]
        for x in range(w):
            cov[y * w + x] = sum(sum(r[x * SS:(x + 1) * SS]) for r in rows) * 255 // (SS * SS)
    print(f'mark: the picture\'s frame {side} px, stroke {t}; apple {ax1 - ax0} x {ay1 - ay0}; on the 6T the frame '
          f'{S2:.0f} px, stroke {T2:.1f}, the apple {(ax1 - ax0) * k:.0f} x {(ay1 - ay0) * k:.0f}, room around it '
          f'{(S2 - 2 * T2 - (ax1 - ax0) * k) / 2:.0f} left and right, {(S2 - 2 * T2 - (ay1 - ay0) * k) / 2:.0f} above and below')
    return left, top, w, h, bytes(cov)


def main():
    args = [a for a in sys.argv[1:]]
    preview = mark = None
    if '--mark' in args:
        i = args.index('--mark'); mark = args[i + 1]; del args[i:i + 2]
    if '--preview' in args:
        i = args.index('--preview'); preview = args[i + 1]; del args[i:i + 2]
    here = os.path.dirname(os.path.abspath(__file__))
    out = args[0] if args else os.path.join(here, '..', 'xnuloader', 'bootscreen_logo.h')
    left, top = int(X0) - 4, int(PY - ARM) - 4
    w, h = int(PX + ARM) + 5 - left, int(Y1) + 5 - top
    with tempfile.TemporaryDirectory() as tmp:
        if mark:
            left, top, w, h, alpha = picture_mark(mark, tmp)
        else:
            svg, png = os.path.join(tmp, 'mark.svg'), os.path.join(tmp, 'mark.png')
            open(svg, 'w').write(mark_svg(left, top, w, h))
            subprocess.run(['rsvg-convert', svg, '-o', png], check=True)
            pw, ph, alpha = png_alpha(png)
            assert (pw, ph) == (w, h), (pw, ph, w, h)
    data = rle(alpha)
    lines = ['/* made by tools/mkbootlogo.py (the mark drawn there; rendered by rsvg-convert): do not edit */', '',
             '/* where the mark goes and the bar, on a 1080 x 2340 screen (scaled with the screen\'s height) */',
             f'#define BS_MARK_LEFT {left}', f'#define BS_MARK_TOP {top}', f'#define BS_MARK_W {w}', f'#define BS_MARK_H {h}',
             f'#define BS_BAR_X {BAR_X}', f'#define BS_BAR_Y {BAR_Y}', f'#define BS_BAR_W {BAR_W}', f'#define BS_BAR_H {BAR_H}',
             '#define BS_BAR_TRACK 74          /* the grey of the bar\'s track; the part done is white */', '',
             f'static const uint8_t bs_mark[{len(data)}] = {{']
    for i in range(0, len(data), 24):
        lines.append('\t' + ', '.join(str(b) for b in data[i:i + 24]) + ',')
    lines += ['};', '']
    open(out, 'w').write('\n'.join(lines))
    print(f'{out}: the mark {w} x {h} at {left},{top} ({len(data)} bytes of runs); the bar {BAR_W} x {BAR_H} at {BAR_X},{BAR_Y}')
    if preview:                           # the screen as the loader draws it (the coverage above), as a grey PGM -> PNG
        import base64
        p = 0.62; done = max(BAR_H, BAR_W * p)
        mark_png = os.path.join(tempfile.gettempdir(), 'bootmark-cov.pgm')
        with open(mark_png, 'wb') as f:
            f.write(b'P5 %d %d 255\n' % (w, h) + alpha)
        subprocess.run(['sips', '-s', 'format', 'png', mark_png, '--out', mark_png + '.png'], check=True, capture_output=True)
        href = 'data:image/png;base64,' + base64.b64encode(open(mark_png + '.png', 'rb').read()).decode()
        bar = (f'<rect x="{BAR_X}" y="{BAR_Y}" width="{BAR_W}" height="{BAR_H}" rx="{BAR_H/2}" fill="rgb(74,74,74)"/>'
               f'<rect x="{BAR_X}" y="{BAR_Y}" width="{done:.1f}" height="{BAR_H}" rx="{BAR_H/2}" fill="#fff"/>')
        svg = (f'<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink" width="{W}" height="{H}">'
               f'<rect width="{W}" height="{H}" fill="#000"/><image x="{left}" y="{top}" width="{w}" height="{h}" '
               f'xlink:href="{href}"/>{bar}</svg>')
        with tempfile.NamedTemporaryFile('w', suffix='.svg', delete=False) as f:
            f.write(svg)
        subprocess.run(['rsvg-convert', f.name, '-o', preview], check=True)
        os.unlink(f.name)


if __name__ == '__main__':
    main()
