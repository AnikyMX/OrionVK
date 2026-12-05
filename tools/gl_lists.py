#!/usr/bin/env python3
"""GL commands 1.12.2 (+ Realms) can issue while a display list is being compiled (D57).

For every game method that calls glNewList (directly or through a one-GL-call wrapper such as
GlStateManager), the invocations between that call and the matching glEndList (bytecode order) are
followed through the call graph (virtual calls: every override in a subclass) into LWJGL down to the
native GL methods. Each reachable native is classified:
  recorded   the code records it into the list (kListRecorded[] in src/gl/objects.cpp)
  immediate  executed immediately per glspec30 5.5 (kListImmediate[]; every name there must appear in
             the 5.5 text of the pinned spec)
Exit 1 if a reachable native is neither, a marker name is not in 5.5, or a NewList has no EndList in
the same method.

Usage: python3 -I tools/gl_lists.py <1.12.2.jar>[:<realms.jar>] <lwjgl_dir> <src/gl/objects.cpp> <glspec30.pdf> <out.txt>
"""
import collections, functools, glob, os, re, subprocess, sys, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from abi_surface import parse_class, member, walk, ACC_NATIVE  # noqa: E402

INVOKES = (0xb6, 0xb7, 0xb8, 0xb9)


def load(game, libdir):
    classes = {}; game_names = []
    for g in game.split(':'):
        with zipfile.ZipFile(g) as z:
            for n in z.namelist():
                if n.endswith('.class'):
                    c = parse_class(z.read(n)); classes[c.name] = c; game_names.append(c.name)
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if n.endswith('.class') and not n.startswith('META-INF/'):
                    c = parse_class(z.read(n)); classes.setdefault(c.name, c)
    return classes, game_names


class Graph:
    def __init__(self, classes):
        self.classes = classes
        self.children = collections.defaultdict(list)
        for c in classes.values():
            if c.sup: self.children[c.sup].append(c.name)
        self.memo = {}

    def invokes(self, m):
        """[(pc, op, owner, name, desc)] of method m = (class, name, desc), in bytecode order."""
        acc, code = self.classes[m[0]].methods[(m[1], m[2])]
        if acc & ACC_NATIVE or code is None: return []
        c = self.classes[m[0]]; out = []
        for pc, op, arg in walk(code):
            if op in INVOKES:
                _, owner, nm, ds = member(c, (arg[0] << 8) | arg[1])
                out.append((pc, op, owner, nm, ds))
        return out

    def targets(self, op, owner, nm, ds):
        out = []; k = owner
        while k in self.classes:
            if (nm, ds) in self.classes[k].methods: out.append(k); break
            k = self.classes[k].sup
        if op in (0xb6, 0xb9):
            st = list(self.children.get(owner, ()))
            while st:
                s = st.pop()
                if (nm, ds) in self.classes[s].methods: out.append(s)
                st.extend(self.children.get(s, ()))
        return [(t, nm, ds) for t in dict.fromkeys(out)]

    def is_gl_native(self, m):
        acc, _ = self.classes[m[0]].methods[(m[1], m[2])]
        return bool(acc & ACC_NATIVE) and m[0].startswith('org/lwjgl/opengl/') and \
            re.match(r'n?gl[A-Z]', m[1]) is not None

    def natives(self, roots):
        """GL natives reachable from roots (call graph closure)."""
        if len(roots) == 1:
            if roots[0] not in self.memo: self.memo[roots[0]] = self._natives(roots)
            return self.memo[roots[0]]
        return self._natives(roots)

    def _natives(self, roots):
        seen = set(roots); st = list(roots); out = set()
        while st:
            m = st.pop()
            if self.is_gl_native(m): out.add(gl_name(m[1])); continue
            for _, op, owner, nm, ds in self.invokes(m):
                for t in self.targets(op, owner, nm, ds):
                    if t not in seen: seen.add(t); st.append(t)
        return out


def gl_name(native):
    return native[1:] if native.startswith('ngl') else native


def marker(path, key):
    """Names in the C array `key` of path, e.g. kListRecorded[] = {"glDrawArrays", ...};"""
    m = re.search(r'\b%s\[\]\s*=\s*\{(.*?)\};' % key, open(path).read(), re.S)
    if not m: sys.exit('%s: no %s[] array' % (path, key))
    return re.findall(r'"(\w+)"', m.group(1))


