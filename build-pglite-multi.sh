#!/bin/bash

### NOTES ###
# Builds multi-process PGlite: Postgres with a postmaster, where every process
# runs in a worker of its own and all of them share one WebAssembly.Memory.
# See pglite/src/pglitec/pglitec_multi.h for how that works.
#
# This is a separate build from the single-process one (build-pglite.sh): the
# objects are compiled for shared memory, with EXEC_BACKEND and with more libc
# calls redirected. It must therefore run in a source tree of its own; use
# build-multi-with-docker.sh, which prepares one.
#
# Produces, in $INSTALL_FOLDER/bin:
#   pglite-multi.wasm, pglite-multi.js   the server
#   pglite-multi-fs.tar.gz               the files it needs at /pglite,
#                                        contrib extensions included
# and $INSTALL_FOLDER/regress/regress.so, for the regression tests.
#
# $INSTALL_PREFIX is expected to point to the installation folder of various
# libraries built to wasm (see pglite-builder).
#############

# link with our wasm-ld, see the comment there
export EM_LLVM_ROOT=/tmp/pglite-llvm
mkdir -p $EM_LLVM_ROOT && ln -sf /emsdk/upstream/bin/* $EM_LLVM_ROOT/
ln -sf $(pwd)/pglite/scripts/wasm-ld-pie.sh $EM_LLVM_ROOT/wasm-ld

emcc --clear-cache

# final output folder
INSTALL_FOLDER=${INSTALL_FOLDER:-"/pglite"}

# -pthread: all processes live in one shared WebAssembly.Memory. No pthread is
# ever created, but Emscripten supports a shared memory together with dynamic
# linking only in this mode.
PGLITE_CFLAGS="-pthread -m32 -fpic -sSUPPORT_LONGJMP=emscripten -Wno-declaration-after-statement -Wno-macro-redefined -Wno-unused-function -Wno-missing-prototypes -Wno-incompatible-pointer-types"
if [ "$DEBUG" = true ]
then
    echo "pglite-multi: building debug version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -g -gsource-map --no-wasm-opt"
else
    echo "pglite-multi: building release version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -O2"
    # we shouldn't need to do this, but there's a bug somewhere that prevents a successful build if this is set
    unset DEBUG
fi

# The builder image has lz4 compiled without -fPIC, which cannot be linked into
# a position independent server. Build the same version with it.
# (Remove this once the image does it.)
LZ4_VERSION=1.11.1
LZ4_SHA256=683fed08a844ad012196381e40badf80c0bbe4962959761416d41c9e67d77ec7
(
    set -e
    cd $(mktemp -d)
    curl -sSfL -o lz4.tar.gz https://github.com/lz4/lz4/releases/download/v$LZ4_VERSION/lz4-$LZ4_VERSION.tar.gz
    echo "$LZ4_SHA256  lz4.tar.gz" | sha256sum -c
    tar xzf lz4.tar.gz && cd lz4-$LZ4_VERSION/lib
    for f in lz4 lz4hc lz4frame xxhash; do emcc -O2 -fPIC -pthread -DXXH_NAMESPACE=LZ4_ -c $f.c -o $f.o; done
    rm -f $INSTALL_PREFIX/lib/liblz4.*
    emar rcs $INSTALL_PREFIX/lib/liblz4.a lz4.o lz4hc.o lz4frame.o xxhash.o
) || { echo 'error: building lz4 failed' ; exit 7; }

# seen by the Makefiles that differ for this build
export PGLITE_MULTI=1

# the libc overrides, built WITHOUT the redirections below
emmake make MULTI=1 CFLAGS="$PGLITE_CFLAGS -DPGLITE_MULTI" -C pglite/src/pglitec -j || { echo 'error: building libpglitec failed' ; exit 6; }

# The first block is the same as in build-pglite.sh. The second one is what
# several processes need: see pglitec_multi_*.c for each of these functions.
# EXEC_BACKEND: a child of the postmaster is a fresh instance of the program,
# not a copy of the postmaster (there is no fork()).
PGLITE_CFLAGS="$PGLITE_CFLAGS \
-D__PGLITE__ \
-Dsystem=pgl_system -Dpopen=pgl_popen -Dpclose=pgl_pclose \
-Dgeteuid=pgl_geteuid -Dgetuid=pgl_getuid -Dgetpwuid=pgl_getpwuid \
-Dexit=pgl_exit \
-Dmunmap=pgl_munmap \
-Dfcntl=pgl_fcntl \
-Datexit=pgl_atexit \
-Dsetsockopt=pgl_setsockopt -Dgetsockopt=pgl_getsockopt -Dgetsockname=pgl_getsockname \
-Drecv=pgl_recv -Dsend=pgl_send -Dconnect=pgl_connect \
-Dpoll=pgl_poll \
-Dshmget=pgl_shmget -Dshmat=pgl_shmat -Dshmdt=pgl_shmdt -Dshmctl=pgl_shmctl \
-Dlongjmp=pgl_longjmp -Dsiglongjmp=pgl_siglongjmp \
-D__PGLITE_MULTI__ -DEXEC_BACKEND \
-D_exit=pgl__exit \
-Dkill=pgl_kill -Dsigaction=pgl_sigaction -Dsigprocmask=pgl_sigprocmask \
-Dwaitpid=pgl_waitpid -Dgetpid=pgl_getpid -Dgetppid=pgl_getppid -Dsetsid=pgl_setsid \
-Dpipe=pgl_pipe -Dclose=pgl_close \
-Dsocket=pgl_socket -Dbind=pgl_bind -Dlisten=pgl_listen -Daccept=pgl_accept -Dgetpeername=pgl_getpeername"

echo "pglite-multi: PGLITE_CFLAGS=$PGLITE_CFLAGS"

# run ./configure only if config.status is older than this file
REF_FILE="build-pglite-multi.sh"
CONFIG_STATUS="config.status"
RUN_CONFIGURE=false

if [ ! -f "$CONFIG_STATUS" ]; then
    echo "$CONFIG_STATUS does not exist, need to run ./configure"
    RUN_CONFIGURE=true
elif [ "$REF_FILE" -nt "$CONFIG_STATUS" ]; then
    echo "$CONFIG_STATUS is older than $REF_FILE. Need to run ./configure."
    RUN_CONFIGURE=true
else
    echo "$CONFIG_STATUS exists and is newer than $REF_FILE. ./configure will NOT be run."
fi

PGLITE_LDFLAGS="-pthread -sFAKE_DYLIBS=1 -sENVIRONMENT=node,web,worker"
PGLITE_LDFLAGS_SL="-shared -sSIDE_MODULE=1 -pthread -Wno-unused-function -sFAKE_DYLIBS=1 -sENVIRONMENT=node,web,worker"
INCOMING_MODULE_JS_API=wasmMemory,arguments,locateFile,onAbort,onRuntimeInitialized,noExitRuntime,noInitialRun,preInit,preRun,postRun,print,printErr,instantiateWasm,stdin,stdout,thisProgram

# The memory is created by the frontend at its full size and never grows
# (growing would detach the views every process has on it), hence no
# ALLOW_MEMORY_GROWTH here. 4 GB less one page is the most a 32-bit memory
# can have with sizes that still fit in 32 bits.
PGLITE_MEMORY_SIZE=4294901760

EXPORTED_RUNTIME_METHODS="addFunction,removeFunction,FS,MEMFS,PROXYFS,callMain,ENV,UTF8ToString,stringToNewUTF8,stringToUTF8OnStack,stackSave,stackRestore,HEAPU8"
PGLITE_LDFLAGS_EX="\
-sINCOMING_MODULE_JS_API=$INCOMING_MODULE_JS_API \
-sINITIAL_MEMORY=64MB \
-sIMPORTED_MEMORY=1 \
-pthread \
-sFAKE_DYLIBS=1 \
-sDEFAULT_TO_CXX \
-sSUPPORT_LONGJMP=emscripten \
-sFORCE_FILESYSTEM=1 \
-sEXIT_RUNTIME=1 -sENVIRONMENT=node,web,worker \
-sMAIN_MODULE=2 -sMODULARIZE=1 -sEXPORT_ES6=1 \
-sEXPORT_NAME=Module -sALLOW_TABLE_GROWTH \
-sERROR_ON_UNDEFINED_SYMBOLS=0 \
-sEXPORTED_RUNTIME_METHODS=$EXPORTED_RUNTIME_METHODS \
-sINVOKE_RUN=0 \
-sEXPORTED_FUNCTIONS=_main,_fgets,_fputs,_pclose,_fopen,_fclose,_fflush,___errno_location,_strerror \
$(pwd)/pglite/src/pglitec/libpglitec.a \
-lproxyfs.js \
--post-js $(pwd)/pglite/scripts/doNotSetExitCode.js"

CONFIGURE_PARAMS="\
ac_cv_exeext=.js \
--host wasm32-unknown-emscripten \
--disable-spinlocks \
--without-llvm  \
--without-pam \
--disable-largefile \
--with-openssl=no \
--without-readline \
--with-icu \
--with-includes=$INSTALL_PREFIX/include:$INSTALL_PREFIX/include/libxml2 \
--with-libraries=$INSTALL_PREFIX/lib \
--with-uuid=ossp \
--with-zlib \
--with-libxml \
--with-libxslt \
--with-template=emscripten \
--with-lz4 \
--prefix=$INSTALL_FOLDER"

# Step 1: configure the project
if [ "$RUN_CONFIGURE" = true ]; then
    LDFLAGS=$PGLITE_LDFLAGS \
    LDFLAGS_SL=$PGLITE_LDFLAGS_SL \
    LDFLAGS_EX=$PGLITE_LDFLAGS_EX \
    ICU_CFLAGS="-I/install/libs/include" \
    ICU_LIBS="-L/install/libs/lib -licui18n -licuuc -licudata" \
    CFLAGS=${PGLITE_CFLAGS} emconfigure ./configure $CONFIGURE_PARAMS || { echo 'error: emconfigure failed' ; exit 11; }
else
    echo "Warning: configure has not been run because RUN_CONFIGURE=${RUN_CONFIGURE}"
fi

# Step 2: make and install all
emmake make PORTNAME=emscripten -j || { echo 'error: emmake make PORTNAME=emscripten -j' ; exit 21; }
emmake make PORTNAME=emscripten install || { echo 'error: emmake make PORTNAME=emscripten install' ; exit 23; }

# Step 3.1: make ported contrib extensions - do not install
emmake make PORTNAME=emscripten -C contrib/ -j || { echo 'error: emmake make PORTNAME=emscripten -C contrib/ -j' ; exit 31; }

# Step 3.2 pgcrypto - special case
export PGLITE_CFLAGS
export PGLITE_LDFLAGS_SL_EXTRA="-pthread -sFAKE_DYLIBS=1"
cd ./pglite && ./build-pgcrypto.sh && cd ../

# Step 3.3: make dist contrib extensions - this will create an archive for each extension
PGLITE_WITH_PGCRYPTO=1 emmake make PORTNAME=emscripten -C contrib/ dist || { echo 'error: emmake make PORTNAME=emscripten -C contrib/ dist' ; exit 32; }
# the above will also create a file with the imports that each extension needs - we pass these as input in the next step for emscripten to keep alive

# (the other extensions, pglite/other_extensions, are not built for multi-process PGlite yet)

# Step 3.4: the library of C functions used by the regression tests
# (make installcheck). Not part of the installation: it goes to
# $INSTALL_FOLDER/regress, for the test run to put in the library directory.
# What it calls in the server must be exported like for any extension.
emmake make PORTNAME=emscripten -C src/test/regress regress.so || { echo 'error: emmake make PORTNAME=emscripten -C src/test/regress regress.so' ; exit 34; }
mkdir -p $INSTALL_FOLDER/regress && cp src/test/regress/regress.so $INSTALL_FOLDER/regress/ || exit 34
/emsdk/upstream/bin/llvm-nm --undefined-only src/test/regress/regress.o | awk '{print $2}' | sed '/^$/d' | sort -u \
    > $INSTALL_FOLDER/include/postgresql/emscripten/extension/imports/regress.imports || exit 34

# Step 3.5: the loadable modules of the server itself (encoding conversions,
# pgoutput, libpqwalreceiver, snowball, plpgsql) are not built like the
# extensions, so nothing lists what they call in the server. And for the
# extensions that are linked with libpq (dblink, postgres_fdw), the list
# made from their own object files misses what libpq calls. Without this,
# such a function that nothing else keeps alive is missing when it is called.
# Here the list is exact: what the built modules import.
find src/backend src/pl contrib -name '*.so' | sort > /tmp/server-modules.txt
${EMSDK_NODE:-node} -e '
const fs = require("fs")
const names = new Set()
for (const file of fs.readFileSync("/tmp/server-modules.txt", "utf8").split("\n").filter(Boolean)) {
  const module = new WebAssembly.Module(fs.readFileSync(file))
  // (a module also imports the address of what it defines itself)
  const own = new Set(WebAssembly.Module.exports(module).map((e) => e.name))
  for (const i of WebAssembly.Module.imports(module)) {
    if (own.has(i.name)) continue
    if (i.module === "GOT.mem" || i.module === "GOT.func" || (i.module === "env" && i.kind === "function")) names.add(i.name)
  }
}
// provided by the JS glue, not by the server
for (const name of ["setTempRet0", "getTempRet0"]) names.delete(name)
// Only exist in frontend programs: the frontend libpgcommon refers to them
// in code that libpq does not run. The server has nothing to give.
for (const name of ["pg_log_generic", "pg_log_generic_v", "pg_malloc", "pg_malloc0", "pg_malloc_extended", "pg_strdup", "pg_realloc", "pg_free"]) names.delete(name)
console.log([...names].sort().join("\n"))
' > $INSTALL_FOLDER/include/postgresql/emscripten/extension/imports/server-modules.imports || exit 35

# Step 5: get exported functions
emmake make PORTNAME=emscripten -j -C src/backend pglite-exported-functions || { echo 'emmake make PORTNAME=emscripten -j -C src/backend pglite-exported-functions' ; exit 51; }

# Step 5.1: ProcessInterrupts is wrapped (-Wl,--wrap, see pglitec_multi_signal.c),
# which leaves no symbol of that name to export. The extensions call it too
# (CHECK_FOR_INTERRUPTS): export the wrapper, the frontend gives it to them
# under the name they ask for.
sed -i 's/^_ProcessInterrupts$/___wrap_ProcessInterrupts/' /install/pglite/exported_functions.txt

# Step 6: make and install pglite
PGROOT=$INSTALL_FOLDER

PGLITE_EXPORTED_RUNTIME_METHODS="NODEFS,MEMFS,FS,PROXYFS,setValue,getValue,UTF8ToString,stringToNewUTF8,stringToUTF8OnStack,addFunction,removeFunction,callMain,ENV,GOT,wasmTable,stackSave,stackRestore,HEAPU8"

# No --preload-file here: every process would load its own copy of the files
# in memory. They are packed in an archive instead (step 7) that the frontend
# unpacks on disk once, for all processes to mount.
# -sDYLINK_DEBUG=2 use this for debugging missing exported symbols (ex when an extension calls a pgcore function that hasn't been exported)
POSTGRES_PGLITE_FLAGS="\
-Wl,-pie --js-library $(pwd)/pglite/src/js/library-multi.js \
-sINCOMING_MODULE_JS_API=$INCOMING_MODULE_JS_API \
-sSTACK_SIZE=8MB \
-sINITIAL_MEMORY=$PGLITE_MEMORY_SIZE \
-sIMPORTED_MEMORY=1 \
-sFAKE_DYLIBS=1 \
-Wno-error=undefined \
-sEXPORTED_RUNTIME_METHODS=$PGLITE_EXPORTED_RUNTIME_METHODS \
-sEXPORTED_FUNCTIONS=@/install/pglite/exported_functions.txt \
-lnodefs.js \
-Wl,--wrap=find_other_exec -Wl,--wrap=sbrk -Wl,--wrap=ProcessInterrupts \
-Wl,--wrap=sem_init -Wl,--wrap=sem_destroy -Wl,--wrap=sem_wait -Wl,--wrap=sem_trywait -Wl,--wrap=sem_post \
--post-js $(pwd)/pglite/src/js/post-js-multi.js"

# src/backend links the server under the name "pglite"
POSTGRES_PGLITE_FLAGS="$PGLITE_CFLAGS $POSTGRES_PGLITE_FLAGS" emmake make PORTNAME=emscripten -C src/backend/ -j pglite || { echo 'emmake make PORTNAME=emscripten -j -C src/backend pglite' ; exit 61; }
cp src/backend/pglite.wasm $PGROOT/bin/pglite-multi.wasm || exit 62
# The glue ends with code that starts it by itself in the worker of a pthread.
# There is none here, and the top-level await in it is in the way of bundlers.
sed -E '/^var isPthread/,$d; s/(export default Module;).*/\1/' src/backend/pglite.js > $PGROOT/bin/pglite-multi.js || exit 62
grep -q 'export default Module;$' $PGROOT/bin/pglite-multi.js || { echo 'error: unexpected end of pglite.js' ; exit 62; }
if [ -f src/backend/pglite.wasm.map ]; then cp src/backend/pglite.wasm.map $PGROOT/bin/pglite-multi.wasm.map; fi

# Step 7: the files the server needs at /pglite
FSROOT=$(mktemp -d)
mkdir -p $FSROOT/bin $FSROOT/share $FSROOT/lib
cp pglite/static/empty $FSROOT/bin/postgres && chmod 755 $FSROOT/bin/postgres
cp pglite/static/empty $FSROOT/bin/initdb && chmod 755 $FSROOT/bin/initdb
cp pglite/static/empty $FSROOT/pgstdin
cp pglite/static/empty $FSROOT/pgstdout
cp pglite/static/password $FSROOT/password
cp pglite/static/locale-a $FSROOT/locale-a
cp -r pglite/static/minimal-icu/76.1 $FSROOT/icu
cp -r $PGROOT/share/postgresql $FSROOT/share/postgresql
cp -r $PGROOT/lib/postgresql $FSROOT/lib/postgresql
# with all the contrib extensions: CREATE EXTENSION finds them there
for ext in $PGROOT/extensions/*.tar.gz; do
    tar -xzf $ext -C $FSROOT || { echo "error: unpacking $ext" ; exit 71; }
done
tar -czf $PGROOT/bin/pglite-multi-fs.tar.gz -C $FSROOT . || { echo 'error: packing the file system' ; exit 71; }
rm -rf $FSROOT
