# SPDX-License-Identifier: MIT OR Apache-2.0
# PlatformIO: refresh the generated SondeHub release-version header before
# every build (tools/sondehub_version.py says why). CMake's own custom target
# does this for ninja and idf.py builds; PlatformIO does not run those.
Import("env")  # noqa: F821 (SCons)
import os
import sys

try:
    project = env.subst("$PROJECT_DIR")  # noqa: F821
    build = env.subst("$BUILD_DIR")  # noqa: F821
    sys.path.insert(0, os.path.join(project, "tools"))
    import sondehub_version

    lib, forced = "", ""
    cache = os.path.join(build, "CMakeCache.txt")
    if os.path.isfile(cache):
        for line in open(cache):
            if line.startswith("FOXNODE_LIBSONDE_DIR:"):
                lib = line.split("=", 1)[1].strip()
            elif line.startswith("FOXNODE_SONDEHUB_VERSION:"):
                forced = line.split("=", 1)[1].strip()
        if not lib:
            lib = os.environ.get("FOXNODE_LIBSONDE_DIR", "")
        if not lib:
            # The same two places, in the same order, as firmware/CMakeLists.txt.
            for beside in (("libsonde",), ("SondeFox", "native", "libsonde")):
                sibling = os.path.abspath(os.path.join(project, "..", "..", *beside))
                if os.path.isfile(os.path.join(sibling, "include", "sonde.h")):
                    lib = sibling
                    break
        if lib:
            v, why = sondehub_version.write(os.path.join(build, "foxnode_gen", "sondehub_version.h"), project, lib, forced)
            print("SondeHub release version: %s (%s)" % (v or "none", why))
except Exception as e:  # never fail a build over this: without the header's version there is no upload
    print("sondehub_version_pio:", e)
