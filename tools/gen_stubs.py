#!/usr/bin/env python3
"""Generate arm32 guest stub libraries whose functions trap into the host.

Every exported function is two ARM-mode instructions:
    svc #(0x5A0000 | index)
    bx  lr
The svc immediate identifies the host call; arguments stay in r0-r3 and on the guest
stack exactly as the caller placed them (AAPCS softfp), so the host handler can read
them. Indices 0xFB00-0xFCFF are reserved for the JNI bridge
(core/include/zb/jni_protocol.h), 0xFE00-0xFEFF for the library runtime
(core/include/zb/library_protocol.h) and 0xFFFF for returning from host->guest calls, so
generated indices must stay below 0xFB00.

Outputs (committed):
  guest/stubs/gen/<lib>.S        one assembly file per stub library
  core/src/gen/hostcalls.inc     {index, "lib", "name"} rows for the host dispatcher
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NDK = os.environ.get("NDK", os.path.expanduser("~/android-ndk-r29"))
NDK_HOST = os.environ.get("NDK_HOST", "linux-arm64")
INCLUDE = os.path.join(NDK, "toolchains", "llvm", "prebuilt", NDK_HOST, "sysroot", "usr", "include")

HOST_CALL_BASE = 0x5A0000
HOST_RETURN_INDEX = 0xFFFF
# ZB_JNI_SLOT_STUB_FIRST in core/include/zb/jni_protocol.h: the first index above the stubs.
RESERVED_HOST_CALL_FIRST = 0xFB00


def gles2_names():
    text = open(os.path.join(INCLUDE, "GLES2", "gl2.h")).read()
    return sorted(set(re.findall(r"GL_APICALL\s+[^;]*?GL_APIENTRY\s+(gl\w+)\s*\(", text)))


def gles3_names():
    """The GLES 3.0 entry points that GLES 2.0 does not already export.

    Android's real libGLESv2.so exports both, so these go into the same guest stub library.
    They are registered as a second libGLESv2 entry at the end of LIBRARIES, which appends to
    that library's assembly file without renumbering any established host-call index.
    """
    text = open(os.path.join(INCLUDE, "GLES3", "gl3.h")).read()
    names = set(re.findall(r"GL_APICALL\s+[^;]*?GL_APIENTRY\s+(gl\w+)\s*\(", text))
    return sorted(names - set(gles2_names()))


# Curated GLES extension entry points, the ones guests resolve through eglGetProcAddress and
# then call without checking the result for NULL. gen_gles.py takes the signatures from
# gl.xml and checks every name below against that extension's <require> block, so this list
# holds names only, never prototypes.
#
# APPEND ONLY, at the end: adding an extension is one line here, and appending keeps every
# established host-call index where it is.
GLES_EXTENSIONS = [
    ("GL_EXT_multisampled_render_to_texture",
     ["glRenderbufferStorageMultisampleEXT", "glFramebufferTexture2DMultisampleEXT"]),
    ("GL_EXT_discard_framebuffer", ["glDiscardFramebufferEXT"]),
    ("GL_OES_vertex_array_object",
     ["glBindVertexArrayOES", "glDeleteVertexArraysOES", "glGenVertexArraysOES",
      "glIsVertexArrayOES"]),
    ("GL_OES_mapbuffer", ["glMapBufferOES", "glUnmapBufferOES", "glGetBufferPointervOES"]),
    ("GL_EXT_texture_storage", ["glTexStorage2DEXT", "glTexStorage3DEXT"]),
]


def gles_ext_names():
    """Every name in GLES_EXTENSIONS, in declaration order."""
    names = [name for _, extension_names in GLES_EXTENSIONS for name in extension_names]
    if len(names) != len(set(names)):
        sys.exit("GLES_EXTENSIONS lists a name twice")
    return names


# GLES 3.1 program-interface queries, curated rather than the whole 3.1 core surface.
#
# libunity.so (Unity 5.3.6f1) resolves its GL entry points with dlsym against the guest
# libGLESv2 and stores them in a fixed 80-slot table; a slot the library does not export stays
# NULL and the engine calls it without a check. On a device whose driver reports ES 3.2 the
# engine also marks itself compute-capable, and WitchSpring 2 then reaches
#   glGetProgramInterfaceiv(program, GL_ATOMIC_COUNTER_BUFFER, GL_ACTIVE_RESOURCES, &count)
# at slot 64 (libunity.so+0x4b0a48 is the `blx r7` with r7 = 0). The real driver can answer
# that query - it is the ES 3.1 API, not an emulation - and the count it returns is then used
# as a loop bound, so a program with no atomic counter buffers ends the branch immediately.
# The other two are the rest of that branch: they are only called for a nonzero count, and
# exporting them keeps a shader that does use atomic counters from hitting a NULL slot.
#
# Appended as a new libGLESv2 entry at the END of LIBRARIES: every established host-call index
# keeps its value and these get the next free block.
GLES31_NAMES = [
    "glGetProgramInterfaceiv",
    "glGetProgramResourceName",
    "glGetProgramResourceiv",
]


def gles31_names():
    """The curated GLES 3.1 names, checked against the NDK's GLES3/gl31.h."""
    text = open(os.path.join(INCLUDE, "GLES3", "gl31.h")).read()
    declared = set(re.findall(r"GL_APICALL\s+[^;]*?GL_APIENTRY\s+(gl\w+)\s*\(", text))
    missing = [name for name in GLES31_NAMES if name not in declared]
    if missing:
        sys.exit("GLES31_NAMES not declared by GLES3/gl31.h: " + ", ".join(missing))
    already = set(gles2_names()) | set(gles3_names()) | set(gles_ext_names())
    repeated = [name for name in GLES31_NAMES if name in already]
    if repeated:
        sys.exit("GLES31_NAMES already exported by an earlier group: " + ", ".join(repeated))
    return list(GLES31_NAMES)


