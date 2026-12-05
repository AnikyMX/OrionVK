#!/usr/bin/env python3
"""Derive the exact native GL symbol set Minecraft 1.12.2 can reach through Zalith LWJGL 3.3.3.

Chain (each link read from a source of truth, nothing assumed):
  1.12.2.jar  --invoke-->  org/lwjgl/* methods  --transitive bytecode closure-->  native methods
  native method --JNI symbol--> liblwjgl_opengl.so  --disassembly: [env->reserved3 + 8*i]--> index i
  GLCapabilities.<init>: PointerBuffer.get(i) -> putfield <glName>  ==> native GL symbol name

Usage:
  python3 -I tools/abi_surface.py <1.12.2.jar>[:<realms.jar>] <lwjgl_dir> <liblwjgl_opengl.so> <llvm-objdump> <out.md>
"""
import collections, glob, re, struct, subprocess, sys, zipfile

# ---------------------------------------------------------------- classfile parsing
OPLEN = {}
for op in range(256): OPLEN[op] = 1
for op in (0x10, 0x12, 0x15, 0x16, 0x17, 0x18, 0x19, 0x36, 0x37, 0x38, 0x39, 0x3a, 0xa9, 0xbc): OPLEN[op] = 2
for op in (0x11, 0x13, 0x14, 0x84, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xbb, 0xbd, 0xc0, 0xc1, 0xc6, 0xc7) + tuple(range(0x99, 0xa9)): OPLEN[op] = 3
for op in (0xb9, 0xba, 0xc8, 0xc9): OPLEN[op] = 5
OPLEN[0xc5] = 4
ACC_NATIVE = 0x0100


class Cls:
    __slots__ = ('name', 'sup', 'cp', 'methods', 'fields')


def parse_class(data):
    u2 = lambda o: struct.unpack('>H', data[o:o+2])[0]
    u4 = lambda o: struct.unpack('>I', data[o:o+4])[0]
    n = u2(8); i = 10; cp = [None] * n; k = 1
    while k < n:
        t = data[i]
        if t == 1: l = u2(i+1); cp[k] = ('U', data[i+3:i+3+l].decode('utf8', 'replace')); i += 3 + l
        elif t == 3: cp[k] = ('I', struct.unpack('>i', data[i+1:i+5])[0]); i += 5
        elif t == 4: cp[k] = ('Fl', struct.unpack('>f', data[i+1:i+5])[0]); i += 5
        elif t == 5: cp[k] = ('J', struct.unpack('>q', data[i+1:i+9])[0]); i += 9; k += 1
        elif t == 6: cp[k] = ('Dd', struct.unpack('>d', data[i+1:i+9])[0]); i += 9; k += 1
        elif t == 7: cp[k] = ('C', u2(i+1)); i += 3
        elif t == 8: cp[k] = ('S', u2(i+1)); i += 3
        elif t in (16, 19, 20): i += 3
        elif t in (9, 10, 11): cp[k] = ({9: 'F', 10: 'M', 11: 'IM'}[t], u2(i+1), u2(i+3)); i += 5
        elif t == 12: cp[k] = ('NT', u2(i+1), u2(i+3)); i += 5
        elif t == 15: i += 4
        elif t == 17: i += 5
        elif t == 18: cp[k] = ('Indy', u2(i+1), u2(i+3)); i += 5
        else: raise ValueError(t)
        k += 1
    c = Cls(); c.cp = cp
    utf = lambda x: cp[x][1]
    c.name = utf(cp[u2(i+2)][1]); s = u2(i+4); c.sup = utf(cp[s][1]) if s else None
    i += 6; i += 2 + 2 * u2(i)

    def table(i, want_code):
        out = {}; cnt = u2(i); i += 2
        for _ in range(cnt):
            acc, nm, ds, ac = struct.unpack('>HHHH', data[i:i+8]); i += 8; code = None
            for _ in range(ac):
                an = utf(u2(i)); al = u4(i+2)
                if want_code and an == 'Code':
                    cl = u4(i+10); code = data[i+14:i+14+cl]
                elif not want_code and an == 'ConstantValue':
                    code = cp[u2(i+6)]  # fields: the ConstantValue constant-pool entry
                i += 6 + al
            out[(utf(nm), utf(ds))] = (acc, code)
        return out, i
    c.fields, i = table(i, False)
    c.methods, i = table(i, True)
    return c


