#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# The project's own material is Apache-2.0 (README.md, "Licence"). This check
# fails when a file names the earlier dual licence or its two licence files
# again: that is how a file written before the change comes back in. It reads
# tracked files and files not yet added; ignored files are left out.
# The one line that may name the earlier licence is the README's sentence on
# earlier versions.
#
#   tools/check_licence.sh        (also the last step of `make -C host test`)
set -eu
cd "$(dirname "$0")/.."
if ! git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "skip licence check (not a git checkout)"
    exit 0
fi
# The brackets keep this file from matching itself.
find_old() {
    git grep -n -I --untracked \
        -e 'MIT OR [A]pache-2\.0' -e '[A]pache-2\.0 OR MIT' \
        -e 'LICENSE-[M]IT' -e 'LICENSE-[A]PACHE' -- "$@" || true
}
bad=$(find_old . ':!README.md'
      find_old README.md | grep -v 'were published under MIT OR [A]pache-2\.0 and remain$' || true)
if [ -n "$bad" ]; then
    echo "$bad"
    echo "FAIL licence check: the lines above name the earlier licence; this project's files say Apache-2.0"
    exit 1
fi
echo "ok   licence check (no file names the earlier licence)"