# GLES 1.x extension entry points, taken from the NDK's GLES/glext.h rather than from what one
# game happens to import: Android links guests with BIND_NOW, so one unresolved name stops the
# whole library from loading (Punch Quest and Topsoil both died on the framebuffer-object (OES)
# family before it was here).
#
# They are exported by libGLESv2, not by libGLESv1_CM, for one reason: many of them change state
# the guest-side cache in guest/stubs/libGLESv2_cache.c tracks. A stub in libGLESv1_CM would
# bypass that cache, which can then skip a later core call and leave the driver in the wrong
# state. libGLESv2 is also the library every one of these guests already lists in DT_NEEDED.
#
# The residue is deliberate: a guest that links only libGLESv1_CM (a pure ES1 title) still does
# not resolve the names below. tools/check_platform_exports.py reports that gap instead of
# hiding it.
def gles1_extension_names():
    text = open(os.path.join(INCLUDE, "GLES", "glext.h")).read()
    names = set(re.findall(r"^GL_API\w*\s+\w[\w \*]*\bGL_APIENTRY\s+(gl\w+)\s*\(", text, re.M))
    already = set(gles2_names()) | set(gles3_names()) | set(gles_ext_names()) | set(
        gles2_compat_names())
    return sorted(names - already)


# Extensions whose ES1 spelling is the same operation as an ES2 core entry point. The thunk
# below reuses the core host-call index, so the driver sees exactly the call the core name makes.
#
# Only names with identical enums and signatures belong here. The cache wrappers in
# guest/stubs/libGLESv2_cache.c take precedence: a name that is a CACHED_GLES_WRAPPERS entry is
# also written by hand there (glBindFramebufferOES and friends), because the cache has to see it.
GLES1_OES_ALIASES = {
    # GL_OES_framebuffer_object
    "glBindFramebufferOES": "glBindFramebuffer",
    "glCheckFramebufferStatusOES": "glCheckFramebufferStatus",
    "glDeleteFramebuffersOES": "glDeleteFramebuffers",
    "glFramebufferRenderbufferOES": "glFramebufferRenderbuffer",
    "glFramebufferTexture2DOES": "glFramebufferTexture2D",
    "glGenFramebuffersOES": "glGenFramebuffers",
    "glGenerateMipmapOES": "glGenerateMipmap",
    "glGetFramebufferAttachmentParameterivOES": "glGetFramebufferAttachmentParameteriv",
    "glIsFramebufferOES": "glIsFramebuffer",
    "glBindRenderbufferOES": "glBindRenderbuffer",
    "glDeleteRenderbuffersOES": "glDeleteRenderbuffers",
    "glGenRenderbuffersOES": "glGenRenderbuffers",
    "glGetRenderbufferParameterivOES": "glGetRenderbufferParameteriv",
    "glIsRenderbufferOES": "glIsRenderbuffer",
    "glRenderbufferStorageOES": "glRenderbufferStorage",
    # Separate blend state, the same three functions GLES 2 has in core.
    "glBlendEquationOES": "glBlendEquation",
    "glBlendEquationSeparateOES": "glBlendEquationSeparate",
    "glBlendFuncSeparateOES": "glBlendFuncSeparate",
}


