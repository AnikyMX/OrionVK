#!/usr/bin/env python3
"""Cross-reference: LWJGL members referenced by a game jar vs. members defined in LWJGL jars.

Usage: python3 -I tools/jvm_refs.py <game.jar>[:<realms.jar>] <lwjgl_jar_dir>
Pure classfile parsing (no JVM). Output: one line per referenced method + resolving jar.
"""
import glob, struct, sys, zipfile

def _cp(data):
    n = struct.unpack('>H', data[8:10])[0]; i = 10; cp = [None] * n; k = 1
    while k < n:
        t = data[i]
        if t == 1:
            l = struct.unpack('>H', data[i+1:i+3])[0]; cp[k] = data[i+3:i+3+l].decode('utf8', 'replace'); i += 3 + l
        elif t in (3, 4): i += 5
        elif t in (5, 6): i += 9; k += 1
        elif t == 7: cp[k] = ('c', struct.unpack('>H', data[i+1:i+3])[0]); i += 3
        elif t in (8, 16, 19, 20): i += 3
        elif t in (9, 10, 11, 12): cp[k] = (t,) + struct.unpack('>HH', data[i+1:i+5]); i += 5
        elif t == 15: i += 4
        elif t in (17, 18): i += 5
        else: raise ValueError('bad cp tag %d' % t)
        k += 1
    return cp, i

def refs(data):
    cp, _ = _cp(data); out = []
    for e in cp:
        if isinstance(e, tuple) and e[0] in (9, 10, 11):
            cls = cp[cp[e[1]][1]]; nt = cp[e[2]]
            out.append(('F' if e[0] == 9 else 'M', cls, cp[nt[1]], cp[nt[2]]))
    return out

def members(data):
    cp, i = _cp(data); i += 6
    sup = struct.unpack('>H', data[i-2:i])[0]; sup = cp[cp[sup][1]] if sup else None
    ic = struct.unpack('>H', data[i:i+2])[0]; i += 2 + 2 * ic
    def tbl(i):
        c = struct.unpack('>H', data[i:i+2])[0]; i += 2; s = set()
        for _ in range(c):
            _, nm, ds, ac = struct.unpack('>HHHH', data[i:i+8]); i += 8; s.add((cp[nm], cp[ds]))
            for _ in range(ac):
                i += 6 + struct.unpack('>I', data[i+2:i+6])[0]
        return s, i
    f, i = tbl(i); m, i = tbl(i)
    return sup, f, m

def main(game, libdir):
    used = set()
    for g in game.split(':'):  # 1.12.2.jar[:realms-1.10.22.jar]
        with zipfile.ZipFile(g) as z:
            for n in z.namelist():
                if n.endswith('.class'):
                    used.update(r for r in refs(z.read(n)) if r[1].startswith('org/lwjgl/'))
    classes = {}
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if n.endswith('.class'):
                    classes.setdefault(n[:-6], (j.rsplit('/', 1)[-1], members(z.read(n))))
    miss = 0
    for kind, c, nm, ds in sorted(used):
        if kind != 'M': continue
        k, jar = c, None
        while k in classes:
            j, (sup, _, m) = classes[k]
            if (nm, ds) in m: jar = j; break
            k = sup
        if jar is None and k and k.startswith('java/'): jar = '<inherited:%s>' % k
        miss += jar is None
        print(jar or 'MISSING', c, nm, ds)
    print('# methods=%d missing=%d' % (sum(u[0] == 'M' for u in used), miss), file=sys.stderr)

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
