#!/bin/bash

### NOTES ###
# $INSTALL_PREFIX is expected to point to the installation folder of various libraries built to wasm (see pglite-builder)
#############

emcc --clear-cache

# final output folder
INSTALL_FOLDER=${INSTALL_FOLDER:-"/pglite"}

# build with optimizations by default aka release
PGLITE_CFLAGS="-sSHARED_MEMORY=1 -m32 -sWASM_BIGINT -fpic -sENVIRONMENT=node,web,worker -sSUPPORT_LONGJMP=emscripten -Wno-declaration-after-statement -Wno-macro-redefined -Wno-unused-function -Wno-missing-prototypes -Wno-incompatible-pointer-types"
if [ "$DEBUG" = true ]
then
    echo "pglite: building debug version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -g -gsource-map --no-wasm-opt"
else
    echo "pglite: building release version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -O2"
    # we shouldn't need to do this, but there's a bug somewhere that prevents a successful build if this is set
    unset DEBUG
fi

# PGLITE_OTHER_FLAGS="-sUSE_PTHREADS=0 -fPIC -m32 -mno-bulk-memory -mnontrapping-fptoint -mno-reference-types -mno-sign-ext -mno-extended-const -mno-atomics -mno-tail-call -mno-multivalue -mno-relaxed-simd -mno-simd128 -mno-multimemory -mno-exception-handling -Wno-unused-command-line-argument -Wno-unreachable-code-fallthrough -Wno-unused-function -Wno-invalid-noreturn -Wno-declaration-after-statement -Wno-invalid-noreturn"
# PGLITE_CFLAGS="$PGLITE_CFLAGS"

# first build pglite-libc object WITHOUT the overriding flags
# pushd pglite/src/pglitec && emcc -g --no-wasm-opt -gsource-map -static -fPIC -o pglitec.o -c pglitec.c && popd
emmake make CFLAGS="$PGLITE_CFLAGS" -C pglite/src/pglitec -j || { echo 'error: building libpglitec failed' ; exit 6; }

# -Dread=pgl_read -Dwrite=pgl_write
# EXEC_BACKEND: postmaster children are started as fresh processes
# ("postgres --forkchild=<kind> <param file>", the model used on Windows)
# instead of inheriting the postmaster's memory through fork().
PGLITE_CFLAGS="$PGLITE_CFLAGS \
-D__PGLITE__ \
-DEXEC_BACKEND \
-Dsystem=pgl_system -Dpopen=pgl_popen -Dpclose=pgl_pclose \
-Dgeteuid=pgl_geteuid -Dgetuid=pgl_getuid -Dgetpwuid=pgl_getpwuid \
-Dexit=pgl_exit \
-Dmmap=pgl_mmap -Dmunmap=pgl_munmap \
-Dfcntl=pgl_fcntl \
-Datexit=pgl_atexit \
-Dsetsockopt=pgl_setsockopt -Dgetsockopt=pgl_getsockopt -Dgetsockname=pgl_getsockname \
-Drecv=pgl_recv -Dsend=pgl_send -Dconnect=pgl_connect \
-Dpoll=pgl_poll \
-Dshmget=pgl_shmget -Dshmat=pgl_shmat -Dshmdt=pgl_shmdt -Dshmctl=pgl_shmctl \
-Dshm_open=pgl_shm_open -Dshm_unlink=pgl_shm_unlink \
-Dlongjmp=pgl_longjmp -Dsiglongjmp=pgl_siglongjmp \
-Dfork=pgl_fork -Dkill=pgl_kill -Dsignal=pgl_signal \
-Dsocket=pgl_socket -Dbind=pgl_bind -Dlisten=pgl_listen -Daccept=pgl_accept -Dclose=pgl_close \
-Dgetpid=pgl_getpid \
-Dpipe=pgl_pipe \
-Dsigaction=pgl_sigaction -Dwaitpid=pgl_waitpid"
# we don't want to override sigsetjmp and setjmp!
# -Dsigsetjmp=pgl_sigsetjmp -Dsiglongjmp=pgl_siglongjmp \
# -Dsetjmp=pgl_setjmp -Dlongjmp=pgl_longjmp"

echo "pglite: PGLITE_CFLAGS=$PGLITE_CFLAGS"

# run ./configure only if config.status is older than this file
# TODO: we should ALSO check if any of the PGLITE_CFLAGS have changed and trigger a ./configure if they did!!!
REF_FILE="build-pglite.sh"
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

PGLITE_LDFLAGS="-sWASM_BIGINT -sUSE_PTHREADS=0"
PGLITE_LDFLAGS_SL="-shared -sSIDE_MODULE=1 -Wno-unused-function"