def member(cls, idx):
    e = cls.cp[idx]; cp = cls.cp
    owner = cp[cp[e[1]][1]][1]; nt = cp[e[2]]
    return e[0], owner, cp[nt[1]][1], cp[nt[2]][1]


def walk(code):
    """Yield (pc, opcode, operand_bytes) over a Code attribute."""
    pc = 0
    while pc < len(code):
        op = code[pc]
        if op == 0xaa:  # tableswitch
            p = (pc + 4) & ~3; lo, hi = struct.unpack('>ii', code[p+4:p+12]); ln = p + 12 + 4 * (hi - lo + 1) - pc
        elif op == 0xab:  # lookupswitch
            p = (pc + 4) & ~3; np_ = struct.unpack('>i', code[p+4:p+8])[0]; ln = p + 8 + 8 * np_ - pc
        elif op == 0xc4:  # wide
            ln = 6 if code[pc+1] == 0x84 else 4
        else:
            ln = OPLEN[op]
        yield pc, op, code[pc+1:pc+ln]
        pc += ln


# ---------------------------------------------------------------- JNI name mangling (JNI spec)
def mangle(s):
    out = []
    for ch in s:
        if ch == '/': out.append('_')
        elif ch == '_': out.append('_1')
        elif ch == ';': out.append('_2')
        elif ch == '[': out.append('_3')
        elif ch.isalnum() and ord(ch) < 128: out.append(ch)
        else: out.append('_0%04x' % ord(ch))
    return ''.join(out)


def game_classes(game):  # 1.12.2.jar[:realms-1.10.22.jar]
    for g in game.split(':'):
        with zipfile.ZipFile(g) as z:
            for n in z.namelist():
                if n.endswith('.class'): yield n, z.read(n)


