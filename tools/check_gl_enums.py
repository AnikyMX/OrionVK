#!/usr/bin/env python3
"""Verify every `constexpr GLenum|GLbitfield GL_X = value;` in src/gl/enums.hpp against LWJGL 3.3.3's
own constant fields (ConstantValue attributes of org/lwjgl/opengl/GL*C / GL* classes).

Usage: python3 -I tools/check_gl_enums.py src/gl/enums.hpp <lwjgl_dir>
"""
import glob, os, re, sys, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from abi_surface import parse_class  # noqa: E402


def main(header, libdir):
    lw = {}
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if re.fullmatch(r'org/lwjgl/opengl/GL\d\dC?\.class', n):
                    c = parse_class(z.read(n))
                    for (fn, fd), (acc, cv) in c.fields.items():
                        if fd == 'I' and cv and cv[0] == 'I':
                            lw.setdefault(fn, set()).add(cv[1])
    ours = re.findall(r'constexpr\s+GL(?:enum|bitfield)\s+(GL_\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*;', open(header).read())
    bad = 0
    for name, val in ours:
        v = int(val, 0)
        if name not in lw: print('MISSING in LWJGL:', name); bad += 1
        elif lw[name] != {v}: print('MISMATCH %s: ours 0x%X, LWJGL %s' % (name, v, sorted(lw[name]))); bad += 1
    print('checked %d enums against LWJGL: %d bad' % (len(ours), bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(*sys.argv[1:])
