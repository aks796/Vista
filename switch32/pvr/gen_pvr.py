#!/usr/bin/env python3
"""Makes Vista's answer to PVR_PSP2, the PowerVR GPU driver some Vita ports
carry (GrapheneCt's port of Imagination's SGX DDK: libgpu_es4_ext, libIMGEGL,
libGLESv1_CM, libGLESv2). That driver drives the Vita's GPU itself, which the
emulator does not have, so its modules are not loaded and their functions are
answered by Vista: EGL in vita3k/modules/PvrPsp2/PvrEgl.cpp (by hand), OpenGL
ES 1.1 and 2.0 here, each function a call into Mesa's own (the same name: its
dispatch follows the context the game made current).

    gen_pvr.py <dir with PVR_PSP2's lib/vitasdk_out/*.yml> <Mesa include dir>

The .yml files (function names and NIDs) are PVR_PSP2's
(https://github.com/GrapheneCt/PVR_PSP2, lib/vitasdk_out); the prototypes are
Mesa's GLES/gl.h, GLES/glext.h, GLES2/gl2.h and GLES2/gl2ext.h. Writes
vita3k/modules/PvrPsp2/PvrGles.cpp and PvrStubs.cpp (GL_SPECIAL's functions are
in PvrGlSpecial.cpp, by hand), and the block between the
PVR_PSP2 markers of vita3k/nids/include/nids/nids.inc."""

import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
OUT_DIR = os.path.join(ROOT, "vita3k", "modules", "PvrPsp2")
NIDS_INC = os.path.join(ROOT, "vita3k", "nids", "include", "nids", "nids.inc")
BEGIN = "// PVR_PSP2 begin (switch32/pvr/gen_pvr.py)"
END = "// PVR_PSP2 end"

# Answered by hand in PvrEgl.cpp.
HANDWRITTEN = {"PVRSRVInitializeAppHint", "PVRSRVCreateVirtualAppHint"}
# GL functions answered by hand in PvrGlSpecial.cpp: PVRTC textures decoded,
# IMG's multisampled targets made plain, what Mesa does not have logged.
GL_SPECIAL = {
    "glCompressedTexImage2D", "glCompressedTexSubImage2D", "glFramebufferTexture2DMultisampleIMG",
    "glRenderbufferStorageMultisampleIMG", "glShaderBinary", "glCurrentPaletteMatrixOES",
    "glLoadPaletteFromModelViewMatrixOES", "glMatrixIndexPointerOES", "glWeightPointerOES",
}

# GL types: the C types both sides use (the guest's ABI is the host's: 32-bit
# ARM, hard float). GLintptr and GLsizeiptr are 32 bits in the guest.
GL_TYPES = {
    "GLenum": "unsigned int", "GLboolean": "unsigned char", "GLbitfield": "unsigned int",
    "GLbyte": "signed char", "GLshort": "short", "GLint": "int", "GLsizei": "int",
    "GLubyte": "unsigned char", "GLushort": "unsigned short", "GLuint": "unsigned int",
    "GLfloat": "float", "GLclampf": "float", "GLfixed": "int", "GLclampx": "int",
    "GLchar": "char", "GLvoid": "void", "void": "void", "GLeglImageOES": "void *",
    "GLintptr": "intptr_t", "GLsizeiptr": "intptr_t", "GLhalf": "unsigned short",
}


def read_yml(path):
    """{library: {function: nid}} from a vitasdk .yml (its simple layout)."""
    libs, lib, in_functions = {}, None, False
    for line in open(path, encoding="utf-8"):
        m = re.match(r"^ {6}(\w+):\s*$", line)
        if m:
            lib, in_functions = m.group(1), False
            libs.setdefault(lib, {})
            continue
        if re.match(r"^ {8}functions:\s*$", line):
            in_functions = True
            continue
        if re.match(r"^ {8}\w+:", line):
            in_functions = False
            continue
        m = re.match(r"^ {10}(\w+):\s*(0x[0-9A-Fa-f]+)\s*$", line)
        if m and lib and in_functions:
            libs[lib][m.group(1)] = int(m.group(2), 16)
    return libs


