#!/usr/bin/env python3
"""Cross-check the GL initial state (host_gl_state --defaults) against the OpenGL 3.0 specification
(D48: third_party/khronos/glspec30.pdf, read with pdftotext -layout).

Each entry names a state-table row (chapter 6.2) by its spec name, Get command and initial value;
the row must exist in the spec (on one line, or wrapped with the value on the line just above the
name), and the dumped value must equal that initial value. Values defined in prose (table 2.11,
2.12.1, 2.12.4) are matched against the quoted sentence.

Usage: python3 -I tools/check_gl_defaults.py <host_gl_state> third_party/khronos/glspec30.pdf
"""
import re, subprocess, sys

IDENT = '1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1'
# dump key -> (spec name, Get command, spec initial value)
ROWS = [
    ('CURRENT COLOR', 'CURRENT COLOR', 'GetFloatv', '1,1,1,1'),
    ('CURRENT TEXTURE COORDS', 'CURRENT TEXTURE COORDS', 'GetFloatv', '0,0,0,1'),
    ('CURRENT NORMAL', 'CURRENT NORMAL', 'GetFloatv', '0,0,1'),
    ('VERTEX ARRAY', 'VERTEX ARRAY', 'IsEnabled', 'FALSE'),
    ('NORMAL ARRAY', 'NORMAL ARRAY', 'IsEnabled', 'FALSE'),
    ('COLOR ARRAY', 'COLOR ARRAY', 'IsEnabled', 'FALSE'),
    ('TEXTURE COORD ARRAY', 'TEXTURE COORD ARRAY', None, 'FALSE'),
    # S5 vertex arrays (tables 6.6-6.9)
    ('VERTEX ARRAY SIZE', 'VERTEX ARRAY SIZE', 'GetIntegerv', '4'),
    ('VERTEX ARRAY TYPE', 'VERTEX ARRAY TYPE', 'GetIntegerv', 'FLOAT'),
    ('VERTEX ARRAY STRIDE', 'VERTEX ARRAY STRIDE', 'GetIntegerv', '0'),
    ('VERTEX ARRAY POINTER', 'VERTEX ARRAY POINTER', 'GetPointerv', '0'),
    ('NORMAL ARRAY TYPE', 'NORMAL ARRAY TYPE', 'GetIntegerv', 'FLOAT'),
    ('NORMAL ARRAY STRIDE', 'NORMAL ARRAY STRIDE', 'GetIntegerv', '0'),
    ('NORMAL ARRAY POINTER', 'NORMAL ARRAY POINTER', 'GetPointerv', '0'),
    ('COLOR ARRAY SIZE', 'COLOR ARRAY SIZE', 'GetIntegerv', '4'),
    ('COLOR ARRAY TYPE', 'COLOR ARRAY TYPE', 'GetIntegerv', 'FLOAT'),
    ('COLOR ARRAY STRIDE', 'COLOR ARRAY STRIDE', 'GetIntegerv', '0'),
    ('COLOR ARRAY POINTER', 'COLOR ARRAY POINTER', 'GetPointerv', '0'),
    ('TEXTURE COORD ARRAY SIZE', 'TEXTURE COORD ARRAY SIZE', 'GetIntegerv', '4'),
    ('TEXTURE COORD ARRAY TYPE', 'TEXTURE COORD ARRAY TYPE', 'GetIntegerv', 'FLOAT'),
    ('TEXTURE COORD ARRAY STRIDE', 'TEXTURE COORD ARRAY STRIDE', 'GetIntegerv', '0'),
    ('TEXTURE COORD ARRAY POINTER', 'TEXTURE COORD ARRAY POINTER', 'GetPointerv', '0'),
    ('ARRAY BUFFER BINDING', 'ARRAY BUFFER BINDING', 'GetIntegerv', '0'),
    ('VERTEX ARRAY BUFFER BINDING', 'VERTEX ARRAY BUFFER BINDING', 'GetIntegerv', '0'),
    ('NORMAL ARRAY BUFFER BINDING', 'NORMAL ARRAY BUFFER BINDING', 'GetIntegerv', '0'),
    ('COLOR ARRAY BUFFER BINDING', 'COLOR ARRAY BUFFER BINDING', 'GetIntegerv', '0'),
    ('TEXTURE COORD ARRAY BUFFER BINDING', 'TEXTURE COORD ARRAY BUFFER BINDING', 'GetIntegerv', '0'),
    ('MATRIX MODE', 'MATRIX MODE', 'GetIntegerv', 'MODELVIEW'),
    ('MODELVIEW STACK DEPTH', 'MODELVIEW STACK DEPTH', 'GetIntegerv', '1'),
    ('PROJECTION STACK DEPTH', 'PROJECTION STACK DEPTH', 'GetIntegerv', '1'),
    ('TEXTURE STACK DEPTH', 'TEXTURE STACK DEPTH', 'GetIntegerv', '1'),
    ('TEXTURE MATRIX', 'TEXTURE MATRIX', 'GetFloatv', 'Identity'),
    ('NORMALIZE', 'NORMALIZE', 'IsEnabled', 'FALSE'),
    ('RESCALE NORMAL', 'RESCALE NORMAL', 'IsEnabled', 'FALSE'),
    ('FOG COLOR', 'FOG COLOR', 'GetFloatv', '0,0,0,0'),
    ('FOG DENSITY', 'FOG DENSITY', 'GetFloatv', '1.0'),
    ('FOG START', 'FOG START', 'GetFloatv', '0.0'),
    ('FOG END', 'FOG END', 'GetFloatv', '1.0'),
    ('FOG MODE', 'FOG MODE', 'GetIntegerv', 'EXP'),
    ('FOG', 'FOG', 'IsEnabled', 'FALSE'),
    ('SHADE MODEL', 'SHADE MODEL', 'GetIntegerv', 'SMOOTH'),
    ('LIGHTING', 'LIGHTING', 'IsEnabled', 'FALSE'),
    ('COLOR MATERIAL', 'COLOR MATERIAL', 'IsEnabled', 'FALSE'),
    ('COLOR MATERIAL PARAMETER', 'COLOR MATERIAL PARAMETER', 'GetIntegerv', 'AMBIENT AND DIFFUSE'),
    ('COLOR MATERIAL FACE', 'COLOR MATERIAL FACE', 'GetIntegerv', 'FRONT AND BACK'),
    ('MATERIAL AMBIENT FRONT', 'AMBIENT', 'GetMaterialfv', '(0.2,0.2,0.2,1.0)'),
    ('MATERIAL AMBIENT BACK', 'AMBIENT', 'GetMaterialfv', '(0.2,0.2,0.2,1.0)'),
    ('MATERIAL DIFFUSE FRONT', 'DIFFUSE', 'GetMaterialfv', '(0.8,0.8,0.8,1.0)'),
    ('MATERIAL DIFFUSE BACK', 'DIFFUSE', 'GetMaterialfv', '(0.8,0.8,0.8,1.0)'),
    ('LIGHT MODEL AMBIENT', 'LIGHT MODEL AMBIENT', 'GetFloatv', '(0.2,0.2,0.2,1.0)'),
    ('LINE WIDTH', 'LINE WIDTH', 'GetFloatv', '1.0'),
    ('CULL FACE', 'CULL FACE', 'IsEnabled', 'FALSE'),
    ('CULL FACE MODE', 'CULL FACE MODE', 'GetIntegerv', 'BACK'),
    ('POLYGON MODE FRONT', 'POLYGON MODE', 'GetIntegerv', 'FILL'),
    ('POLYGON MODE BACK', 'POLYGON MODE', 'GetIntegerv', 'FILL'),
    ('POLYGON OFFSET FACTOR', 'POLYGON OFFSET FACTOR', 'GetFloatv', '0'),
    ('POLYGON OFFSET UNITS', 'POLYGON OFFSET UNITS', 'GetFloatv', '0'),
    ('POLYGON OFFSET LINE', 'POLYGON OFFSET LINE', 'IsEnabled', 'FALSE'),
    ('POLYGON OFFSET FILL', 'POLYGON OFFSET FILL', 'IsEnabled', 'FALSE'),
    ('ACTIVE TEXTURE', 'ACTIVE TEXTURE', 'GetIntegerv', 'TEXTURE0'),
    ('CLIENT ACTIVE TEXTURE', 'CLIENT ACTIVE TEXTURE', None, 'TEXTURE0'),
    ('TEXTURE ENV MODE', 'TEXTURE ENV MODE', 'GetTexEnviv', 'MODULATE'),
    ('TEXTURE ENV COLOR', 'TEXTURE ENV COLOR', 'GetTexEnvfv', '0,0,0,0'),
    ('COMBINE RGB', 'COMBINE RGB', 'GetTexEnviv', 'MODULATE'),
    ('COMBINE ALPHA', 'COMBINE ALPHA', 'GetTexEnviv', 'MODULATE'),
    ('SRC0 RGB', 'SRC0 RGB', 'GetTexEnviv', 'TEXTURE'),
    ('SRC1 RGB', 'SRC1 RGB', 'GetTexEnviv', 'PREVIOUS'),
    ('SRC2 RGB', 'SRC2 RGB', 'GetTexEnviv', 'CONSTANT'),
    ('SRC0 ALPHA', 'SRC0 ALPHA', 'GetTexEnviv', 'TEXTURE'),
    ('SRC1 ALPHA', 'SRC1 ALPHA', 'GetTexEnviv', 'PREVIOUS'),
    ('SRC2 ALPHA', 'SRC2 ALPHA', 'GetTexEnviv', 'CONSTANT'),
    ('OPERAND0 RGB', 'OPERAND0 RGB', 'GetTexEnviv', 'SRC COLOR'),
    ('OPERAND1 RGB', 'OPERAND1 RGB', 'GetTexEnviv', 'SRC COLOR'),
    ('OPERAND2 RGB', 'OPERAND2 RGB', 'GetTexEnviv', 'SRC ALPHA'),
    ('OPERAND0 ALPHA', 'OPERAND0 ALPHA', 'GetTexEnviv', 'SRC ALPHA'),
    ('OPERAND1 ALPHA', 'OPERAND1 ALPHA', 'GetTexEnviv', 'SRC ALPHA'),
    ('OPERAND2 ALPHA', 'OPERAND2 ALPHA', 'GetTexEnviv', 'SRC ALPHA'),
    ('RGB SCALE', 'RGB SCALE', 'GetTexEnvfv', '1.0'),
    ('ALPHA SCALE', 'ALPHA SCALE', 'GetTexEnvfv', '1.0'),
    ('ALPHA TEST', 'ALPHA TEST', 'IsEnabled', 'FALSE'),
    ('ALPHA TEST FUNC', 'ALPHA TEST FUNC', 'GetIntegerv', 'ALWAYS'),
    ('ALPHA TEST REF', 'ALPHA TEST REF', 'GetIntegerv', '0'),
    ('DEPTH TEST', 'DEPTH TEST', 'IsEnabled', 'FALSE'),
    ('DEPTH FUNC', 'DEPTH FUNC', 'GetIntegerv', 'LESS'),
    ('BLEND', 'BLEND', 'IsEnabledi', 'FALSE'),
    ('BLEND SRC RGB', 'BLEND SRC RGB (v1.3:BLEND SRC)', 'GetIntegerv', 'ONE'),
    ('BLEND SRC ALPHA', 'BLEND SRC ALPHA', 'GetIntegerv', 'ONE'),
    ('BLEND DST RGB', 'BLEND DST RGB (v1.3:BLEND DST)', 'GetIntegerv', 'ZERO'),
    ('BLEND DST ALPHA', 'BLEND DST ALPHA', 'GetIntegerv', 'ZERO'),
    ('BLEND EQUATION RGB', 'BLEND EQUATION RGB', 'GetIntegerv', 'FUNC ADD'),
    ('BLEND EQUATION ALPHA', 'BLEND EQUATION ALPHA', 'GetIntegerv', 'FUNC ADD'),
    ('COLOR LOGIC OP', 'COLOR LOGIC OP', 'IsEnabled', 'FALSE'),
    ('LOGIC OP MODE', 'LOGIC OP MODE', 'GetIntegerv', 'COPY'),
    ('COLOR WRITEMASK', 'COLOR WRITEMASK', None, '(TRUE,TRUE,TRUE,TRUE)'),
    ('DEPTH WRITEMASK', 'DEPTH WRITEMASK', 'GetBooleanv', 'TRUE'),
    ('COLOR CLEAR VALUE', 'COLOR CLEAR VALUE', 'GetFloatv', '0,0,0,0'),
    ('DEPTH CLEAR VALUE', 'DEPTH CLEAR VALUE', 'GetIntegerv', '1'),
    ('UNPACK ALIGNMENT', 'UNPACK ALIGNMENT', 'GetIntegerv', '4'),
    ('PACK ALIGNMENT', 'PACK ALIGNMENT', 'GetIntegerv', '4'),
    ('ATTRIB STACK DEPTH', 'ATTRIB STACK DEPTH', 'GetIntegerv', '0'),
    ('TEXTURE 2D', 'TEXTURE xD', 'IsEnabled', 'FALSE'),
]
for c in 'STRQ':
    ROWS.append(('TEXTURE GEN ' + c, 'TEXTURE GEN x', 'IsEnabled', 'FALSE'))
    ROWS.append(('TEXTURE GEN MODE ' + c, 'TEXTURE GEN MODE', 'GetTexGeniv', 'EYE LINEAR'))
