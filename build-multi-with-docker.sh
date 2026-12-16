#!/bin/bash
# Builds multi-process PGlite (see build-pglite-multi.sh) with docker.
#
# The multi-process build compiles everything with other flags than the
# single-process one, so it cannot share its object files. The sources are
# copied to ./build-multi (only files that changed, so that make rebuilds
# what is needed) and built there; the result goes to ./dist-multi.

set -e

SRC=$(pwd)
BUILD=$SRC/build-multi
mkdir -p "$BUILD" "$SRC/dist-multi"

# tracked files and new files that are not ignored; the other extensions
# (git submodules) are not built for multi-process PGlite
git ls-files -z --cached --others --exclude-standard -- . \
    ':!pglite/other_extensions' ':!build-multi' ':!dist-multi' \
  | rsync -a --from0 --files-from=- "$SRC/" "$BUILD/"

echo "PGLITE_VERSION=${PGLITE_VERSION}"
echo "DEBUG=${DEBUG}"

# using the same path as on the host allows the DWARF info (when building in
# DEBUG) to contain the correct file paths
docker run $@ \
  --rm \
  -e DEBUG=${DEBUG:-false} \
  -e PGLITE_VERSION=${PGLITE_VERSION} \
  --workdir=${BUILD} \
  -v ${BUILD}:${BUILD}:rw \
  -v ${SRC}/dist-multi:/pglite:rw \
  electricsql/pglite-builder:6.0.13-4-pthread \
  ./build-pglite-multi.sh