def android_asset_names():
    names = set()
    decl = re.compile(r"^[A-Za-z_][\w \*]*\b(AAsset\w*)\(")
    for header in ("asset_manager.h", "asset_manager_jni.h"):
        for line in open(os.path.join(INCLUDE, "android", header)):
            m = decl.match(line)
            if m:
                names.add(m.group(1))
    return sorted(names)


# Appended after the AAsset* names so the hand-written indices in
# core/include/zb/asset_hostcalls.h (145-157) keep pointing at the same functions.
ANATIVE_WINDOW = [
    "ANativeWindow_acquire",
    "ANativeWindow_fromSurface",
    "ANativeWindow_getFormat",
    "ANativeWindow_getHeight",
    "ANativeWindow_getWidth",
    "ANativeWindow_release",
    "ANativeWindow_setBuffersGeometry",
    "ANativeWindow_toSurface",
]


def android_names():
    return android_asset_names() + ANATIVE_WINDOW


def egl_names():
    text = open(os.path.join(INCLUDE, "EGL", "egl.h")).read()
    return sorted(set(re.findall(r"EGLAPI\s+[^;]*?EGLAPIENTRY\s+(egl\w+)\s*\(", text)))


def android_compat_names():
    return [
        "ANativeWindow_lock",
        "ANativeWindow_unlockAndPost",
    ]


def egl_compat_names():
    return [
        "eglCreateImageKHR",
        "eglDestroyImageKHR",
    ]


def gles2_compat_names():
    return ["glEGLImageTargetTexture2DOES"]


def jnigraphics_names():
    return [
        "AndroidBitmap_getInfo",
        "AndroidBitmap_lockPixels",
        "AndroidBitmap_unlockPixels",
    ]


def looper_compat_names():
    return [
        "ALooper_acquire",
        "ALooper_addFd",
        "ALooper_forThread",
        "ALooper_pollOnce",
        "ALooper_prepare",
        "ALooper_release",
        "ALooper_removeFd",
        "ALooper_wake",
    ]


def sensor_names():
    """Every ASensor* entry point of the NDK header, in name order.

    A guest that imports one missing name does not load at all, so the list comes from the header
    rather than from what one game happens to call: Unity stops on
    ASensorEventQueue_disableSensor, and the next guest would stop on a different one.
    """
    names = set()
    decl = re.compile(r"^[A-Za-z_][\w \*]*\b(ASensor\w*)\(")
    for line in open(os.path.join(INCLUDE, "android", "sensor.h")):
        m = decl.match(line)
        if m:
            names.add(m.group(1))
    return sorted(names)


def input_names():
    """Every AInputQueue/AInputEvent/AKeyEvent/AMotionEvent entry point of the NDK header.

    From the header, not from what one game imports: a guest library with one unresolved name
    does not load at all, and the NativeActivity guests differ in which accessors they use.
    """
    names = set()
    text = open(os.path.join(INCLUDE, "android", "input.h")).read()
    for match in re.finditer(
            r"^[A-Za-z_][A-Za-z0-9_ \*]*?\b((?:AInputQueue|AInputEvent|AKeyEvent|AMotionEvent)\w*)\s*\(",
            text, re.M):
        names.add(match.group(1))
    return sorted(names)


def opensl_names():
    """libOpenSLES: slCreateEngine plus one thunk per interface vtable slot.

    OpenSL has no flat C API for the objects: every method is reached through a
    vtable the implementation fills in. A generated stub cannot reproduce that
    either - the addresses in it belong to the loaded library - so the guest
    library defines ONE vtable (guest/stubs/opensl.S) whose slot N is the thunk
    below. The host already knows what it created, so the pair (object kind, slot)
    is enough to dispatch: slot 0 is Realize on an SLObjectItf, SetPlayState on an
    SLPlayItf, Enqueue on a buffer queue, and so on. Fifteen slots cover the
    widest interface (SLEngineItf_).
    """
    return ["slCreateEngine"] + ["zb_sl_slot_%d" % slot for slot in range(15)]


