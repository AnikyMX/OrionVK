#!/usr/bin/env python3
"""Constant arguments Minecraft 1.12.2 passes to each native GL function (through LWJGL 3.3.3).

Whole-program abstract interpretation over the game jar + every LWJGL jar:
  - every method of the game is a root; LWJGL methods are followed through the call graph;
  - inside a method, each stack/local slot holds a set of symbolic atoms:
      ('c', value, type)        a constant (typed: 8 and 8.0 differ) (ldc / iconst / bipush / sipush, folded arithmetic)
      ('p', method, k)          the k-th declared parameter of `method`
      ('f', class, field)       a primitive field read (resolved from every store to it)
      ('r', method)             the value(s) `method` returns (ireturn / freturn)
      ('x', op, a, b)           int arithmetic over atoms (iadd/ior/... ; folded after resolution)
      ('u', why)                unknown (array element, call result, ...)
    branches merge forward (union); back edges are not followed (loop bodies see the pre-loop state);
  - sinks are the native methods of org/lwjgl/opengl/* classes; parameters are resolved through
    every call edge, fields through every putfield/putstatic.
Over-approximation where merges union values; 'unknown' is reported with sample call sites, so
nothing unresolved is hidden.

Usage: python3 -I tools/gl_args.py <1.12.2.jar>[:<realms.jar>] <lwjgl_dir> <docs/gl_exports.txt> <out.txt>
"""
import collections, glob, os, re, struct, sys, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from abi_surface import parse_class, member, walk, ACC_NATIVE  # noqa: E402

CAP = 256  # max resolved constants per value before it is reported as 'too many'
U = lambda why: frozenset([('u', why)])
C = lambda v: ('c', v, type(v).__name__)  # typed: ('c', 8) == ('c', 8.0) in Python


def params(desc):
    """Declared parameter types of a method descriptor, e.g. '(IJ[F)V' -> ['I','J','[F']."""
    out = []; i = 1
    while desc[i] != ')':
        j = i
        while desc[j] == '[': j += 1
        if desc[j] == 'L': j = desc.index(';', j)
        out.append(desc[i:j+1]); i = j + 1
    return out, desc[i+1:]


def size(t): return 2 if t in ('J', 'D') else 1


def arith(op, a, b):
    if not (isinstance(a, int) and isinstance(b, int)): return None
    try:
        if op == 'iadd': r = a + b
        elif op == 'isub': r = a - b
        elif op == 'imul': r = a * b
        elif op == 'ior': r = a | b
        elif op == 'iand': r = a & b
        elif op == 'ixor': r = a ^ b
        elif op == 'ishl': r = a << (b & 31)
        elif op == 'ishr': r = a >> (b & 31)
        else: return None
    except TypeError:
        return None
    r &= 0xffffffff
    return r - (1 << 32) if r & 0x80000000 else r


INT_OPS = {0x60: 'iadd', 0x64: 'isub', 0x68: 'imul', 0x78: 'ishl', 0x7a: 'ishr', 0x7e: 'iand', 0x80: 'ior', 0x82: 'ixor'}


