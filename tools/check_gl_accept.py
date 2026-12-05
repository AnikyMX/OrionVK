#!/usr/bin/env python3
"""Cross-check: the enum values each S4 entry point accepts (host_gl_state --accepted, every value in
[-1, 0xFFFF]) against the constants 1.12.2 + LWJGL can pass (docs/gl_args_1.12.2.txt, from the
bytecode). They must be equal except for the deltas listed below, each with its reason.

Usage: python3 -I tools/check_gl_accept.py <host_gl_state> docs/gl_args_1.12.2.txt
"""
import collections, re, subprocess, sys

L0 = 0x4000; T0 = 0x84C0
# (function, arg) -> (values accepted although not seen as constants, values seen but rejected)
DELTAS = {
    # LIGHT0 + i, i < 8: bus.<clinit> and bus$q$1.a loop over 8 lights (the analysis sees i = 0, 1)
    ('glEnable', 0): ({L0 + i for i in range(2, 8)} | {L0 + 1}, set()),
    ('glDisable', 0): ({L0 + i for i in range(2, 8)} | {L0 + 1}, set()),
    ('glLightfv', 0): ({L0 + i for i in range(2, 8)}, set()),
    # D41: 4 units (ccx.b/c loop TEXTURE0 + i over post-shader samplers); bus$q$1 passes 0
    ('glActiveTexture', 0): ({T0 + 3}, {0}),
    ('glClientActiveTexture', 0): ({T0 + 2, T0 + 3}, set()),
    ('glMultiTexCoord2f', 0): ({T0, T0 + 2, T0 + 3}, set()),
    # ccv.a returns -1 for an unknown blend factor name in a post-shader JSON: INVALID_ENUM in GL
    ('glBlendFunc', 0): (set(), {-1}), ('glBlendFunc', 1): (set(), {-1}),
    ('glBlendFuncSeparate', 0): (set(), {-1}), ('glBlendFuncSeparate', 1): (set(), {-1}),
    ('glBlendFuncSeparate', 2): (set(), {-1}), ('glBlendFuncSeparate', 3): (set(), {-1}),
    # FOG_DISTANCE_MODE_NV and its values: GL_NV_fog_distance is never advertised (D11)
    ('glFogi', 0): (set(), {0x855A}), ('glFogi', 1): (set(), {0x855B, 0x855C}),
    # 1.12.2 passes OBJECT_LINEAR (0x2401) as a TexGen pname: INVALID_ENUM in GL
    ('glTexGenfv', 1): (set(), {0x2401}),
    # CONTEXT_PROFILE_MASK is GL 3.2 (LWJGL asks only for >= 3.2)
    ('glGetIntegerv', 0): (set(), {0x9126}),
    # GL_EXTENSIONS is a valid name, but NUM_EXTENSIONS = 0 makes every index INVALID_VALUE
    ('glGetStringi', 0): (set(), {0x1F03}),
}
# Entry points with the same parameter set as another (sweeps cover both).
SAME = {'glDisable': 'glEnable', 'glDisableClientState': 'glEnableClientState'}


def seen(doc):
    out = collections.defaultdict(set); name = None
    for l in open(doc):
        m = re.match(r'^(?:REAL|STUB|-) (\w+)\s+\[', l)
        if m: name = m.group(1); continue
        m = re.match(r'^  arg(\d+) I: (.*)$', l)
        if m and name:
            for tok in m.group(2).split():
                t = re.sub(r'\(.*\)$', '', tok)
                if re.fullmatch(r'-?(0x[0-9A-Fa-f]+|\d+)', t): out[(name, int(m.group(1)))].add(int(t, 0))
    return out


def main(exe, doc):
    got = {}
    for l in subprocess.run([exe, '--accepted'], capture_output=True, text=True, check=True).stdout.splitlines():
        m = re.match(r'^(\w+) arg(\d+):(.*)$', l)
        got[(m.group(1), int(m.group(2)))] = {int(x) for x in m.group(3).split()}
    want = seen(doc)
    bad = 0
    for key in sorted(got):
        src = (SAME.get(key[0], key[0]), key[1])
        add, rej = DELTAS.get(key, (set(), set()))
        expect = (want.get(key) or want.get(src, set())) - rej | add
        if not (rej <= (want.get(key) or want.get(src, set()))): print('stale delta (not seen):', key, sorted(rej)); bad += 1
        if got[key] != expect:
            bad += 1
            f = lambda s: ' '.join('%#x' % v if v >= 0 else str(v) for v in sorted(s))
            print('%s arg%d: extra [%s] missing [%s]' % (key[0], key[1], f(got[key] - expect), f(expect - got[key])))
    print('checked %d parameters: %d mismatches' % (len(got), bad))
    sys.exit(1 if bad or not got else 0)


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(*sys.argv[1:])