for i in range(8):
    ROWS.append(('LIGHT%d AMBIENT' % i, 'AMBIENT', 'GetLightfv', '(0.0,0.0,0.0,1.0)'))
    ROWS.append(('LIGHT%d POSITION' % i, 'POSITION', 'GetLightfv', '(0.0,0.0,1.0,0.0)'))
    ROWS.append(('LIGHT%d' % i, 'LIGHTi', 'IsEnabled', 'FALSE'))
# dump key -> (sentence fragment that must be in the spec, value it states)
PROSE = [
    ('MODELVIEW MATRIX', r'LoadIdentity\( void \);\s+effectively calls LoadMatrix with the identity', IDENT),
    ('PROJECTION MATRIX', r'LoadIdentity\( void \);\s+effectively calls LoadMatrix with the identity', IDENT),
    ('LIGHT0 DIFFUSE', r'dcli \(i = 0\)\s+color\s+\(1\.0, 1\.0, 1\.0, 1\.0\)', '1,1,1,1'),
    ('LIGHT0 SPECULAR', r'scli \(i = 0\)\s+color\s+\(1\.0, 1\.0, 1\.0, 1\.0\)', '1,1,1,1'),
    ('EYE PLANE S', r'of pi for s are all 0 except p1 which is one', '1,0,0,0'),
    ('EYE PLANE T', r'for t all the pi are zero except p2 , which\s+is 1', '0,1,0,0'),
    ('EYE PLANE R', r'The values of pi for r and q are all 0', '0,0,0,0'),
    ('EYE PLANE Q', r'The values of pi for r and q are all 0', '0,0,0,0'),
    ('VIEWPORT', r'with the GL context \(see chapter 4\), then w and h are initially set to zero', '0,0,0,0'),
]
for i in range(1, 8):
    PROSE.append(('LIGHT%d DIFFUSE' % i, r'dcli \(i > 0\)\s+color\s+\(0\.0, 0\.0, 0\.0, 1\.0\)', '0,0,0,1'))
    PROSE.append(('LIGHT%d SPECULAR' % i, r'scli \(i > 0\)\s+color\s+\(0\.0, 0\.0, 0\.0, 1\.0\)', '0,0,0,1'))


