#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Decide whether this build is a release, and write the answer to a header.

SondeHub admits uploader software by name and version, so only the exact code
of a release may carry that release's number (docs/SONDEHUB.md). The firmware
uploads only when FOXNODE_SONDEHUB_VERSION in the generated header is a
version; it is one only when

  - the node's tree is exactly a release tag (`git describe` gives vX.Y.Z with
    nothing after it, no uncommitted change), and
  - the SondeFox libraries built in (libsonde, libsonde_app) are a git checkout
    with no uncommitted or untracked file in those two directories.

A version given by hand (-DFOXNODE_SONDEHUB_VERSION=X.Y.Z) is taken only where
there is no git to ask (a source tarball), or when it is that same tag.

Run at every build (firmware/main/CMakeLists.txt, tools/sondehub_version_pio.py),
not only when the build directory is configured: a directory configured at a
tag must not keep the tag's number for the builds made after it. The header is
rewritten only when its content changes.

  sondehub_version.py OUT.h NODE_DIR [LIBSONDE_DIR [FORCED_VERSION]]
"""
import os
import re
import subprocess
import sys


def _git(where, *args):
    try:
        r = subprocess.run(["git", "-C", where] + list(args), capture_output=True, text=True, timeout=30)
        return r.returncode, r.stdout.strip()
    except Exception:
        return 1, ""


def decide(node_dir, lib_dir="", forced=""):
    """(version or "", why) for the tree at node_dir built with the libraries at lib_dir."""
    forced = forced if re.fullmatch(r"\d+\.\d+\.\d+", forced or "") else ""
    rc, _ = _git(node_dir, "rev-parse", "--show-toplevel")
    if rc != 0:
        return forced, "no git here: " + ("version given by hand" if forced else "no version given")
    rc, described = _git(node_dir, "describe", "--tags", "--dirty", "--match", "v[0-9]*")
    m = re.fullmatch(r"v(\d+\.\d+\.\d+)", described) if rc == 0 else None
    if not m:
        return "", "not exactly a release tag (%s)" % (described or "no tag")
    version = m.group(1)
    if forced and forced != version:
        return "", "the version given by hand (%s) is not this tree's tag (%s)" % (forced, version)
    if lib_dir:
        app_dir = os.path.join(os.path.dirname(os.path.abspath(lib_dir)), "libsonde_app")
        rc, top = _git(lib_dir, "rev-parse", "--show-toplevel")
        if rc != 0:
            return "", "the SondeFox libraries are not a git checkout"
        rc, dirty = _git(top, "status", "--porcelain", "--untracked-files=all", "--", os.path.abspath(lib_dir), app_dir)
        if rc != 0 or dirty:
            return "", "the SondeFox libraries have uncommitted changes"
    return version, "release " + version


def write(out, node_dir, lib_dir="", forced=""):
    version, why = decide(node_dir, lib_dir, forced)
    text = (
        "// Generated at every build by tools/sondehub_version.py: do not edit.\n"
        "// %s\n"
        '#define FOXNODE_SONDEHUB_VERSION "%s"\n' % (why, version)
    )
    try:
        with open(out) as f:
            if f.read() == text:
                return version, why
    except OSError:
        pass
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        f.write(text)
    return version, why


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    v, w = write(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "", sys.argv[4] if len(sys.argv) > 4 else "")
    print("SondeHub release version: %s (%s)" % (v or "none", w))
