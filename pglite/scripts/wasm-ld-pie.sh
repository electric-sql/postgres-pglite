#!/bin/bash
# The linker of multi-process PGlite, used in place of wasm-ld (see
# EM_LLVM_ROOT in build-pglite-multi.sh).
#
# Every process is an instance of the same module at its own place in the
# common memory, so the server must be position independent. Emscripten
# links its main modules at fixed addresses (since 4.0.19, and -sRELOCATABLE
# is gone). wasm-ld itself can do it (-pie), but not with some options that
# emcc always gives. With -Wl,-pie, replace them; other links are unchanged.
edit='s/--export-table/--import-table/; s/--(table-base|global-base)=[0-9]+//; s/--no-stack-first//'

# emcc gives a long command line in a file (@file)
if [ $# = 1 ] && [[ $1 == @* ]]; then
  if grep -qE '(^|[[:space:]"])-pie($|[[:space:]"])' "${1#@}"; then
    sed -E -i "$(echo "$edit" | sed 's/;/g;/g')g" "${1#@}"
  fi
  exec /emsdk/upstream/bin/wasm-ld "$@"
fi

args=()
pie=
for a in "$@"; do [ "$a" = -pie ] && pie=1; done
for a in "$@"; do
  [ "$pie" ] && a=$(echo "$a" | sed -E "$edit")
  [ "$a" ] && args+=("$a")
done
exec /emsdk/upstream/bin/wasm-ld "${args[@]}"
