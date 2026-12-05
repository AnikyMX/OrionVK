#!/usr/bin/env python3
"""Check every prototype in src/gl/api.hpp against the JNI-derived ABI in docs/gl_exports.txt
(REAL entries only). Usage: python3 -I tools/check_gl_abi.py src/gl/api.hpp docs/gl_exports.txt
"""
import re, sys

T = {'void': 'void', 'GLenum': 'i32', 'GLint': 'i32', 'GLsizei': 'i32', 'GLuint': 'i32', 'GLbitfield': 'i32',
     'GLfloat': 'f32', 'GLdouble': 'f64', 'GLboolean': 'u8',
     'GLsizeiptr': 'u64'}


def abi(t):
    t = t.replace('const ', '').strip()
    if t.endswith('*'): return 'u64'
    return T[t]


def main(api, exports):
    want = {}
    for l in open(exports):
        if l.startswith('#') or not l.strip(): continue
        k, n, a = l.split()
        want[n] = (k, a)
    bad = 0; n = 0
    for ret, name, args in re.findall(r'^((?:const )?\w+\*?)\s+(gl\w+)\((.*?)\);', open(api).read(), re.M):
        n += 1
        ps = [] if not args.strip() else [re.sub(r'\s*\w+$', '', a.strip()) for a in args.split(',')]
        got = '%s(%s)' % (abi(ret), ','.join(abi(p) for p in ps))
        if name not in want: print('NOT EXPORTED:', name); bad += 1
        elif want[name][0] != 'REAL': print('NOT REAL:', name, want[name][0]); bad += 1
        elif want[name][1] != got: print('ABI %s: ours %s, gl_exports %s' % (name, got, want[name][1])); bad += 1
    print('checked %d prototypes against gl_exports.txt: %d bad' % (n, bad))
    sys.exit(1 if bad or n == 0 else 0)


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(*sys.argv[1:])