# A stub whose guest must also hand the host a pointer to guest data. The address
# goes in r12, which AAPCS32 lets a callee clobber, so r0-r3 and the stack still
# arrive exactly as the caller placed them. slCreateEngine passes the address of
# the one guest vtable: the host needs it to build the { vtable, handle } structs
# it hands back for every object and interface.
GUEST_DATA_ARGUMENTS = {
    "slCreateEngine": "zb_sl_vtables",
}


def is_hidden_stub(name):
    """Thunks only this library references, so they must not become preemptible.

    The OpenSL vtable holds their addresses. A shared library may not take the
    absolute address of a preemptible symbol (the linker rejects R_ARM_ABS32
    against one), and nothing outside libOpenSLES.so calls a slot thunk.
    """
    return name.startswith("zb_sl_slot_")


# GLES entry points wrapped by guest/stubs/libGLESv2_cache.c inside libGLESv2.so.
# Their raw SVC thunks are emitted as `.hidden __zb_svc_<name>` while keeping the same
# host-call index and public symbol name in hostcalls.inc.
CACHED_GLES_WRAPPERS = frozenset({
    "glActiveTexture",
    "glBindBuffer",
    "glBindBufferBase",
    "glBindBufferRange",
    "glBindFramebuffer",
    "glBindTexture",
    "glUseProgram",
    "glBindVertexArray",
    "glBindVertexArrayOES",
    "glDeleteBuffers",
    "glDeleteFramebuffers",
    # GLES 1 spellings of cached state changes: guest/stubs/libGLESv2_cache.c writes these by
    # hand so the ES1 name cannot bypass the cache (see GLES1_OES_ALIASES).
    "glBindFramebufferOES",
    "glDeleteFramebuffersOES",
    "glBlendEquationOES",
    "glBlendEquationSeparateOES",
    "glBlendFuncSeparateOES",
    "glDeleteTextures",
    "glDeleteProgram",
    "glDeleteVertexArrays",
    "glDeleteVertexArraysOES",
    "glEnable",
    "glDisable",
    "glEnableVertexAttribArray",
    "glDisableVertexAttribArray",
    "glPixelStorei",
    "glDepthMask",
    "glDepthFunc",
    "glClearDepthf",
    "glStencilMask",
    "glStencilMaskSeparate",
    "glStencilFunc",
    "glStencilFuncSeparate",
    "glStencilOp",
    "glStencilOpSeparate",
    "glCullFace",
    "glFrontFace",
    "glBlendFunc",
    "glBlendFuncSeparate",
    "glBlendEquation",
    "glBlendEquationSeparate",
    "glColorMask",
    "glViewport",
    "glScissor",
    "glDepthRangef",
    "glClearColor",
    "glVertexAttribPointer",
    "glVertexAttribIPointer",
    "glUniform1i",
    "glUniform2i",
    "glUniform3i",
    "glUniform4i",
    "glUniform1iv",
    "glUniform1f",
    "glUniform2f",
    "glUniform3f",
    "glUniform4f",
    "glUniform1fv",
    "glUniform2fv",
    "glUniform3fv",
    "glUniform4fv",
    "glUniformMatrix2fv",
    "glUniformMatrix3fv",
    "glUniformMatrix4fv",
    "glDrawElements",
    "glDrawArrays",
    "glDrawArraysInstanced",
    "glDrawElementsInstanced",
    "glVertexAttribDivisor",
    "glClear",
    "glPolygonOffset",
    "glBlendColor",
    "glLineWidth",
    "glVertexAttrib4fv",
    "glInvalidateFramebuffer",
    "glBindSampler",
    "glBufferSubData",
    "glClearStencil",
    "glTexParameteri",
    "glTexParameterf",
})

# GLES 1.1 entry points wrapped by guest/stubs/libGLESv1_CM_cache.c inside libGLESv1_CM.so.
CACHED_GLES1_WRAPPERS = frozenset({
    "glPushMatrix",
    "glPopMatrix",
    "glLoadIdentity",
    "glMatrixMode",
    "glMultMatrixf",
    "glLoadMatrixf",
    "glTranslatef",
    "glScalef",
    "glRotatef",
    "glEnableClientState",
    "glDisableClientState",
    "glColor4f",
    "glColor4ub",
    "glClientActiveTexture",
    "glVertexPointer",
    "glColorPointer",
    "glTexCoordPointer",
    "glNormalPointer",
    "glBindTexture",
    "glEnable",
    "glDisable",
    "glClear",
})