def read_prototypes(include):
    protos = {}
    for name in ("GLES/gl.h", "GLES/glext.h", "GLES2/gl2.h", "GLES2/gl2ext.h"):
        text = open(os.path.join(include, name), encoding="utf-8").read()
        for m in re.finditer(r"GL_API(?:CALL)?\s+([^;]*?)\s*GL_APIENTRY\s+(gl\w+)\s*\(([^)]*)\)\s*;", text):
            protos.setdefault(m.group(2), (m.group(1).strip(), m.group(3).strip()))
    return protos


def map_type(text):
    """A parameter's or return's type in C types; None if it cannot be bridged."""
    text = re.sub(r"\s+", " ", text.strip())
    if re.search(r"\bGLDEBUGPROC\w*\b|\bGLsync\b|\bGLint64\b|\bGLuint64\b", text):
        return None
    out = re.sub(r"\b(GL\w+|void)\b", lambda m: GL_TYPES.get(m.group(1), "?" + m.group(1)), text)
    if "?" in out:
        return None
    return out.replace(" *", " *").strip()


def split_param(param):
    param = param.strip()
    m = re.match(r"^(.*?)(\w+)\s*((?:\[\d*\])*)$", param)
    if not m:
        return None, None
    base, name, arrays = m.group(1), m.group(2), m.group(3)
    if arrays:
        base += " *" * arrays.count("[")
    return base, name


def wrapper(name, ret, params):
    """The EXPORT for one GL function, or None when it cannot be bridged."""
    ret_c = map_type(ret)
    if ret_c is None:
        return None
    args = []
    if params and params != "void":
        for p in params.split(","):
            base, pname = split_param(p)
            if base is None:
                return None
            ctype = map_type(base)
            if ctype is None:
                return None
            args.append((ctype, pname))
    # The guest's side: what the bridge reads (intptr_t is 32 bits there).
    export_args = ", ".join(("int32_t" if t == "intptr_t" else t) + " " + n for t, n in args)
    host_types = ", ".join(t for t, _ in args)
    call = ", ".join((f"static_cast<intptr_t>({n})" if t == "intptr_t" else n) for t, n in args)
    pointer_ret = "*" in ret_c
    if ret_c == "void":
        export_ret, body = "void", f"fn({call});"
        missing = "return pvr_gl_missing(export_name);"
    elif pointer_ret:
        const = "const " if ret_c.startswith("const") else ""
        export_ret = f"Ptr<{const}void>"
        body = f"return Ptr<{const}void>(static_cast<Address>(reinterpret_cast<uintptr_t>(fn({call}))));"
        missing = f"pvr_gl_missing(export_name);\n        return Ptr<{const}void>();"
    else:
        export_ret = "int32_t" if ret_c in ("int",) else "uint32_t"
        body = f"return static_cast<{export_ret}>(fn({call}));"
        fallback = "-1" if name in ("glGetAttribLocation", "glGetUniformLocation") else "0"
        missing = f"pvr_gl_missing(export_name);\n        return {fallback};"
    sig = f"EXPORT({export_ret}, {name}{', ' + export_args if export_args else ''})"
    return (f"{sig} {{\n"
            f"    using Fn = {ret_c} (*)({host_types});\n"
            f"    static const Fn fn = reinterpret_cast<Fn>(pvr_gl_proc(\"{name}\"));\n"
            f"    if (!fn) {{\n        {missing}\n    }}\n"
            f"    {body}\n}}\n")


HEADER = """// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// Made by switch32/pvr/gen_pvr.py: do not edit. Function names and NIDs from
// PVR_PSP2 (GrapheneCt, https://github.com/GrapheneCt/PVR_PSP2).
"""