class Analyzer:
    def __init__(self, classes, game_names):
        self.classes = classes
        self.children = collections.defaultdict(list)
        for c in classes.values():
            if c.sup: self.children[c.sup].append(c.name)
        self.edges = collections.defaultdict(list)      # callee -> [(caller, args)]
        self.stores = collections.defaultdict(list)     # (class, field) -> [(method, value)]
        self.sinks = collections.defaultdict(list)      # native -> [(caller, args)]
        self.returns = collections.defaultdict(list)    # method -> [(method, returned value)]
        self.seen = set(); self.work = []; self.memo = {}
        for n in game_names:
            c = classes[n]
            for (mn, md) in c.methods: self.work.append((n, mn, md))

    def resolve(self, owner, nm, ds):
        k = owner
        while k in self.classes:
            if (nm, ds) in self.classes[k].methods: return k
            k = self.classes[k].sup
        return None

    def targets(self, op, owner, nm, ds):
        k = self.resolve(owner, nm, ds)
        out = [k] if k else []
        if op in (0xb6, 0xb9):  # virtual / interface: overrides in subclasses too
            stack = list(self.children.get(owner, ()))
            while stack:
                s = stack.pop()
                if (nm, ds) in self.classes[s].methods: out.append(s)
                stack.extend(self.children.get(s, ()))
        return [(t, nm, ds) for t in dict.fromkeys(out)]

    def field_owner(self, owner, nm):
        k = owner
        while k in self.classes:
            if any(f == nm for f, _ in self.classes[k].fields): return k
            k = self.classes[k].sup
        return owner

    def run(self):
        while self.work:
            m = self.work.pop()
            if m in self.seen: continue
            self.seen.add(m)
            c = self.classes[m[0]]
            if ('<clinit>', '()V') in c.methods: self.work.append((m[0], '<clinit>', '()V'))
            acc, code = c.methods[(m[1], m[2])]
            if acc & ACC_NATIVE or code is None: continue
            rec, loopvars = self.interpret(m, c, acc, code, None)
            if loopvars: rec, _ = self.interpret(m, c, acc, code, loopvars)
            for kind, key, val in rec:
                if kind == 'work': self.work.append(key)
                else: getattr(self, kind)[key].append(val)

    def interpret(self, m, c, acc, code, loopvars):
        """One forward pass. Returns (records, loop-carried locals per back-edge target). With
        `loopvars` given, those locals also hold ('u', 'loop') at their loop head."""
        cp = c.cp
        where = ' @%s.%s' % (m[0], m[1])
        U = lambda why: frozenset([('u', why + where)])  # unknowns name the method that created them
        rec = []; snap = {}; changed = collections.defaultdict(set); cur = [0]
        back = set()
        for pc, op, arg in walk(code):
            if 0x99 <= op <= 0xa7 or op in (0xc6, 0xc7):
                if struct.unpack('>h', arg[:2])[0] < 0: back.add(pc + struct.unpack('>h', arg[:2])[0])
            elif op == 0xc8 and struct.unpack('>i', arg[:4])[0] < 0: back.add(pc + struct.unpack('>i', arg[:4])[0])
        ptypes, _ = params(m[2])
        loc = {}; slot = 0
        if not acc & 0x0008: loc[0] = U('this'); slot = 1
        for k, t in enumerate(ptypes):
            loc[slot] = frozenset([('p', m, k)]); slot += size(t)
        stack = []; saved = {}; falls = True

        def merge(a, b):
            if a is None: return b
            st = [x | y if x is not None and y is not None else (x or y)
                  for x, y in zip(a[0], b[0])] if len(a[0]) == len(b[0]) else a[0]
            lc = dict(a[1])
            for k2, v in b[1].items(): lc[k2] = lc[k2] | v if k2 in lc else v
            return (st, lc)

        def jump(t):
            if t <= cur[0]:
                for ix, v in loc.items():
                    if snap.get(t, {}).get(ix) != v: changed[t].add(ix)
                return
            saved[t] = merge(saved.get(t), (list(stack), dict(loc)))

        def pop(n=1):
            out = []
            for _ in range(n): out.append(stack.pop() if stack else U('underflow'))
            return out[::-1]

        def push(v, sz=1):
            stack.append(v)
            if sz == 2: stack.append(None)

        def popv(t):  # pop one value of type t (2 slots for J/D)
            if size(t) == 2: pop()
            return pop()[0]

        for pc, op, arg in walk(code):
            if pc in saved:
                st = merge(saved.pop(pc), (stack, loc)) if falls else saved.pop(pc)
                stack, loc = list(st[0]), dict(st[1])
            cur[0] = pc
            if pc in back:
                if loopvars:
                    for ix in loopvars.get(pc, ()): loc[ix] = loc.get(ix, U('local')) | U('loop')
                snap.setdefault(pc, dict(loc))
            falls = True
            s16 = lambda: struct.unpack('>h', arg[:2])[0]
            u16 = lambda: struct.unpack('>H', arg[:2])[0]
            if op == 0x00: pass
            elif op == 0x01: push(U('null'))
            elif 0x02 <= op <= 0x08: push(frozenset([C(op - 3)]))
            elif op in (0x09, 0x0a): push(frozenset([C(op - 9)]), 2)
            elif 0x0b <= op <= 0x0d: push(frozenset([C(float(op - 0x0b))]))
            elif op in (0x0e, 0x0f): push(frozenset([C(float(op - 0x0e))]), 2)
            elif op == 0x10: push(frozenset([C(struct.unpack('>b', arg)[0])]))
            elif op == 0x11: push(frozenset([C(s16())]))
            elif op in (0x12, 0x13, 0x14):
                e = cp[arg[0] if op == 0x12 else u16()]
                if e and e[0] in ('I', 'Fl', 'J', 'Dd'): push(frozenset([C(e[1])]), 2 if e[0] in ('J', 'Dd') else 1)
                elif e and e[0] == 'S': push(frozenset([('s', cp[e[1]][1])]))
                else: push(U('ldc-ref'))
            elif 0x15 <= op <= 0x19 or 0x1a <= op <= 0x2d:
                if op <= 0x19: t = 'IJFDA'[op - 0x15]; ix = arg[0]
                else: t = 'IJFDA'[(op - 0x1a) // 4]; ix = (op - 0x1a) % 4
                push(loc.get(ix, U('local')), size(t))
            elif 0x2e <= op <= 0x35:
                pop(2); push(U('array'), 2 if op in (0x2f, 0x31) else 1)
            elif 0x36 <= op <= 0x3a or 0x3b <= op <= 0x4e:
                if op <= 0x3a: t = 'IJFDA'[op - 0x36]; ix = arg[0]
                else: t = 'IJFDA'[(op - 0x3b) // 4]; ix = (op - 0x3b) % 4
                loc[ix] = popv(t) or U('store')
            elif 0x4f <= op <= 0x56: pop(4 if op in (0x50, 0x52) else 3)
            elif op == 0x57: pop()
            elif op == 0x58: pop(2)
            elif op == 0x59: v = pop(); stack.extend(v + v)
            elif op == 0x5a: v = pop(2); stack.extend([v[1], v[0], v[1]])
            elif op == 0x5b: v = pop(3); stack.extend([v[2], v[0], v[1], v[2]])
            elif op == 0x5c: v = pop(2); stack.extend(v + v)
            elif op == 0x5d: v = pop(3); stack.extend([v[1], v[2], v[0], v[1], v[2]])
            elif op == 0x5e: v = pop(4); stack.extend([v[2], v[3], v[0], v[1], v[2], v[3]])
            elif op == 0x5f: v = pop(2); stack.extend([v[1], v[0]])
            elif 0x60 <= op <= 0x83:
                if op in INT_OPS:
                    b, a = popv('I'), popv('I')
                    push(frozenset([('x', INT_OPS[op], a, b)]))
                elif 0x74 <= op <= 0x77: t = 'IJFD'[op - 0x74]; popv(t); push(U('neg'), size(t))
                elif 0x78 <= op <= 0x7d: t = 'IJ'[(op - 0x78) % 2]; pop(); popv(t); push(U('shift'), size(t))
                elif op >= 0x7e: t = 'IJ'[(op - 0x7e) % 2]; popv(t); popv(t); push(U('logic'), size(t))
                else: t = 'IJFD'[(op - 0x60) % 4]; popv(t); popv(t); push(U('arith'), size(t))
            elif op == 0x84: ix = arg[0]; loc[ix] = frozenset([('x', 'iadd', loc.get(ix, U('local')), frozenset([C(struct.unpack('>b', arg[1:2])[0])]))])
            elif 0x85 <= op <= 0x93:
                frm, to = {0x85: 'IJ', 0x86: 'IF', 0x87: 'ID', 0x88: 'JI', 0x89: 'JF', 0x8a: 'JD', 0x8b: 'FI', 0x8c: 'FJ',
                           0x8d: 'FD', 0x8e: 'DI', 0x8f: 'DJ', 0x90: 'DF', 0x91: 'II', 0x92: 'II', 0x93: 'II'}[op]
                v = popv(frm)
                cv = frozenset(C(float(a[1]) if to in 'FD' else int(a[1])) if a[0] == 'c' else a for a in v) if op in (0x86, 0x87, 0x8b, 0x8d, 0x8e, 0x90, 0x85, 0x88) else U('conv')
                push(cv, size(to))
            elif op == 0x94: pop(4); push(U('cmp'))
            elif op in (0x95, 0x96): pop(2); push(U('cmp'))
            elif op in (0x97, 0x98): pop(4); push(U('cmp'))
            elif 0x99 <= op <= 0x9e or op in (0xc6, 0xc7): pop(); jump(pc + s16())
            elif 0x9f <= op <= 0xa6: pop(2); jump(pc + s16())
            elif op == 0xa7: jump(pc + s16()); falls = False
            elif op == 0xc8: jump(pc + struct.unpack('>i', arg[:4])[0]); falls = False
            elif op in (0xa8, 0xa9, 0xc9): falls = False
            elif op in (0xaa, 0xab):
                pop(); p = (pc + 4) & ~3; rel = p - pc - 1
                jump(pc + struct.unpack('>i', arg[rel:rel+4])[0])
                if op == 0xaa:
                    lo, hi = struct.unpack('>ii', arg[rel+4:rel+12])
                    for i in range(hi - lo + 1): jump(pc + struct.unpack('>i', arg[rel+12+4*i:rel+16+4*i])[0])
                else:
                    n = struct.unpack('>i', arg[rel+4:rel+8])[0]
                    for i in range(n): jump(pc + struct.unpack('>i', arg[rel+12+8*i:rel+16+8*i])[0])
                falls = False
            elif op in (0xac, 0xae):  # ireturn / freturn: method results are resolved like parameters
                rec.append(('returns', m, (m, pop()[0]))); stack = []; falls = False
            elif 0xac <= op <= 0xb1 or op == 0xbf: stack = []; falls = False
            elif op in (0xb2, 0xb4):
                _, fo, fn, fd = member(c, u16())
                if op == 0xb4: pop()
                push(frozenset([('f', self.field_owner(fo, fn), fn)]) if fd in 'IFSBC' else U('field'), size(fd))
            elif op in (0xb3, 0xb5):
                _, fo, fn, fd = member(c, u16())
                v = popv(fd)
                if op == 0xb5: pop()
                if fd in ('I', 'F', 'S', 'B', 'C'): rec.append(('stores', (self.field_owner(fo, fn), fn), (m, v)))
            elif 0xb6 <= op <= 0xb9:
                _, mo, mn, md = member(c, u16())
                ps, ret = params(md)
                args = [popv(t) for t in reversed(ps)][::-1]
                if op != 0xb8: pop()
                if mo == 'org/lwjgl/system/JNI' and ps and ps[-1] == 'J':
                    # JNI.callXxx(args..., long function): the function pointer came from
                    # getFunctionAddress("glName") (tracked as an 'fp' atom)
                    for a in args[-1]:
                        if a[0] == 'fp': rec.append(('sinks', ('JNI', a[1], md), (m, args[:-1])))
                    if ret != 'V': push(U('ret'), size(ret))
                    continue
                if mn in ('getFunctionAddress', 'apiGetFunctionAddress'):
                    names = [a[1] for v in args for a in v if a[0] == 's']
                    push(frozenset(('fp', n) for n in names) or U('ret'), 2)
                    continue
                tg = self.targets(op, mo, mn, md)
                for t in tg:
                    tc = self.classes[t[0]]
                    if tc.methods[(t[1], t[2])][0] & ACC_NATIVE and t[0].startswith('org/lwjgl/opengl/'):
                        rec.append(('sinks', t, (m, args)))
                    else:
                        rec.append(('edges', t, (m, args)))
                    rec.append(('work', t, None))
                if ret in ('I', 'F', 'S', 'B', 'C', 'Z') and tg and not any(
                        self.classes[t[0]].methods[(t[1], t[2])][0] & ACC_NATIVE for t in tg):
                    push(frozenset(('r', t) for t in tg))
                elif ret != 'V': push(U('ret'), size(ret))
            elif op == 0xba:
                _, _, _, md = member_nt(c, u16())
                ps, ret = params(md)
                for t in reversed(ps): popv(t)
                if ret != 'V': push(U('indy'), size(ret))
                for (mn, md2) in c.methods:
                    if mn.startswith('lambda$'): rec.append(('work', (c.name, mn, md2), None))
            elif op == 0xbb: push(U('new'))
            elif op in (0xbc, 0xbd): pop(); push(U('newarray'))
            elif op == 0xbe: pop(); push(U('length'))
            elif op == 0xc0: pass
            elif op == 0xc1: pop(); push(U('instanceof'))
            elif op in (0xc2, 0xc3): pop()
            elif op == 0xc4:
                wop = arg[0]; ix = struct.unpack('>H', arg[1:3])[0]
                if 0x15 <= wop <= 0x19: t = 'IJFDA'[wop - 0x15]; push(loc.get(ix, U('local')), size(t))
                elif 0x36 <= wop <= 0x3a: t = 'IJFDA'[wop - 0x36]; loc[ix] = popv(t)
                elif wop == 0x84: loc[ix] = U('iinc')
                else: falls = False
            elif op == 0xc5: pop(arg[2]); push(U('multianewarray'))
            else: raise ValueError('opcode 0x%02x in %s' % (op, m))
        return rec, changed

    # ------------------------------------------------------------ resolution
    # Demand-driven: the atoms reachable from a value form a graph (parameter -> call arguments,
    # field -> stores, result -> returns, arithmetic -> operands), solved per SCC (see solve).
    def deps(self, a):
        if a[0] == 'p': src = [args[a[2]] for _, args in self.edges.get(a[1], ())]
        elif a[0] == 'r': src = [v for _, v in self.returns.get(a[1], ())]
        elif a[0] == 'f': src = [v for _, v in self.stores.get((a[1], a[2]), ())]
        elif a[0] == 'x': src = [a[2], a[3]]
        else: return ()
        return [b for v in src for b in v]

    def evaluate(self, a, val):
        get = lambda b: self.memo[b]
        if a[0] in ('p', 'r', 'f'):
            d = self.deps(a)
            if not d:
                return {('u', {'p': 'no caller of %s.%s', 'r': 'no return value from %s.%s',
                               'f': 'field never stored %s.%s'}[a[0]] % (a[1][0], a[1][1]) if a[0] != 'f'
                         else 'field never stored %s.%s' % (a[1], a[2]))}
            out = set()
            for b in d: out |= get(b)
            return out
        # 'x': fold over the operands' constants
        l = set().union(*(get(b) for b in a[2])); r = set().union(*(get(b) for b in a[3]))
        if len(l) * len(r) > CAP * 4: return {('u', 'too many')}
        out = set()
        for x in l:
            for y in r:
                if x[0] == 'c' and y[0] == 'c':
                    z = arith(a[1], x[1], y[1])
                    out.add(C(z) if z is not None else ('u', a[1]))
                else:
                    out.add(x if x[0] == 'u' else y)
        return out

    def solve(self, roots):
        """Tarjan SCCs over the unsolved atoms reachable from roots, deps first. A singleton is
        evaluated once. In a cycle every union node ends with the same set (the union of what flows
        in); arithmetic inside a cycle would count forever, so it is ('u', 'arith in a cycle')."""
        index = {}; low = {}; on = set(); st = []; n = [0]
        for root in roots:
            if root in self.memo or root in index: continue
            work = [(root, iter(self.deps(root)))]
            index[root] = low[root] = n[0]; n[0] += 1; st.append(root); on.add(root)
            while work:
                a, it = work[-1]
                for b in it:
                    if b in self.memo: continue
                    if b[0] in ('c', 'u', 's', 'fp'): self.memo[b] = {b}; continue
                    if b not in index:
                        index[b] = low[b] = n[0]; n[0] += 1; st.append(b); on.add(b)
                        work.append((b, iter(self.deps(b)))); break
                    if b in on: low[a] = min(low[a], index[b])
                else:
                    work.pop()
                    if work: low[work[-1][0]] = min(low[work[-1][0]], low[a])
                    if low[a] == index[a]:
                        comp = []
                        while True:
                            x = st.pop(); on.discard(x); comp.append(x)
                            if x == a: break
                        self.close(comp)

    def close(self, comp):
        if comp[0][0] in ('c', 'u', 's', 'fp'): self.memo[comp[0]] = {comp[0]}; return
        cyclic = len(comp) > 1 or comp[0] in self.deps(comp[0])
        if not cyclic:
            v = self.evaluate(comp[0], {})
            self.memo[comp[0]] = v if len(v) <= CAP else {('u', 'too many')}
            return
        inside = set(comp); out = set()
        for a in comp:
            if a[0] == 'x': out.add(('u', 'arith in a cycle')); continue
            for b in self.deps(a):
                if b not in inside: out |= self.memo[b]
        if len(out) > CAP: out = {('u', 'too many')}
        for a in comp: self.memo[a] = out

    def values(self, v):
        self.solve(v)
        out = set()
        for a in v: out |= self.memo[a]
        return out if len(out) <= CAP else {('u', 'too many')}


def member_nt(cls, idx):
    e = cls.cp[idx]; nt = cls.cp[e[2]]  # InvokeDynamic: (tag, bootstrap, name_and_type) — parse_class drops it
    return None, None, cls.cp[nt[1]][1], cls.cp[nt[2]][1]


# GL enum names from LWJGL's own constant fields (ConstantValue): core GL11..GL32 (C and
# compatibility classes) first; extension classes only for values no core class names.
ENUMS = {}


def load_enums(classes):
    core = sorted(n for n in classes if re.fullmatch(r'org/lwjgl/opengl/GL(1[1-5]|2[01]|3[0-2])C?', n))
    ext = sorted(n for n in classes if re.fullmatch(r'org/lwjgl/opengl/(ARB|EXT|NV)\w+', n))
    for group in (core, ext):
        names = {}
        for cn in group:
            for (fn, fd), (acc, cv) in sorted(classes[cn].fields.items()):
                if fd == 'I' and cv and cv[0] == 'I' and fn.startswith('GL_'):
                    names.setdefault(cv[1], set()).add(fn)
        for v, n in names.items(): ENUMS.setdefault(v, sorted(n))


def fmt(v, enums=False):
    if isinstance(v, float): return repr(v)
    if isinstance(v, str): return repr(v)
    if not enums or v < 0x100: return str(v)
    names = ENUMS.get(v)
    return '0x%04X' % v + ('(%s)' % '|'.join(n[3:] for n in names[:3]) if names else '')


def main(game, libdir, exports, out):
    classes = {}; game_names = []
    for g in game.split(os.pathsep):  # 1.12.2.jar[:realms-1.10.22.jar]
        with zipfile.ZipFile(g) as z:
            for n in z.namelist():
                if n.endswith('.class'):
                    c = parse_class(z.read(n)); assert c.name not in classes; classes[c.name] = c; game_names.append(c.name)
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if n.endswith('.class') and not n.startswith('META-INF/'):
                    c = parse_class(z.read(n)); classes.setdefault(c.name, c)
    an = Analyzer(classes, game_names); an.run()
    load_enums(classes)

    real = {}
    for l in open(exports):
        if l.startswith('#') or not l.strip(): continue
        k, nm, abi = l.split()
        real[nm] = k
    by_gl = collections.defaultdict(list)
    for (cn, mn, md), sites in an.sinks.items():
        gl = mn if cn == 'JNI' else mn[1:] if mn.startswith('ngl') else mn
        if cn == 'JNI': md = md[:md.index(')') - 1] + md[md.index(')'):]  # drop the function pointer
        by_gl[gl].append(((cn, mn if cn != 'JNI' else 'call', md), sites))

    with open(out, 'w') as f:
        w = lambda s='': f.write(s + '\n')
        w('# Constant arguments reaching each native GL function (generated by tools/gl_args.py — do not edit)')
        w('# reachable methods analysed: %d; GL natives reached: %d' % (len(an.seen), len(an.sinks)))
        w('# per argument: resolved constants; "?" = unresolved (reason, count) with sample callers')
        missing = sorted(set(by_gl) - set(real))
        w('# natives with no gl_exports.txt entry: %s' % (' '.join(missing) or 'none'))
        for gl in sorted(by_gl):
            for (cn, mn, md), sites in sorted(by_gl[gl]):
                ps, _ = params(md)
                callers = sorted({'%s.%s' % (m[0], m[1]) for m, _ in sites})
                w()
                w('%s %s  [%s %s.%s%s]  callers=%d' % (real.get(gl, '-'), gl, len(sites), cn.rsplit('/', 1)[-1], mn, md, len(callers)))
                for k, t in enumerate(ps):
                    if t not in ('I', 'F', 'D', 'S', 'B', 'Z'): continue
                    vals = set(); why = collections.Counter(); where = collections.defaultdict(set)
                    for m, args in sites:
                        for a in an.values(args[k]):
                            if a[0] in ('c', 's'): vals.add((a[1], a[0]) if a[0] == 's' else (a[1], a[2]))
                            else:
                                why[a[1]] += 1; where[a[1]].add('%s.%s' % (m[0], m[1]))
                    line = '  arg%d %s: %s' % (k, t, ' '.join(fmt(x, t == 'I') for x, _ in sorted(vals, key=lambda x: (x[1], x[0]))) or '-')
                    w(line)
                    for r, n in sorted(why.items(), key=lambda t: (-t[1], t[0])):
                        w('    ? %s x%d' % (r, n))


if __name__ == '__main__':
    if len(sys.argv) != 5: sys.exit(__doc__)
    main(*sys.argv[1:])