def norm(v):
    """Spec value text -> comparable form (tuple of floats, or upper-case token)."""
    v = v.strip()
    if v == 'Identity': v = IDENT
    nums = re.findall(r'-?\d+(?:\.\d+)?', v)
    if nums and re.fullmatch(r'[\s(),\d.\-]+', v): return tuple(float(x) for x in nums)
    return v.replace(' ', '_').replace('(TRUE,TRUE,TRUE,TRUE)', '(TRUE,TRUE,TRUE,TRUE)')


def main(exe, pdf):
    text = subprocess.run(['pdftotext', '-layout', pdf, '-'], capture_output=True, text=True, check=True).stdout
    lines = [re.sub(r'\s{2,}', '  ', l.strip()) for l in text.split('\n')]
    flat = re.sub(r'\s+', ' ', text)
    dump = {}
    for l in subprocess.run([exe, '--defaults'], capture_output=True, text=True, check=True).stdout.splitlines():
        if ' = ' not in l: print('dump:', l); continue
        k, v = l.split(' = ', 1)
        dump[k] = norm(v.replace(' ', ',') if re.fullmatch(r'[-\d. e+]+', v) else v)
    bad = 0; n = 0
    for key, name, get, value in ROWS:
        n += 1
        def has(line, s): return re.search(r'(^|  )' + re.escape(s) + r'(  |$)', line) is not None
        found = False
        for i, l in enumerate(lines):
            if not has(l, name): continue
            j = i - 1  # a wrapped row has its values on the previous text line (skip blanks, page numbers)
            while j > 0 and re.fullmatch(r'\d*|Version 3\.0 \(September 23, 2008\)', lines[j]): j -= 1
            k = i + 1  # some tables put the Get command on the text line below the row
            while k < len(lines) - 1 and re.fullmatch(r'|\d+\.\d+\. STATE TABLES', lines[k]): k += 1
            for row in (l, lines[j]):
                if has(row, value) and (get is None or has(row, get) or has(l, get) or has(lines[k], get)):
                    found = True
            if found: break
        if not found: print('SPEC ROW NOT FOUND: %s | %s | %s' % (name, get, value)); bad += 1; continue
        if dump.get(key) != norm(value):
            print('MISMATCH %s: ours %r, glspec30 %r' % (key, dump.get(key), norm(value))); bad += 1
    for key, pattern, value in PROSE:
        n += 1
        if not re.search(pattern, flat): print('SPEC TEXT NOT FOUND for %s: %s' % (key, pattern)); bad += 1; continue
        if dump.get(key) != norm(value): print('MISMATCH %s: ours %r, glspec30 %r' % (key, dump.get(key), norm(value))); bad += 1
    print('checked %d initial values against glspec30: %d bad' % (n, bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(*sys.argv[1:])