def gles1_names():
    """Every GLES 1.1 entry point of the NDK header.

    Unity 4.5 links libGLESv1_CM.so even when it renders through GLES 2, and a library that is
    not there stops the whole guest from loading. The stubs exist so the load succeeds; a guest
    that really calls one lands in the report as an unimplemented host call, by name.
    """
    text = open(os.path.join(INCLUDE, "GLES", "gl.h")).read()
    return sorted(set(re.findall(r"^GL_API\w*\s+\w[\w \*]*\bGL_APIENTRY\s+(gl\w+)\s*\(", text, re.M)))


def looper_pollall_names():
    """ALooper_pollAll, appended late because it turned up in a real guest after the rest.

    Removed from the NDK headers long ago but still imported by Unity 4.5's libmain.so, and one
    unresolved import stops the whole library from loading.
    """
    return ["ALooper_pollAll"]


def configuration_names():
    """Every AConfiguration_* entry point of the NDK header."""
    names = set()
    text = open(os.path.join(INCLUDE, "android", "configuration.h")).read()
    for match in re.finditer(r"^[A-Za-z_][A-Za-z0-9_ \*]*?\b(AConfiguration\w*)\s*\(", text, re.M):
        names.add(match.group(1))
    return sorted(names)


def unsupported_entry_names():
    """The stub eglGetProcAddress hands out for a GL or EGL name this bridge does not implement.

    An engine that resolves every entry point once and calls through the table without a null
    check jumps to address zero when the answer is null: Unity 4.5 stored the pointer and died
    much later, after mono turned the illegal instruction into an exception. A stub that does
    nothing and answers zero is what a driver without that extension behaves like, and the calls
    stay visible in the report (`unsupported-entry-calls`).
    """
    return ["zb_unsupported_entry_point"]


LIBRARIES = [
    ("libGLESv2", gles2_names),
    ("libandroid", android_names),
    ("libEGL", egl_names),
    # Compatibility exports are append-only. Repeating an existing library appends symbols to
    # its assembly file without shifting any established host-call index.
    ("libandroid", android_compat_names),
    ("libEGL", egl_compat_names),
    ("libGLESv2", gles2_compat_names),
    ("libjnigraphics", jnigraphics_names),
    ("libandroid", looper_compat_names),
    # GLES 3.0. Appended last on purpose: the GLES 2.0 indices (0-141), the AAsset* ones
    # (142-159), ANativeWindow_* (160-167) and EGL (168-211) are hand-referenced elsewhere
    # (core/include/zb/asset_hostcalls.h, window_hostcalls.h, egl_hostcalls.h) and must not move.
    ("libGLESv2", gles3_names),
    # GLES extension entry points, after GLES 3.0 for the same reason.
    ("libGLESv2", gles_ext_names),
    # Sensors, appended last (core/include/zb/sensor_hostcalls.h holds the indices by hand).
    ("libandroid", sensor_names),
    # Input: NativeActivity guests (phase 7b). Indices in core/include/zb/input_hostcalls.h,
    # which tools/gen_input.py generates from this order.
    ("libandroid", input_names),
    # Configuration, after input for the same append-only reason.
    ("libandroid", configuration_names),
    # ALooper_pollAll, last: Unity 4.5 imports it and nothing else here does.
    ("libandroid", looper_pollall_names),
    # GLES 1.1: linked by Unity 4.5, so the library has to exist for the guest to load at all.
    ("libGLESv1_CM", gles1_names),
    # OpenSL ES: arm32 guests dlopen it themselves (FMOD in Unity does), and the device
    # ships no arm32 copy. Appended last so no established index moves.
    ("libOpenSLES", opensl_names),
    # GLES 1.x extension entry points (gles1_extension_names). Truly last: core/include/zb/
    # opensl_hostcalls.h holds the OpenSL indices by hand, and every earlier block above is
    # referenced by number somewhere. Exported by libGLESv2 so the guest state cache sees them.
    ("libGLESv2", gles1_extension_names),
    # What eglGetProcAddress answers for a name this bridge does not implement, appended after
    # every established index (714). See unsupported_entry_names().
    ("libEGL", unsupported_entry_names),
    # GLES 3.1 program-interface queries (gles31_names), after 714 for the same append-only
    # reason: a guest that resolves one of these through dlsym must find a real entry point
    # rather than a NULL slot it will call without checking.
    ("libGLESv2", gles31_names),
]


