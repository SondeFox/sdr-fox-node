#!/usr/bin/env python3
# SPDX-License-Identifier: MIT OR Apache-2.0
"""Checks of sondehub_version.decide() on throwaway repositories.

  python3 firmware/tools/test_sondehub_version.py
"""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sondehub_version  # noqa: E402

ENV = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
           GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid",
           GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_SYSTEM=os.devnull)


def git(where, *args):
    subprocess.run(["git", "-C", where] + list(args), check=True, capture_output=True, env=ENV)


def put(path, text="x\n"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def repo(path, files, tag=None):
    os.makedirs(path, exist_ok=True)
    git(path, "init", "-q")
    for f in files:
        put(os.path.join(path, f))
    git(path, "add", "-A")
    git(path, "commit", "-q", "-m", "c")
    if tag:
        git(path, "tag", tag)
    return path


def main():
    failed = 0

    def check(name, got, want_version, want_why):
        nonlocal failed
        ok = got[0] == want_version and want_why in got[1]
        failed += not ok
        print("%s %s: %r" % ("ok  " if ok else "FAIL", name, got))

    with tempfile.TemporaryDirectory() as t:
        t = os.path.realpath(t)
        node = repo(os.path.join(t, "node"), ["a.c"], tag="v1.2.3")
        decide = sondehub_version.decide

        check("node alone", decide(node), "1.2.3", "release")

        # The public layout: a checkout each, side by side.
        pub = os.path.join(t, "pub")
        lib = repo(os.path.join(pub, "libsonde"), ["include/sonde.h"])
        app = repo(os.path.join(pub, "libsonde_app"), ["include/sonde_app/sondehub.h"])
        check("two checkouts, clean", decide(node, lib), "1.2.3", "release")
        put(os.path.join(app, "include/sonde_app/sondehub.h"), "changed\n")
        check("two checkouts, uploader edited", decide(node, lib), "", "libsonde_app has uncommitted")
        git(app, "checkout", "-q", "--", ".")
        put(os.path.join(app, "new.cpp"))
        check("two checkouts, uploader file added", decide(node, lib), "", "libsonde_app has uncommitted")
        os.remove(os.path.join(app, "new.cpp"))
        put(os.path.join(lib, "src/x.cpp"))
        check("two checkouts, decoder file added", decide(node, lib), "", "libsonde has uncommitted")
        os.remove(os.path.join(lib, "src/x.cpp"))
        check("two checkouts, clean again", decide(node, lib), "1.2.3", "release")

        # Decoder only: no uploader beside it.
        solo = repo(os.path.join(t, "solo", "libsonde"), ["include/sonde.h"])
        check("decoder only", decide(node, solo), "1.2.3", "release")

        # SondeFox's layout: both in one checkout.
        sf = repo(os.path.join(t, "sf"), ["native/libsonde/include/sonde.h",
                                           "native/libsonde_app/include/sonde_app/sondehub.h", "other/y"])
        sflib = os.path.join(sf, "native", "libsonde")
        check("one checkout, clean", decide(node, sflib), "1.2.3", "release")
        put(os.path.join(sf, "other/y"), "changed\n")
        check("one checkout, change elsewhere", decide(node, sflib), "1.2.3", "release")
        put(os.path.join(sf, "native/libsonde_app/z.cpp"))
        check("one checkout, uploader file added", decide(node, sflib), "", "libsonde_app has uncommitted")

        # Not a checkout, and a copy that only sits inside one.
        plain = os.path.join(t, "plain", "libsonde")
        put(os.path.join(plain, "include/sonde.h"))
        check("unpacked copy", decide(node, plain), "", "libsonde is not a git checkout")
        outer = repo(os.path.join(t, "outer"), [".gitignore"])
        put(os.path.join(outer, ".gitignore"), "vendor/\n")
        git(outer, "commit", "-q", "-am", "ignore")
        put(os.path.join(outer, "vendor/libsonde/include/sonde.h"))
        check("ignored copy inside a checkout", decide(node, os.path.join(outer, "vendor", "libsonde")), "",
              "libsonde is not tracked")
        check("missing", decide(node, os.path.join(t, "nowhere", "libsonde")), "", "libsonde is not there")

        # The node itself.
        put(os.path.join(node, "a.c"), "changed\n")
        check("node edited", decide(node, lib), "", "not exactly a release tag")
        git(node, "commit", "-q", "-am", "c2")
        check("node past the tag", decide(node, lib), "", "not exactly a release tag")
        check("version by hand, no git", decide(os.path.join(t, "plain"), "", "2.0.0"), "2.0.0", "by hand")

    print("%d failed" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