def spec_55(pdf):
    """Command names listed in glspec30 5.5 'Commands Not Usable In Display Lists'."""
    txt = subprocess.run(['pdftotext', '-layout', pdf, '-'], capture_output=True, text=True, check=True).stdout
    a = txt.index('5.5     Commands Not Usable In Display Lists')
    b = txt.index('GL commands that source data from buffer objects', a)
    body = re.sub(r'Version 3\.0 \(September 23, 2008\)|5\.\d+\. [A-Z ]+\d+', ' ', txt[a:b])
    body = re.sub(r'-\s*\n\s*', '', body)  # names hyphenated across lines
    names = set(re.findall(r'\b([A-Z][A-Za-z0-9]+)\b', body))
    # 'All query commands whose names begin with Get and Is (see chapter 6)'
    return names, ('Get', 'Is')


def main(game, libdir, list_cpp, pdf, out):
    classes, game_names = load(game, libdir)
    g = Graph(classes)
    # One-GL-call wrappers: game methods whose whole closure reaches exactly one GL native.
    @functools.lru_cache(maxsize=None)
    def wraps(m, want):
        inv = g.invokes(m)
        if not inv: return False
        for _, op, owner, nm, ds in inv:
            for t in g.targets(op, owner, nm, ds):
                if g.is_gl_native(t): continue
                if t[0].startswith('org/lwjgl/') and g.natives([t]) == {want}: continue
                return False
        return g.natives([m]) == {want}

    def calls(op, owner, nm, ds, want):
        for t in g.targets(op, owner, nm, ds):
            if g.is_gl_native(t) and gl_name(t[1]) == want: return True
            if t[0].startswith('org/lwjgl/') and g.natives([t]) == {want}: return True
            if not t[0].startswith('org/lwjgl/') and wraps(t, want): return True
        return False

    regions = []; bad = 0
    for cn in sorted(game_names):
        for (mn, md) in sorted(classes[cn].methods):
            m = (cn, mn, md)
            inv = g.invokes(m)
            if not any(calls(op, o, n, d, 'glNewList') for _, op, o, n, d in inv): continue
            if wraps(m, 'glNewList'): continue  # the wrapper itself (GlStateManager.glNewList)
            inside = None
            for pc, op, o, n, d in inv:
                if calls(op, o, n, d, 'glNewList'):
                    inside = (pc, [])
                elif calls(op, o, n, d, 'glEndList'):
                    if inside is None: print('EndList without NewList in', m); bad += 1; continue
                    regions.append((m, inside[0], pc, inside[1])); inside = None
                elif inside is not None:
                    inside[1].extend(g.targets(op, o, n, d))
            if inside is not None: print('NewList without EndList in', m); bad += 1

    recorded = set(marker(list_cpp, 'kListRecorded'))
    immediate = set(marker(list_cpp, 'kListImmediate'))
    names55, prefixes = spec_55(pdf)
    for n in sorted(immediate):
        base = re.sub(r'^gl|(ARB|EXT)$', '', n)
        if base not in names55 and not base.startswith(prefixes):
            print('list-immediate name not in glspec30 5.5:', n); bad += 1

    lines = ['# GL natives reachable inside glNewList..glEndList (generated by tools/gl_lists.py — do not edit)',
             '# recorded = kListRecorded[], immediate = kListImmediate[] (glspec30 5.5) in src/gl/objects.cpp']
    union = set()
    for m, a, b, roots in regions:
        nat = g.natives(roots); union |= nat
        lines.append('%s.%s%s pc %d..%d' % (m[0], m[1], m[2], a, b))
        for n in sorted(nat):
            base = re.sub(r'(ARB|EXT)$', '', n)
            kind = 'recorded' if base in recorded else 'immediate' if (n in immediate or base in immediate) else 'UNHANDLED'
            if kind == 'UNHANDLED': bad += 1
            lines.append('  %-28s %s' % (n, kind))
    lines.append('# %d regions, %d distinct natives, %d unhandled' % (len(regions), len(union), bad))
    open(out, 'w').write('\n'.join(lines) + '\n')
    print(lines[-1][2:])
    sys.exit(1 if bad or not regions else 0)


if __name__ == '__main__':
    if len(sys.argv) != 6: sys.exit(__doc__)
    main(*sys.argv[1:])
