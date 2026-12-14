#!/bin/bash
pushd ../contrib/pgcrypto
# PGLITE_LDFLAGS_SL_EXTRA: more link flags, set by build-pglite-multi.sh
# these flags are used in pgxs.mk (postgresql extension makefile) and passed to the build process of that extension
emmake make LDFLAGS_SL="-sWASM_BIGINT -sSIDE_MODULE=1 $PGLITE_LDFLAGS_SL_EXTRA -Wl,--whole-archive -lssl -lcrypto -Wl,--no-whole-archive" CFLAGS_SL="$PGLITE_CFLAGS -sWASM_BIGINT" -j
# emmake make PORTNAME=emscripten dist
popd