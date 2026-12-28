#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Draws globetrot's Windows icons (win/*.ico). Needs rsvg-convert; run it only after changing a drawing here.

    python3 win/make-icons.py [--check]     --check: fail when a committed icon differs from the drawing
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

# The globe of the key, on a 16 x 16 grid so that it stays sharp at the size of the taskbar.
GLOBE = ('<g fill="none" stroke="{color}" stroke-width="{width}" stroke-linecap="round">'
         '<circle cx="8" cy="8" r="6.4"/><ellipse cx="8" cy="8" rx="2.9" ry="6.4"/><path d="M1.6 8h12.8"/>{more}</g>')
OFF = '<path d="M2.2 2.2l11.6 11.6"/>'


def svg(body):
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">{body}</svg>'


def symbol(color, off=False):
    if not off:
        return svg(GLOBE.format(color=color, width=1.2, more=''))
    # A gap around the line keeps it readable on top of the globe.
    return svg('<mask id="m"><rect width="16" height="16" fill="#fff"/>'
               '<path d="M2.2 2.2l11.6 11.6" stroke="#000" stroke-width="3.4" stroke-linecap="round"/></mask>'
               f'<g mask="url(#m)">{GLOBE.format(color=color, width=1.2, more="")}</g>'
               f'<g stroke="{color}" stroke-width="1.3" stroke-linecap="round">{OFF}</g>')


APP = svg('<defs><linearGradient id="g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#3aa0ff"/>'
          '<stop offset="1" stop-color="#1257c9"/></linearGradient></defs>'
          '<rect x=".5" y=".5" width="15" height="15" rx="3.6" fill="url(#g)"/>'
          '<g transform="translate(8 8) scale(.74) translate(-8 -8)">'
          + GLOBE.format(color='#ffffff', width=1.25, more='') + '</g>')

SMALL = (16, 20, 24, 28, 32, 40, 48, 64)
ICONS = {
    'app.ico': (APP, SMALL + (128, 256)),
    'white.ico': (symbol('#ffffff'), SMALL),
    'black.ico': (symbol('#1b1b1b'), SMALL),
    'white-off.ico': (symbol('#ffffff', off=True), SMALL),
    'black-off.ico': (symbol('#1b1b1b', off=True), SMALL),
}


def png(drawing, size):
    return subprocess.run(['rsvg-convert', '-w', str(size), '-h', str(size)], input=drawing.encode(),
                          stdout=subprocess.PIPE, check=True).stdout


def ico(drawing, sizes):
    pictures = [png(drawing, n) for n in sizes]
    at = 6 + 16 * len(sizes)
    out = struct.pack('<HHH', 0, 1, len(sizes))
    for n, data in zip(sizes, pictures):
        out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(data), at)
        at += len(data)
    return out + b''.join(pictures)


def main():
    check, bad = '--check' in sys.argv[1:], 0
    for name, (drawing, sizes) in ICONS.items():
        path, data = os.path.join(HERE, name), ico(drawing, sizes)
        if check:
            with open(path, 'rb') as f:
                same = f.read() == data
            print(name, 'same' if same else 'DIFFERS')
            bad |= not same
        else:
            with open(path, 'wb') as f:
                f.write(data)
            print(name, len(data), 'bytes')
    return bad


if __name__ == '__main__':
    sys.exit(main())
