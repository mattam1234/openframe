# PlatformIO extra script (pre:) — keep ESP32 compile commands under the Windows limit.
#
# arduino-esp32 2.0.x adds ~190 ESP-IDF include directories, each spelled with the
# full framework package path (~100 chars). With OpenFrame's libraries on top, one
# compile command reaches ~32.6 K characters. g++ re-spawns cc1plus with the
# expanded argument list, which exceeds CreateProcess's 32,767-character limit:
#     xtensa-esp32-elf-g++: error: CreateProcess: No such file or directory
#
# Fix: replace how SCons expands CPPPATH into flags. Include directories under the
# framework package become "-iwithprefixbefore <relative>" (same search semantics
# and position as -I) after a single "-iprefix <framework dir>/", so the long
# prefix is written once. Order is preserved; everything else stays "-I<path>".
# Installed before any build environment is cloned, so project, framework and
# library builds all use it. No-op on non-Windows hosts (Linux CI is unaffected).
Import("env")  # noqa: F821  (provided by PlatformIO/SCons)

import os
import sys


def _install():
    if not sys.platform.startswith("win"):
        return
    fw = env.PioPlatform().get_package_dir("framework-arduinoespressif32")  # noqa: F821
    if not fw or " " in fw:
        return
    prefix = os.path.abspath(fw) + os.sep
    norm_prefix = os.path.normcase(prefix)
    gcc_prefix = prefix.replace("\\", "/")

    def _of_short_incflags(paths, e):
        out, shortened = [], False
        for p in paths or []:
            s = e.subst(str(p))
            if not s:
                continue
            full = os.path.abspath(s)
            if os.path.normcase(full).startswith(norm_prefix):
                out += ["-iwithprefixbefore", os.path.relpath(full, prefix).replace("\\", "/")]
                shortened = True
            else:
                out.append("-I" + s)
        return (["-iprefix", gcc_prefix] + out) if shortened else out

    env["_of_short_incflags"] = _of_short_incflags  # noqa: F821
    env["_CPPINCFLAGS"] = "$( ${_of_short_incflags(CPPPATH, __env__)} $)"  # noqa: F821


_install()
