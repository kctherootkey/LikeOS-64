#!/usr/bin/env python3
# LikeOS -- package programs: draw the classic application icons as SVG.
#
#   likeos-package-installer     a blue tile, a box and an arrow into it
#   likeos-application-manager   a slate tile, four applications
#   likeos-package               the general picture of a package
#
# each as the master drawing (32 pixels and up) and fitted to 16 pixels (also
# used at 22 and 24).  render-icons.py makes the PNG files from them.  The
# LikeOS CDE look has pictures of its own: res/xorg/icons/gen-cde-icons.py.
#
# Usage: draw-svg.py && render-icons.py
#
# Copyright (C) 2026 The LikeOS Project

import os

HERE = os.path.dirname(os.path.abspath(__file__))
TILE = ('M17 4H47A13 13 0 0 1 60 17V47A13 13 0 0 1 47 60H17A13 13 0 0 1 4 47'
        'V17A13 13 0 0 1 17 4Z')
RIM = ('M17 4.5H47A12.5 12.5 0 0 1 59.5 17V47A12.5 12.5 0 0 1 47 59.5H17'
       'A12.5 12.5 0 0 1 4.5 47V17A12.5 12.5 0 0 1 17 4.5Z')
GLOSS = 'M17 4H47A13 13 0 0 1 60 17V26C44 22 20 32 4 30V17A13 13 0 0 1 17 4Z'
TILE16 = ('M4.5 1H11.5A3.5 3.5 0 0 1 15 4.5V11.5A3.5 3.5 0 0 1 11.5 15H4.5'
          'A3.5 3.5 0 0 1 1 11.5V4.5A3.5 3.5 0 0 1 4.5 1Z')


def grad(name, x1, y1, x2, y2, a, b):
    return ('<linearGradient id="%s" gradientUnits="userSpaceOnUse" x1="%g" '
            'y1="%g" x2="%g" y2="%g"><stop offset="0" stop-color="%s"/>'
            '<stop offset="1" stop-color="%s"/></linearGradient>'
            % (name, x1, y1, x2, y2, a, b))


def face(points, fill, extra=''):
    return '<path d="M%sZ" fill="%s" %s/>' % (
        'L'.join('%g %g' % p for p in points), fill, extra)


def write(name, size, comment, defs, body):
    with open(os.path.join(HERE, name + '.svg'), 'w') as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n'
                '<svg xmlns="http://www.w3.org/2000/svg" width="%d" '
                'height="%d" viewBox="0 0 %d %d">\n'
                '<!-- %s\n     Drawn by data/draw-svg.py.\n'
                '     Copyright (C) 2026 The LikeOS Project -->\n'
                '<defs>%s</defs>\n%s\n</svg>\n'
                % (size, size, size, size, comment, defs, '\n'.join(body)))


def tile(a, b):
    """The LikeOS application tile: shadow, face, rim, gloss."""
    defs = ('<filter id="f1" x="-25%" y="-25%" width="150%" height="150%">'
            '<feGaussianBlur stdDeviation="1.3"/></filter>'
            + grad('tile', 4, 4, 36, 60, a, b) +
            '<linearGradient id="rim" gradientUnits="userSpaceOnUse" x1="0" '
            'y1="4" x2="0" y2="60"><stop offset="0" stop-color="#ffffff" '
            'stop-opacity="0.45"/><stop offset="0.5" stop-color="#ffffff" '
            'stop-opacity="0.08"/><stop offset="1" stop-color="#000000" '
            'stop-opacity="0.12"/></linearGradient>')
    return defs, [
        '<path d="%s" fill="#0b1730" opacity="0.28" '
        'transform="translate(0 1.4)" filter="url(#f1)"/>' % TILE,
        '<path d="%s" fill="url(#tile)"/>' % TILE,
        '<path d="%s" fill="none" stroke="url(#rim)" stroke-width="1"/>' % RIM,
        '<path d="%s" fill="#ffffff" opacity="0.08"/>' % GLOSS]