def main(game, libdir, so, objdump, out):
    classes = {}
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if n.endswith('.class') and not n.startswith('META-INF/'):
                    c = parse_class(z.read(n)); classes.setdefault(c.name, c)

    # roots: everything the game references in org/lwjgl
    roots = set(); game_fields = set()
    for n, data in game_classes(game):
        c = parse_class(data)
        for k, e in enumerate(c.cp):
            if isinstance(e, tuple) and e[0] in ('M', 'IM', 'F'):
                kind, owner, nm, ds = member(c, k)
                if owner.startswith('org/lwjgl/'):
                    (game_fields if kind == 'F' else roots).add((owner, nm, ds))

    def resolve(owner, nm, ds):
        k = owner
        while k in classes:
            if (nm, ds) in classes[k].methods: return k
            k = classes[k].sup
        return None

    seen = set(); natives = set(); strings = collections.defaultdict(set); unresolved = set()
    work = [(o, n, d) for o, n, d in roots]
    touched = set()
    while work:
        o, n, d = work.pop()
        k = resolve(o, n, d)
        if k is None:
            if o.startswith('org/lwjgl/'): unresolved.add((o, n, d))
            continue
        if (k, n, d) in seen: continue
        seen.add((k, n, d))
        if k not in touched:
            touched.add(k)
            if ('<clinit>', '()V') in classes[k].methods: work.append((k, '<clinit>', '()V'))
        acc, code = classes[k].methods[(n, d)]
        if acc & ACC_NATIVE: natives.add((k, n, d)); continue
        if code is None: continue
        c = classes[k]; indy = False
        for pc, op, arg in walk(code):
            if op in (0xb6, 0xb7, 0xb8, 0xb9):
                _, mo, mn, md = member(c, struct.unpack('>H', arg[:2])[0])
                work.append((mo, mn, md))
            elif op == 0xba: indy = True
            elif op in (0x12, 0x13):
                ix = arg[0] if op == 0x12 else struct.unpack('>H', arg)[0]
                e = c.cp[ix]
                if e and e[0] == 'S':
                    s = c.cp[e[1]][1]
                    if re.fullmatch(r'(egl|gl|glX|wgl|OSMesa)[A-Z]\w*', s): strings[s].add(k)
        if indy:  # lambda bodies live in the same class
            for (mn, md) in c.methods:
                if mn.startswith('lambda$'): work.append((k, mn, md))

    # GLCapabilities.<init>: index -> function name
    caps = classes['org/lwjgl/opengl/GLCapabilities']
    idx2name = {}
    for (mn, md), (acc, code) in caps.methods.items():
        if mn != '<init>' or code is None: continue
        last = None; prev_get = False
        for pc, op, arg in walk(code):
            if 0x02 <= op <= 0x08: last = op - 0x03
            elif op == 0x10: last = struct.unpack('>b', arg)[0]
            elif op == 0x11: last = struct.unpack('>h', arg)[0]
            elif op in (0x12, 0x13):
                ix = arg[0] if op == 0x12 else struct.unpack('>H', arg)[0]
                e = caps.cp[ix]; last = e[1] if e and e[0] == 'I' else last
            elif op == 0xb6:
                _, mo, mn2, md2 = member(caps, struct.unpack('>H', arg)[0])
                prev_get = (mo, mn2, md2) == ('org/lwjgl/PointerBuffer', 'get', '(I)J'); continue
            elif op == 0xb5 and prev_get:
                _, fo, fn, fd = member(caps, struct.unpack('>H', arg)[0])
                if fd == 'J': idx2name[last] = fn
            prev_get = False

    # GLCapabilities.<init>: boolean flag -> how it is computed (check_* method or ext.contains literal)
    flag_rule = {}
    for (mn, md), (acc, code) in caps.methods.items():
        if mn != '<init>' or code is None: continue
        pending = None
        for pc, op, arg in walk(code):
            if op == 0xb8:
                _, mo, mn2, md2 = member(caps, struct.unpack('>H', arg)[0])
                if mo == caps.name and mn2.startswith('check_'): pending = ('check', mn2)
            elif op in (0x12, 0x13):
                ix = arg[0] if op == 0x12 else struct.unpack('>H', arg)[0]
                e = caps.cp[ix]
                if e and e[0] == 'S': pending = ('ext', caps.cp[e[1]][1])
            elif op == 0xb5:
                _, fo, fn, fd = member(caps, struct.unpack('>H', arg)[0])
                if fd == 'Z' and pending: flag_rule[fn] = pending
                pending = None
    check_funcs = {}
    for (mn, md), (acc, code) in caps.methods.items():
        if not mn.startswith('check_') or code is None: continue
        names = []
        for pc, op, arg in walk(code):
            if op in (0x12, 0x13):
                ix = arg[0] if op == 0x12 else struct.unpack('>H', arg)[0]
                e = caps.cp[ix]
                if e and e[0] == 'S':
                    v = caps.cp[e[1]][1]
                    if re.fullmatch(r'gl[A-Z]\w*', v): names.append(v)
        check_funcs[mn] = names

    # liblwjgl_opengl.so: JNI symbol -> index
    dis = subprocess.run([objdump, '-d', '--no-show-raw-insn', so], capture_output=True, text=True, check=True).stdout
    body = collections.defaultdict(list); fn = None
    for l in dis.splitlines():
        m = re.match(r'^[0-9a-f]+ <(\S+)>:', l)
        if m: fn = m.group(1); continue
        if fn and '\t' in l: body[fn].append(l.split(':', 1)[1].strip())
    sym2idx = {}
    for f, ins in body.items():
        if not f.startswith('Java_'): continue
        reg = None
        for i in ins:
            m = re.match(r'ldr\s+(x\d+), \[(x\d+), #0x18\]', i)
            if m and reg is None: reg = m.group(1); continue
            if reg:
                m = re.match(r'ldr\s+(x\d+), \[' + reg + r'(?:, #(0x[0-9a-f]+))?\]', i)
                if m: sym2idx[f] = int(m.group(2) or '0', 16) // 8; break

    # every native method of every GL class -> index (to recover an ABI descriptor per GL name)
    idx_desc = collections.defaultdict(set)
    for cn, c in classes.items():
        if not cn.startswith('org/lwjgl/opengl/'): continue
        for (mn, md), (acc, code) in c.methods.items():
            if not acc & ACC_NATIVE: continue
            short = 'Java_' + mangle(cn) + '_' + mangle(mn)
            for sym in (short, short + '__' + mangle(md[1:md.index(')')])):
                if sym in sym2idx: idx_desc[sym2idx[sym]].add((mn, md))
    name2idx = {v: k for k, v in idx2name.items()}

    def abi(name):
        # prefer the raw-pointer variant (n-prefixed, no Java arrays/objects)
        ds = sorted(idx_desc.get(name2idx.get(name), ()), key=lambda t: (not t[0].startswith('n'), t[1]))
        ds = [d for d in ds if 'L' not in d[1] and '[' not in d[1]]
        if not ds: return None
        md = ds[0][1]
        conv = {'I': 'i32', 'J': 'u64', 'F': 'f32', 'D': 'f64', 'Z': 'u8', 'B': 'i8', 'S': 'i16', 'C': 'u16', 'V': 'void'}
        args = [conv[ch] for ch in md[1:md.index(')')]]
        return conv[md[md.index(')') + 1]] + '(' + ','.join(args) + ')'

    gl_natives = sorted(x for x in natives if x[0].startswith('org/lwjgl/opengl/'))
    other_natives = sorted(x for x in natives if not x[0].startswith('org/lwjgl/opengl/'))
    rows = []; errors = []; elsewhere = []
    for k, n, d in gl_natives:
        short = 'Java_' + mangle(k) + '_' + mangle(n)
        long_ = short + '__' + mangle(d[1:d.index(')')])
        sym = short if short in sym2idx else long_
        if sym not in sym2idx: elsewhere.append((k, n, d)); continue
        i = sym2idx[sym]
        if i not in idx2name: errors.append('no GLCapabilities field for index %d (%s)' % (i, sym)); continue
        rows.append((idx2name[i], i, k.rsplit('/', 1)[1] + '.' + n))

    names = sorted({r[0] for r in rows})
    capsname = 'org/lwjgl/opengl/GLCapabilities'
    caps_only = sorted(s for s in strings if strings[s] == {capsname})
    dyn = sorted(s for s in strings if strings[s] != {capsname})
    with open(out, 'w') as f:
        w = lambda s='': f.write(s + '\n')
        w('# Export surface (generated by tools/abi_surface.py — do not edit)')
        w()
        w('Checks: JNI symbols in .so = %d, mapped to an index = %d; GLCapabilities indices with a field = %d.'
          % (sum(1 for x in body if x.startswith('Java_')), len(sym2idx), len(idx2name)))
        w('Game roots (org/lwjgl methods) = %d; reachable LWJGL methods = %d; unresolved = %d.'
          % (len(roots), len(seen), len(unresolved)))
        w('Errors: %d' % len(errors))
        for e in errors: w('- ' + e)
        w()
        w('## A. GL symbols reached through JNI natives (%d unique)' % len(names))
        w()
        w('| GL symbol | caps index | via |'); w('|---|---|---|')
        by = collections.defaultdict(list)
        for nm, i, via in rows: by[(nm, i)].append(via)
        for (nm, i), v in sorted(by.items()): w('| `%s` | %d | %s |' % (nm, i, ', '.join(sorted(set(v)))))
        w()
        w('## B. Function-name strings in reachable LWJGL code (%d)' % len(dyn))
        w('Looked up at runtime through a FunctionProvider (dlsym / eglGetProcAddress).')
        w('Excluded: %d names that appear only in GLCapabilities (its checkFunctions lookup table;'
          ' every one is queried, missing ones become NULL).' % len(caps_only))
        w()
        for s in dyn: w('- `%s` (in %s)' % (s, ', '.join(sorted(x.rsplit('/', 1)[1] for x in strings[s]))))
        w()
        w('## C. Native methods not bound in liblwjgl_opengl.so (%d)' % (len(other_natives) + len(elsewhere)))
        w()
        for k, n, d in elsewhere: w('- `%s.%s%s` (org/lwjgl/opengl, no JNI symbol in the .so)' % (k, n, d))
        for k, n, d in other_natives: w('- `%s.%s%s`' % (k, n, d))
        w()
        w('## D. org/lwjgl fields read by the game (%d)' % len(game_fields))
        w()
        for o, n, d in sorted(game_fields): w('- `%s.%s` %s' % (o, n, d))
        w()
        cc = sorted(n for o, n, d in game_fields if o == 'org/lwjgl/opengl/ContextCapabilities')
        w('## F. Capability flags read by the game (%d)' % len(cc))
        w('lwjgl-lwjglx ContextCapabilities copies every GL_*/OpenGL* boolean of GLCapabilities by reflection.')
        w('A flag is true only if its condition holds AND (for check_*) every listed function resolves to non-NULL.')
        w('"absent" = no such field in GLCapabilities: always false.')
        w()
        w('| flag | rule | functions required |'); w('|---|---|---|')
        for n in cc:
            r = flag_rule.get(n)
            if r is None: w('| `%s` | absent | - |' % n)
            elif r[0] == 'ext': w('| `%s` | ext `%s` | 0 |' % (n, r[1]))
            else:
                fl = check_funcs.get(r[1], [])
                w('| `%s` | `%s` | %d: %s |' % (n, r[1], len(fl), ' '.join(fl)))
        w()
        # ---- G. Export plan for decision D11 (profile A: GL 3.0 core), D12, D13
        profile = ['OpenGL13', 'OpenGL14', 'OpenGL15', 'OpenGL20', 'OpenGL21', 'OpenGL30']
        required = set()
        for fl in profile: required.update(check_funcs[flag_rule[fl][1]])
        core_classes = lambda vias: any(not v.split('.')[0].startswith(('ARB', 'EXT')) for v in vias)
        real = {nm for (nm, i), v in by.items() if core_classes(v)}
        real |= {x for x in dyn if x.startswith('gl') and not x.startswith('glX')}
        arb_only = sorted({nm for (nm, i), v in by.items()} - real)
        stubs = sorted(required - real)
        w('## G. Export plan (D11 profile A = GL 3.0 core, D12 glXGetProcAddress, D13 shared trap)')
        w()
        w('Flags forced true: ' + ', '.join(profile) + '. 1.12.2 then takes only core paths (verified in cii.a: X,Y,M,W,ac = false; U = core).')
        w()
        w('- REAL (implemented): %d' % len(real))
        w('- STUB (address of the shared trap; needed only so checkFunctions succeeds): %d' % len(stubs))
        w('- NOT EXPORTED (ARB/EXT-only names, unreachable under profile A): %d' % len(arb_only))
        w('- Lookup entry point: `glXGetProcAddress` (GL$1 dlsyms it first).')
        w('- Real but not in profile flags: %d (%s)' % (len(real - required), ' '.join(sorted(real - required))))
        w()
        w('### REAL'); w(); w(' '.join('`%s`' % x for x in sorted(real))); w()
        w('### STUB'); w(); w(' '.join('`%s`' % x for x in stubs)); w()
        w('### NOT EXPORTED'); w(); w(' '.join('`%s`' % x for x in arb_only)); w()
        with open(out.rsplit('/', 1)[0] + '/gl_exports.txt', 'w') as g:
            g.write('# kind name abi  (abi from the LWJGL JNI descriptor; u64 = pointer or 64-bit integer)\n')
            for x in sorted(real): g.write('REAL %s %s\n' % (x, abi(x)))
            for x in stubs: g.write('STUB %s -\n' % x)
        w('## E. Unresolved references (%d)' % len(unresolved))
        w()
        for o, n, d in sorted(unresolved): w('- `%s.%s%s`' % (o, n, d))
    print('gl_symbols=%d dyn_strings=%d caps_only=%d other_natives=%d elsewhere=%d errors=%d unresolved=%d'
          % (len(names), len(dyn), len(caps_only), len(other_natives), len(elsewhere), len(errors), len(unresolved)))


if __name__ == '__main__':
    main(*sys.argv[1:6])