def main():
    yml_dir, include = sys.argv[1], sys.argv[2]
    tables = {}
    for f in ("GLESv1_CM.yml", "GLESv2.yml", "IMGEGL.yml", "gpu_es4_ext.yml"):
        tables.update(read_yml(os.path.join(yml_dir, f)))
    gl = {}
    for lib in ("libGLESv1_CM", "libGLESv2"):
        for name, nid in tables[lib].items():
            if name in gl and gl[name] != nid:
                sys.exit(f"{name}: NID {gl[name]:#x} in one GLES library, {nid:#x} in the other")
            gl[name] = nid
    protos = read_prototypes(include)

    existing = open(NIDS_INC, encoding="utf-8").read()
    if BEGIN in existing:
        existing = existing[:existing.index(BEGIN)] + existing[existing.index(END) + len(END) + 1:]
    old_names = set(re.findall(r"NID\((\w+),", existing))
    old_nids = set(int(x, 16) for x in re.findall(r"NID\(\w+, (0x[0-9A-Fa-f]+)\)", existing))

    gles, stubs, unbridged = [], [], []
    for name in sorted(gl):
        if name in GL_SPECIAL:
            continue
        code = wrapper(name, *protos[name]) if name in protos else None
        if code:
            gles.append(code)
        else:
            unbridged.append(name)
    egl = tables["libIMGEGL"]
    ext = tables["libgpu_es4_ext"]
    for name in sorted(set(egl) | set(ext)):
        if name.startswith("KEGL") or (name in ext and name not in HANDWRITTEN):
            stubs.append(name)
    for name in unbridged:
        stubs.append(name)

    entries = [(n, gl[n]) for n in sorted(gl)] + [(n, egl[n]) for n in sorted(egl)] + [(n, ext[n]) for n in sorted(ext)]
    for name, nid in entries:
        if name in old_names or nid in old_nids:
            sys.exit(f"{name} ({nid:#010x}) is already in nids.inc")

    with open(os.path.join(OUT_DIR, "PvrGles.cpp"), "w", encoding="utf-8") as f:
        f.write(HEADER)
        f.write("// OpenGL ES 1.1 and 2.0 (libGLESv1_CM, libGLESv2): Mesa's own functions.\n\n")
        f.write("#include \"PvrPsp2.h\"\n\n#include <cstdint>\n\n")
        f.write("\n".join(gles))
    with open(os.path.join(OUT_DIR, "PvrStubs.cpp"), "w", encoding="utf-8") as f:
        f.write(HEADER)
        f.write("// What a game should not need: the driver's internals (libgpu_es4_ext, KEGL)\n"
                "// and GL functions Mesa does not have. Logged when called.\n\n")
        f.write("#include <module/module.h>\n\n")
        for name in stubs:
            f.write(f"EXPORT(int, {name}) {{\n    return UNIMPLEMENTED();\n}}\n\n")

    with open(os.path.join(OUT_DIR, "PvrProcs.inc"), "w", encoding="utf-8") as f:
        f.write("// Made by switch32/pvr/gen_pvr.py: the functions eglGetProcAddress can give.\n")
        for name in sorted(gl):
            f.write(f"PVR_PROC({name}, {gl[name]:#010X})\n")
        for name in sorted(egl):
            if name.startswith("egl"):
                f.write(f"PVR_PROC({name}, {egl[name]:#010X})\n")

    block = [BEGIN,
             "// PowerVR driver ports (PVR_PSP2): answered with Mesa's OpenGL ES and EGL",
             "// (vita3k/modules/PvrPsp2). libGLESv1_CM and libGLESv2 share their NIDs.",
             '// Module "libGLESv2"', '// Library "libGLESv2"']
    block += [f"NID({n}, {nid:#010X})" for n, nid in sorted(gl.items())]
    block += ['// Module "libIMGEGL"', '// Library "libIMGEGL"']
    block += [f"NID({n}, {nid:#010X})" for n, nid in sorted(egl.items())]
    block += ['// Module "libgpu_es4_ext"', '// Library "libgpu_es4_ext"']
    block += [f"NID({n}, {nid:#010X})" for n, nid in sorted(ext.items())]
    block.append(END)
    marker = '// Module "SceGxm"\n'
    assert marker in existing
    existing = existing.replace(marker, "\n".join(block) + "\n" + marker, 1)
    with open(NIDS_INC, "w", encoding="utf-8") as f:
        f.write(existing)
    print(f"GL {len(gl)} ({len(gles)} bridged, {len(unbridged)} stubs: {', '.join(unbridged)})")
    print(f"EGL {len(egl)}, driver {len(ext)}, stubs {len(stubs)}")


if __name__ == "__main__":
    main()
