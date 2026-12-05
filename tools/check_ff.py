#!/usr/bin/env python3
"""Cross-checks of the S6 fixed-function interface (D61/D62) against its sources of truth.

Usage: python3 -I tools/check_ff.py <repo> <shader_tools_dir> <lwjgl_dir>

1. Uniform / push-constant blocks: every member offset of PushBlock / XformBlock / EnvBlock in src/gl/ff.hpp
   (computed from the float-array declarations) = the std140 offset glslc assigns to the GLSL member of the same
   name in Push / Xform / Env (shaders compiled here without -O, so names survive; spirv-dis).
2. Specialization constants: constant_id of VS TEX FS ENV0..3 = order of PipelineKey's vs tex fs env[4]; every
   bit #define in src/shaders/ff_common.glsl = the matching enum in ff.hpp (kX = 1u << N, or kXShift = N).
3. Enum orderings ff.cpp relies on: GL_NEVER..GL_ALWAYS (LWJGL GL11 constants) consecutive and VkCompareOp
   NEVER..ALWAYS = 0..7 in the pinned vulkan_core.h, same order; GL_CLEAR..GL_SET consecutive and ff.cpp's kOps[]
   = the VkLogicOp of the same name; every Vk value packed into a key field fits its width.
"""
import glob
import os
import re
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from abi_surface import parse_class  # noqa: E402

bad = 0


def fail(msg):
    global bad
    print('FAIL', msg)
    bad += 1


def cpp_blocks(hpp):
    consts = {'kLights': 8, 'kUnits': 4}
    out = {}
    for name, body in re.findall(r'struct (\w+Block) \{(.*?)\n\};', hpp, re.S):
        off, members = 0, {}
        for m, dims in re.findall(r'float (\w+)((?:\[[^\]]+\])+);', body):
            n = 1
            for d in re.findall(r'\[([^\]]+)\]', dims):
                n *= eval(d, {}, consts)
            members[m] = off
            off += 4 * n
        out[name] = (members, off)
    return out


def spirv_blocks(tools, repo):
    res = {}
    spec = {}
    with tempfile.TemporaryDirectory() as td:
        for stage in ('ff.vert', 'ff.frag'):
            spv = os.path.join(td, stage + '.spv')
            subprocess.run([os.path.join(tools, 'glslc'), '--target-env=vulkan1.1', '-O0',
                            os.path.join(repo, 'src/shaders', stage), '-o', spv], check=True)
            dis = subprocess.run([os.path.join(tools, 'spirv-dis'), spv], check=True, capture_output=True,
                                 text=True).stdout
            names = dict(re.findall(r'OpName (%\w+) "(\w+)"', dis))
            mnames = {(i, int(k)): v for i, k, v in re.findall(r'OpMemberName (%\w+) (\d+) "(\w+)"', dis)}
            for i, k, o in re.findall(r'OpMemberDecorate (%\w+) (\d+) Offset (\d+)', dis):
                blk = names.get(i)
                if blk in ('Push', 'Xform', 'Env'):
                    res.setdefault(blk, {})[mnames[(i, int(k))]] = int(o)
            for i, sid in re.findall(r'OpDecorate (%\w+) SpecId (\d+)', dis):
                spec[names[i]] = int(sid)
    return res, spec