def main():
    out_asm = os.path.join(ROOT, "guest", "stubs", "gen")
    out_host = os.path.join(ROOT, "core", "src", "gen")
    os.makedirs(out_asm, exist_ok=True)
    os.makedirs(out_host, exist_ok=True)

    index = 0
    rows = []
    assemblies = {}
    # A name that two guest libraries both export is one host call, not two. GLES 1 and GLES 2
    # share most of their entry points, and the guest linker binds a caller to whichever library
    # comes first: giving the GLES 1 copy its own index would send a call that GLES 2 already
    # serves into an empty stub instead. Unity did exactly that - its texture and state calls
    # landed in libGLESv1_CM.so and did nothing.
    assigned = {}
    for lib, source in LIBRARIES:
        names = source()
        if not names:
            sys.exit("no functions found for " + lib)
        lines = assemblies.setdefault(
            lib,
            [
                "@ Generated by tools/gen_stubs.py. Do not edit.",
                ".syntax unified",
                ".arm",
                ".text",
                "",
            ],
        )
        for name in names:
            # An ES1 extension name that is the same operation as an ES2 core call reuses that
            # call's host index instead of adding an empty stub of its own.
            target = GLES1_OES_ALIASES.get(name, name)
            shared = assigned.get(target)
            if target != name and shared is None:
                sys.exit("%s aliases %s, which no earlier library exports" % (name, target))
            if shared is None and index >= RESERVED_HOST_CALL_FIRST:
                sys.exit("too many host calls: index 0x%x reaches the reserved range" % index)
            entry = shared if shared is not None else index
            guest_data = GUEST_DATA_ARGUMENTS.get(name)
            body = []
            if guest_data is not None:
                # A shared library may not carry an absolute address in its text (that would be
                # a text relocation the linker refuses for a preemptible symbol), so the literal
                # holds a delta from a label and the add applies it to this instruction's pc.
                # In ARM mode pc reads as the address of the add plus 8, which is exactly why
                # the label sits on the add and the literal subtracts another 8.
                body += [
                    "    ldr r12, .Lzb_arg_%s" % name,
                    ".Lzb_arg_%s_pc:" % name,
                    "    add r12, pc, r12",
                ]
            body += [
                "    svc #0x%x" % (HOST_CALL_BASE | entry),
                "    bx lr",
            ]
            if guest_data is not None:
                body += [
                    ".Lzb_arg_%s:" % name,
                    "    .word %s - .Lzb_arg_%s_pc - 8" % (guest_data, name),
                ]
            wrapped = (lib == "libGLESv2" and name in CACHED_GLES_WRAPPERS) or (
                lib == "libGLESv1_CM" and name in CACHED_GLES1_WRAPPERS)
            sym = "__zb_svc_" + name if wrapped else name
            lines += [
                ".global %s" % sym,
            ]
            if sym != name or is_hidden_stub(name):
                lines.append(".hidden %s" % sym)
            lines += [
                ".type %s, %%function" % sym,
                ".p2align 2",
                "%s:" % sym,
            ] + body + [
                ".size %s, . - %s" % (sym, sym),
                "",
            ]
            if shared is not None:
                continue  # the same host call, reached through a second library
            rows.append((index, lib + ".so", name))
            assigned[name] = index
            index += 1
        print("%s: %d functions" % (lib, len(names)))

    for lib, lines in assemblies.items():
        with open(os.path.join(out_asm, lib + ".S"), "w") as f:
            f.write("\n".join(lines))

    with open(os.path.join(out_host, "hostcalls.inc"), "w") as f:
        f.write("// Generated by tools/gen_stubs.py. Do not edit.\n")
        for i, lib, name in rows:
            f.write('{%d, "%s", "%s"},\n' % (i, lib, name))
    print("host calls: %d" % index)


if __name__ == "__main__":
    main()