def installer():
    defs, body = tile('#4a9bf5', '#1c50b4')
    defs += (grad('l', 14, 34, 32, 54, '#ffffff', '#dce9fb')
             + grad('r', 32, 34, 50, 54, '#c4d9f7', '#a3c2ee')
             + grad('a', 32, 10, 32, 36, '#ffe08a', '#f5ae2c'))
    # The box stands on its front corner (32, 53); its rim is at 39/31.
    body += [
        face([(16, 31.5), (32, 24), (48, 31.5), (32, 39)], '#12397f'),
        face([(16, 31.5), (32, 24), (28, 19.5), (11, 27)], '#e4eefc'),
        face([(48, 31.5), (32, 24), (36, 19.5), (53, 27)], '#d2e2f9'),
        # the arrow, coming down between the lids
        '<path d="M28.5 10.5H35.5V23H41L32 33.5L23 23H28.5Z" fill="url(#a)" '
        'stroke="#c47d10" stroke-width="0.8" stroke-linejoin="round"/>',
        face([(16, 31.5), (32, 39), (32, 54), (16, 46.5)], 'url(#l)'),
        face([(48, 31.5), (32, 39), (32, 54), (48, 46.5)], 'url(#r)'),
        face([(16, 31.5), (32, 39), (27.5, 43.5), (11, 35.5)], '#ffffff'),
        face([(48, 31.5), (32, 39), (36.5, 43.5), (53, 35.5)], '#e8f1fd')]
    write('likeos-package-installer', 64,
          'LikeOS Package Installer: the application icon, master drawing.',
          defs, body)
    write('likeos-package-installer-16', 16,
          'LikeOS Package Installer: the application icon at 16 pixels.',
          grad('tile', 1, 1, 9, 15, '#4a9bf5', '#1c50b4'),
          ['<path d="%s" fill="url(#tile)"/>' % TILE16,
           '<path d="M7 3H9V6H11L8 9L5 6H7Z" fill="#ffd45e"/>',
           '<path d="M3 8H4.5V11H11.5V8H13V13H3Z" fill="#ffffff"/>'])


def manager():
    defs, body = tile('#3a4a6b', '#18203a')
    tiles = [(15, 15, '#7fe0f0', '#33b5d1'), (34, 15, '#8fb4ff', '#3b74f0'),
             (15, 34, '#ffd27a', '#eaa12b'), (34, 34, '#7fdca6', '#2fa866')]
    for i, (x, y, a, b) in enumerate(tiles):
        defs += grad('t%d' % i, x, y, x, y + 15, a, b)
        body.append('<rect x="%g" y="%g" width="15" height="15" rx="4" '
                    'fill="url(#t%d)"/>' % (x, y, i))
    # The last one is in order.
    body.append('<path d="M37.6 41.8L40.6 44.8L45.6 38.8" fill="none" '
                'stroke="#ffffff" stroke-width="2.6" stroke-linecap="round" '
                'stroke-linejoin="round"/>')
    write('likeos-application-manager', 64,
          'LikeOS Application Manager: the application icon, master drawing.',
          defs, body)
    write('likeos-application-manager-16', 16,
          'LikeOS Application Manager: the application icon at 16 pixels.',
          grad('tile', 1, 1, 9, 15, '#3a4a6b', '#18203a'),
          ['<path d="%s" fill="url(#tile)"/>' % TILE16]
          + ['<rect x="%d" y="%d" width="4" height="4" rx="0.8" fill="%s"/>'
             % t for t in ((3.5, 3.5, '#5fd0e6'), (8.5, 3.5, '#6a9cf7'),
                           (3.5, 8.5, '#f2b84b'), (8.5, 8.5, '#4fc487'))])


def package():
    defs = ('<filter id="f1" x="-25%" y="-60%" width="150%" height="220%">'
            '<feGaussianBlur stdDeviation="1.6"/></filter>'
            + grad('l', 8, 22, 30, 58, '#5a9ff5', '#2a6fdc')
            + grad('r', 34, 22, 56, 58, '#2f74df', '#1a4fae')
            + grad('t', 8, 20, 56, 20, '#a9cffd', '#7fb4f8'))
    body = [
        '<ellipse cx="32" cy="53" rx="24" ry="6" fill="#0b1730" '
        'opacity="0.25" filter="url(#f1)"/>',
        face([(8, 18), (32, 30), (32, 59), (8, 47)], 'url(#l)'),
        face([(56, 18), (32, 30), (32, 59), (56, 47)], 'url(#r)'),
        face([(32, 6), (56, 18), (32, 30), (8, 18)], 'url(#t)'),
        # the tape, over the lid and down the front
        face([(17, 22.5), (24, 26), (48, 14), (41, 10.5)], '#eaf3ff'),
        face([(17, 22.5), (24, 26), (24, 35), (20.5, 32.2), (17, 31.5)],
             '#d3e5fd'),
        '<path d="M8.4 18.2L32 30L55.6 18.2" fill="none" stroke="#ffffff" '
        'stroke-width="0.8" opacity="0.55"/>']
    write('likeos-package', 64, 'A package: the general picture, master '
          'drawing.', defs, body)
    write('likeos-package-16', 16, 'A package: the general picture at 16 '
          'pixels.', '',
          [face([(2, 4.5), (8, 7.5), (8, 15), (2, 12)], '#3f86ea'),
           face([(14, 4.5), (8, 7.5), (8, 15), (14, 12)], '#1f5cc4'),
           face([(8, 1.5), (14, 4.5), (8, 7.5), (2, 4.5)], '#93c1fa'),
           face([(4, 5.5), (6, 6.5), (12, 3.5), (10, 2.5)], '#eaf3ff')])


installer()
manager()
package()