# we define here "all" emscripten flags in order to allow native builds (like libpglite)
EXPORTED_RUNTIME_METHODS="addFunction,removeFunction,FS,MEMFS,PROXYFS,PIPEFS,callMain,ENV,UTF8ToString,stringToNewUTF8,stringToUTF8OnStack,wasmTable"
PGLITE_LDFLAGS_EX="\
-sINITIAL_MEMORY=32MB \
-sWASM_BIGINT \
-sSUPPORT_LONGJMP=emscripten \
-sFORCE_FILESYSTEM=1 \
-sUSE_PTHREADS=0 \
-sEXIT_RUNTIME=1 -sENVIRONMENT=node,web,worker \
-sMAIN_MODULE=2 -sMODULARIZE=1 -sEXPORT_ES6=1 \
-sEXPORT_NAME=Module -sALLOW_TABLE_GROWTH -sALLOW_MEMORY_GROWTH \
-sERROR_ON_UNDEFINED_SYMBOLS=0 \
-sEXPORTED_RUNTIME_METHODS=$EXPORTED_RUNTIME_METHODS \
-sINVOKE_RUN=0 \
-sEXPORTED_FUNCTIONS=_main,_fgets,_fputs,_pclose,_fopen,_fclose,_fflush,___errno_location,_strerror \
-sSHARED_MEMORY=1 \
$(pwd)/pglite/src/pglitec/libpglitec.a \
-lproxyfs.js"

# --with-blocksize=16 
# --disable-largefile 
# --with-blocksize=1 

CONFIGURE_PARAMS="\
ac_cv_exeext=.js \
--host wasm32-unknown-linux-gnu \
--disable-spinlocks \
--without-llvm  \
--without-pam \
--disable-largefile \
--with-openssl=no \
--without-readline \
--without-icu \
--with-includes=$INSTALL_PREFIX/include:$INSTALL_PREFIX/include/libxml2:$(pwd)/pglite/src/include \
--with-libraries=$INSTALL_PREFIX/lib:$(pwd)/pglite/src/pglite-libc \
--with-uuid=ossp \
--with-zlib \
--with-libxml \
--with-libxslt \
--with-template=emscripten \
--prefix=$INSTALL_FOLDER"

# Step 1: configure the project
if [ "$RUN_CONFIGURE" = true ]; then
    LDFLAGS=$PGLITE_LDFLAGS \
    LDFLAGS_SL=$PGLITE_LDFLAGS_SL \
    LDFLAGS_EX=$PGLITE_LDFLAGS_EX \
    CFLAGS=${PGLITE_CFLAGS} emconfigure ./configure $CONFIGURE_PARAMS || { echo 'error: emconfigure failed' ; exit 11; }
else
    echo "Warning: configure has not been run because RUN_CONFIGURE=${RUN_CONFIGURE}"
fi

# Step 2: make and install all
emmake make PORTNAME=emscripten -j || { echo 'error: emmake make PORTNAME=emscripten -j' ; exit 21; }
emmake make PORTNAME=emscripten install || { echo 'error: emmake make PORTNAME=emscripten install' ; exit 23; }

# Step 2.1: link the libraries that carry libpq again, with libpq's own
# copies of the src/common and src/port functions.
# They have libpq linked in statically. Without these copies they take the
# functions from the backend when they are loaded, and libpq then refuses to
# connect ("libpq is incorrectly linked to backend functions"). On other
# platforms libpq.so carries them. The frontend memory functions are left
# out: the code of these libraries must use the backend's palloc (the few
# pg_* allocation functions the copies need are in pglitec_fe.c).
LIBPQ_DEPS=$(mktemp -d)
(
  for lib in src/common/libpgcommon_shlib.a src/port/libpgport_shlib.a; do
    mkdir -p "$LIBPQ_DEPS/$(basename $lib .a)"
    (cd "$LIBPQ_DEPS/$(basename $lib .a)" && emar x "$OLDPWD/$lib")
  done
  rm -f "$LIBPQ_DEPS"/*/fe_memutils*.o
  emar crs "$LIBPQ_DEPS/libpqdeps.a" "$LIBPQ_DEPS"/*/*.o
) || { echo 'error: collecting the libpq dependencies' ; exit 24; }

# usage: link_with_libpq_deps <directory> <library> [make target]
link_with_libpq_deps() {
  rm -f "$1/$2"
  emmake make PORTNAME=emscripten -C "$1" \
    SHLIB_LINK_INTERNAL="-L$(pwd)/src/interfaces/libpq -lpq $LIBPQ_DEPS/libpqdeps.a" ${3:-all} \
    || { echo "error: linking $2 with the libpq dependencies" ; exit 24; }
}

link_with_libpq_deps src/backend/replication/libpqwalreceiver libpqwalreceiver.so install

# Step 3.1: make ported contrib extensions - do not install
emmake make PORTNAME=emscripten -C contrib/ -j || { echo 'error: emmake make PORTNAME=emscripten -C contrib/ -j' ; exit 31; }

link_with_libpq_deps contrib/dblink dblink.so
link_with_libpq_deps contrib/postgres_fdw postgres_fdw.so

# Step 3.2 pgcrypto - special case
cd ./pglite && ./build-pgcrypto.sh && cd ../