def main(repo, tools, libdir):
    hpp = open(os.path.join(repo, 'src/gl/ff.hpp')).read()
    glsl = open(os.path.join(repo, 'src/shaders/ff_common.glsl')).read()
    ffcpp = open(os.path.join(repo, 'src/gl/ff.cpp')).read()
    vkh = open(os.path.join(repo, 'third_party/vulkan/include/vulkan/vulkan_core.h')).read()

    # 1. blocks
    cpp = cpp_blocks(hpp)
    spv, spec = spirv_blocks(tools, repo)
    pairs = {'PushBlock': 'Push', 'XformBlock': 'Xform', 'EnvBlock': 'Env'}
    n_members = 0
    for c, g in pairs.items():
        members, size = cpp[c]
        if set(members) != set(spv.get(g, {})):
            fail(f'{c} members {sorted(members)} != GLSL {g} {sorted(spv.get(g, {}))}')
            continue
        for m, off in members.items():
            n_members += 1
            if spv[g][m] != off:
                fail(f'{c}.{m}: C++ offset {off}, std140 {spv[g][m]}')
        asserted = re.search(r'static_assert\(sizeof\(%s\) == (\d+)\);' % c, hpp)
        if not asserted or int(asserted.group(1)) != size:
            fail(f'{c}: size {size} not asserted in ff.hpp')
    print(f'blocks: {n_members} members compared')

    # 2. specialization constants
    want_ids = {'VS': 0, 'TEX': 1, 'FS': 2, 'ENV0': 3, 'ENV1': 4, 'ENV2': 5, 'ENV3': 6}
    if spec != want_ids:
        fail(f'SpecIds {spec} != {want_ids}')
    if not re.search(r'std::uint32_t vs, tex, fs, env\[kUnits\];', hpp):
        fail('PipelineKey does not start with vs, tex, fs, env[kUnits]')
    defines = dict(re.findall(r'#define (k(?:Vs|Tex|Fs)\w+) (\d+)', glsl))
    shifts = dict(re.findall(r'(k(?:Vs|Tex|Fs)\w+) = 1u << (\d+)', hpp))
    shifts.update({k[:-5]: v for k, v in re.findall(r'(k(?:Vs|Tex|Fs)\w+Shift) = (\d+)', hpp)})
    for name, bit in defines.items():
        if shifts.get(name) != bit:
            fail(f'{name}: GLSL bit {bit}, ff.hpp {shifts.get(name)}')
    print(f'specialization: {len(defines)} bit positions compared, SpecIds {sorted(spec.values())}')

    # 3. enum orderings
    lw = {}
    for j in sorted(glob.glob(libdir + '/*.jar')):
        with zipfile.ZipFile(j) as z:
            for n in z.namelist():
                if re.fullmatch(r'org/lwjgl/opengl/GL11C?\.class', n):
                    for (fn, fd), (acc, cv) in parse_class(z.read(n)).fields.items():
                        if fd == 'I' and cv and cv[0] == 'I':
                            lw[fn] = cv[1]

    def vk_enum(enum):
        body = re.search(r'typedef enum %s \{(.*?)\}' % enum, vkh, re.S).group(1)
        return {k: int(v, 0) for k, v in re.findall(r'(VK_\w+) = (-?\w+),', body) if re.fullmatch(r'-?(0x)?[0-9a-fA-F]+', v)}

    cmp_names = ['NEVER', 'LESS', 'EQUAL', 'LEQUAL', 'GREATER', 'NOTEQUAL', 'GEQUAL', 'ALWAYS']
    vk_cmp = ['NEVER', 'LESS', 'EQUAL', 'LESS_OR_EQUAL', 'GREATER', 'NOT_EQUAL', 'GREATER_OR_EQUAL', 'ALWAYS']
    vkc = vk_enum('VkCompareOp')
    for i, (g, v) in enumerate(zip(cmp_names, vk_cmp)):
        if lw.get('GL_' + g) != 0x200 + i:
            fail(f'GL_{g} = {lw.get("GL_" + g)}, expected 0x{0x200 + i:X}')
        if vkc.get('VK_COMPARE_OP_' + v) != i:
            fail(f'VK_COMPARE_OP_{v} = {vkc.get("VK_COMPARE_OP_" + v)}, expected {i}')
    gl_logic = ['CLEAR', 'AND', 'AND_REVERSE', 'COPY', 'AND_INVERTED', 'NOOP', 'XOR', 'OR', 'NOR', 'EQUIV',
                'INVERT', 'OR_REVERSE', 'COPY_INVERTED', 'OR_INVERTED', 'NAND', 'SET']
    rename = {'NOOP': 'NO_OP', 'EQUIV': 'EQUIVALENT'}
    ops = re.findall(r'VK_LOGIC_OP_(\w+)', re.search(r'constexpr VkLogicOp kOps\[16\] = \{(.*?)\};', ffcpp, re.S).group(1))
    vkl = vk_enum('VkLogicOp')
    for i, g in enumerate(gl_logic):
        if lw.get('GL_' + g) != 0x1500 + i:
            fail(f'GL_{g} = {lw.get("GL_" + g)}, expected 0x{0x1500 + i:X}')
        if ops[i] != rename.get(g, g):
            fail(f'kOps[{i}] = VK_LOGIC_OP_{ops[i]} for GL_{g}')
        if 'VK_LOGIC_OP_' + ops[i] not in vkl:
            fail(f'VK_LOGIC_OP_{ops[i]} not in vulkan_core.h')
    widths = {'VkBlendFactor': 31, 'VkBlendOp': 7, 'VkPrimitiveTopology': 7, 'VkLogicOp': 15, 'VkCompareOp': 7,
              'VkCullModeFlagBits': 3}
    for enum, mx in widths.items():
        vals = vk_enum(enum)
        used = {k: v for k, v in vals.items() if k in ffcpp and not k.endswith('_MAX_ENUM')}
        over = {k: v for k, v in used.items() if v > mx}
        if over:
            fail(f'{enum} values {over} exceed the key field ({mx})')
    print(f'enum orderings: 8 compare ops, 16 logic ops, {len(widths)} key field widths')
    print(f'{"OK" if not bad else "FAILED"} ({bad} problems)')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