# Step 3.3: make dist contrib extensions - this will create an archive for each extension
PGLITE_WITH_PGCRYPTO=1 emmake make PORTNAME=emscripten -C contrib/ dist || { echo 'error: emmake make PORTNAME=emscripten -C contrib/ dist' ; exit 32; }
# the above will also create a file with the imports that each extension needs - we pass these as input in the next step for emscripten to keep alive

# Step 4: make and dist other extensions
# SAVE_PATH=$PATH
# PATH=$PATH:$INSTALL_FOLDER/bin
# emmake make PGLITE_CFLAGS=${PGLITE_CFLAGS} OPTFLAGS="" PORTNAME=emscripten -C pglite/other_extensions -j || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten -j -C pglite/other_extensions' ; exit 41; }
# # Step 4.1: special case: make PostGIS
# cd ./pglite/ && ./build-postgis.sh && cd ../
# emmake make PGLITE_CFLAGS=${PGLITE_CFLAGS} OPTFLAGS="" PORTNAME=emscripten -C pglite/other_extensions dist || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten -C pglite/other_extensions dist' ; exit 42; }
# emmake make PGLITE_CFLAGS=${PGLITE_CFLAGS} OPTFLAGS="" PORTNAME=emscripten -C pglite/other_extensions dist-postgis || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten -C pglite/ dist-postgis' ; exit 43; }
# PATH=$SAVE_PATH

# Step 5: get exported functions
emmake make PORTNAME=emscripten -j -C src/backend pglite-exported-functions || { echo 'emmake make PORTNAME=emscripten -j -C src/backend pglite-exported-functions' ; exit 51; }

# Step 5.1: ProcessInterrupts is wrapped (-Wl,--wrap, see pglitec_launch.c),
# which leaves no symbol of that name to export. The extensions call it too
# (CHECK_FOR_INTERRUPTS): export the wrapper, the frontend gives it to them
# under the name they ask for (see instantiateWasm in pglite-utils).
sed -i 's/^_ProcessInterrupts$/___wrap_ProcessInterrupts/' /install/pglite/exported_functions.txt

# Step 6: make and install pglite
PGROOT=/pglite
# PG_IMPORTS_DIR=$PGROOT/imports
PGPRELOAD="\
--preload-file $(pwd)/pglite/static/PGPASSFILE@/home/postgres/.pgpass \
--preload-file $(pwd)/pglite/static/empty@/pglite/bin/initdb \
--preload-file $(pwd)/pglite/static/empty@/pglite/bin/pg_dump \
--preload-file $(pwd)/pglite/static/empty@/pglite/bin/postgres \
--preload-file $PGROOT/share/postgresql@/pglite/share/postgresql \
--preload-file $PGROOT/lib/postgresql@/pglite/lib/postgresql \
--preload-file $(pwd)/pglite/static/password@/pglite/password \
--preload-file $(pwd)/pglite/static/empty@/pglite/pgstdin \
--preload-file $(pwd)/pglite/static/empty@/pglite/pgstdout \
--preload-file $(pwd)/pglite/static/locale-a@/pglite/locale-a"

PGLITE_EXPORTED_RUNTIME_METHODS="MEMFS,IDBFS,FS,PROXYFS,PIPEFS,setValue,getValue,UTF8ToString,stringToNewUTF8,stringToUTF8OnStack,addFunction,removeFunction,callMain,ENV,wasmTable,GOT"

# -sDYLINK_DEBUG=2 use this for debugging missing exported symbols (ex when an extension calls a pgcore function that hasn't been exported)
POSTGRES_PGLITE_FLAGS="\
-sSTACK_SIZE=8MB \
-sINITIAL_MEMORY=128MB \
-sMAXIMUM_MEMORY=4GB \
-sIMPORTED_MEMORY=1 \
-sSHARED_MEMORY=1 \
-sEXPORTED_RUNTIME_METHODS=$PGLITE_EXPORTED_RUNTIME_METHODS \
-sEXPORTED_FUNCTIONS=@/install/pglite/exported_functions.txt \
$PGPRELOAD \
-lnodefs.js -lidbfs.js \
-Wl,--wrap=postmaster_child_launch -Wl,--wrap=find_other_exec -Wl,--wrap=sbrk \
-Wl,--wrap=ProcessInterrupts -Wl,--wrap=setitimer \
-Wl,--wrap=sem_init -Wl,--wrap=sem_destroy -Wl,--wrap=sem_wait -Wl,--wrap=sem_trywait -Wl,--wrap=sem_post \
--post-js $(pwd)/pglite/src/js/post-js-hacks.js"

# Building pglite itself needs to be the last step because of the PRELOAD_FILES parameter (a list of files and folders) need to be available.
POSTGRES_PGLITE_FLAGS="$PGLITE_CFLAGS $POSTGRES_PGLITE_FLAGS" emmake make PORTNAME=emscripten -C src/backend/ -j pglite || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten -j -C pglite' ; exit 61; }
emmake make PORTNAME=emscripten -C src/backend/ install-pglite || { echo 'emmake make PORTNAME=emscripten -C src/backend/ install-pglite' ; exit 62; }
