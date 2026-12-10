#!/bin/bash

### NOTES ###
# $INSTALL_PREFIX is expected to point to the installation folder of various libraries built to wasm (see pglite-builder)
#############

# final output folder
INSTALL_FOLDER=${INSTALL_FOLDER:-"/home/tdr/install/libpglite"}

# build with optimizations by default aka release
PGLITE_CFLAGS="-fpic -fPIC -Wno-declaration-after-statement -Wno-macro-redefined -Wno-unused-function -Wno-missing-prototypes -Wno-incompatible-pointer-types"
if [ "$DEBUG" = true ]
then
    echo "libpglite: building debug version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -g -O0"
else
    echo "libpglite: building release version."
    PGLITE_CFLAGS="$PGLITE_CFLAGS -O2"
    # we shouldn't need to do this, but there's a bug somewhere that prevents a successful build if this is set
    unset DEBUG
fi


# first build pglite-libc object WITHOUT the overriding flags
# pushd pglite/src/pglitec && emcc -g --no-wasm-opt -gsource-map -static -fPIC -o pglitec.o -c pglitec.c && popd
pushd pglite/src/pglitec && gcc $PGLITE_CFLAGS -static -fpic -o pglitec.o -c pglitec.c && popd

# -Dread=pgl_read -Dwrite=pgl_write
PGLITE_CFLAGS="$PGLITE_CFLAGS \
-D__PGLITE__ \
-Dsystem=pgl_system -Dpopen=pgl_popen -Dpclose=pgl_pclose \
-Dgeteuid=pgl_geteuid -Dgetuid=pgl_getuid -Dgetpwuid=pgl_getpwuid \
-Dexit=pgl_exit \
-Dgetc=pgl_getc \
-Dabort=pgl_abort \
-Dmunmap=pgl_munmap \
-Dfcntl=pgl_fcntl \
-Datexit=pgl_atexit \
-Dsocket=pgl_socket -Dsetsockopt=pgl_setsockopt -Dgetsockopt=pgl_getsockopt -Dgetsockname=pgl_getsockname \
-Drecv=pgl_recv -Dsend=pgl_send -Dconnect=pgl_connect \
-Dpoll=pgl_poll \
-Dshmget=pgl_shmget -Dshmat=pgl_shmat -Dshmdt=pgl_shmdt -Dshmctl=pgl_shmctl \
-DWAIT_USE_POLL"
# WAIT_USE_POLL: the frontend "socket" is emulated (see pglitec.c), so epoll cannot be used on it.
# With this, wait event sets go through poll(), which is overridden by pgl_poll.
# -Dlongjmp=pgl_longjmp -Dsiglongjmp=pgl_siglongjmp"
# we don't want to override sigsetjmp and setjmp!
# -Dsigsetjmp=pgl_sigsetjmp -Dsiglongjmp=pgl_siglongjmp \
# -Dsetjmp=pgl_setjmp -Dlongjmp=pgl_longjmp"

echo "pglite: PGLITE_CFLAGS=$PGLITE_CFLAGS"

# run ./configure only if config.status is older than this file
# TODO: we should ALSO check if any of the PGLITE_CFLAGS have changed and trigger a ./configure if they did!!!
REF_FILE="build-libpglite.sh"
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

PGLITE_LDFLAGS=""
PGLITE_LDFLAGS_SL="-shared -Wno-unused-function"

# we define here "all" emscripten flags in order to allow native builds (like libpglite)
PGLITE_LDFLAGS_EX="$(pwd)/pglite/src/pglitec/pglitec.o"

# --with-blocksize=16 
# --disable-largefile 
# --with-blocksize=1 

# --with-includes=$INSTALL_PREFIX/include:$INSTALL_PREFIX/include/libxml2 \
# --with-libraries=$INSTALL_PREFIX/lib \
# --with-uuid=ossp \
# --with-zlib \
# --with-libxml \
# --with-libxslt \
# --with-template=emscripten \
# --with-lz4 \
# --host wasm32-unknown-emscripten \

CONFIGURE_PARAMS="\
--disable-spinlocks \
--without-llvm  \
--without-pam \
--disable-largefile \
--with-openssl=no \
--without-readline \
--prefix=$INSTALL_FOLDER"

# Step 1: configure the project
if [ "$RUN_CONFIGURE" = true ]; then 
    LDFLAGS=$PGLITE_LDFLAGS \
    LDFLAGS_SL=$PGLITE_LDFLAGS_SL \
    LDFLAGS_EX=$PGLITE_LDFLAGS_EX \
    CFLAGS=${PGLITE_CFLAGS} ./configure $CONFIGURE_PARAMS || { echo 'error: configure failed' ; exit 11; }
else
    echo "Warning: configure has not been run because RUN_CONFIGURE=${RUN_CONFIGURE}"
fi

# Step 2: make and install all
make -j || { echo 'error: make -j' ; exit 21; }
make install || { echo 'error: make install' ; exit 23; }

# # Step 3.1: make ported contrib extensions - do not install
# emmake make -C contrib/ -j || { echo 'error: make -C contrib/ -j' ; exit 31; }

# # Step 3.2 pgcrypto - special case
# cd ./pglite && ./build-pgcrypto.sh && cd ../

# # Step 3.3: make dist contrib extensions - this will create an archive for each extension
# PGLITE_WITH_PGCRYPTO=1 emmake make PORTNAME=emscripten -C contrib/ dist || { echo 'error: emmake make PORTNAME=emscripten -C contrib/ dist' ; exit 32; }
# # the above will also create a file with the imports that each extension needs - we pass these as input in the next step for emscripten to keep alive

# # Step 4: make and dist other extensions
# SAVE_PATH=$PATH
# PATH=$PATH:$INSTALL_FOLDER/bin
# emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 PG_CFLAGS="-include limits.h" -C pglite/other_extensions || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 -j -C pglite/other_extensions' ; exit 41; }
# # Step 4.1: special case: make PostGIS
# cd ./pglite/ && ./build-postgis.sh && cd ../
# emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 PG_CFLAGS="-include limits.h" -C pglite/other_extensions dist || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 -C pglite/other_extensions dist' ; exit 42; }
# emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 PG_CFLAGS="-include limits.h" -C pglite/other_extensions dist-postgis || { echo 'emmake make OPTFLAGS="" PORTNAME=emscripten USE_PGXS=1 -C pglite/ dist-postgis' ; exit 43; }
# PATH=$SAVE_PATH

# Step 6: make and install pglite
# PGROOT=/pglite
# PG_IMPORTS_DIR=$PGROOT/imports
# PGPRELOAD="\
# --preload-file $(pwd)/pglite/static/PGPASSFILE@/home/postgres/.pgpass \
# --preload-file $(pwd)/pglite/static/empty@/pglite/bin/initdb \
# --preload-file $(pwd)/pglite/static/empty@/pglite/bin/pg_dump \
# --preload-file $(pwd)/pglite/static/empty@/pglite/bin/postgres \
# --preload-file $PGROOT/share/postgresql@/pglite/share/postgresql \
# --preload-file $PGROOT/lib/postgresql@/pglite/lib/postgresql \
# --preload-file $(pwd)/pglite/static/password@/pglite/password \
# --preload-file $(pwd)/pglite/static/empty@/pglite/pgstdin \
# --preload-file $(pwd)/pglite/static/empty@/pglite/pgstdout \
# --preload-file $(pwd)/pglite/static/locale-a@/pglite/locale-a \
# --preload-file $(pwd)/pglite/static/minimal-icu/76.1@/pglite/icu"

# PGLITE_EXPORTED_RUNTIME_METHODS="NODEFS,MEMFS,IDBFS,FS,PROXYFS,setValue,getValue,UTF8ToString,stringToNewUTF8,stringToUTF8OnStack,addFunction,removeFunction,callMain,ENV,stackSave,stackRestore,HEAPU8"

# -sDYLINK_DEBUG=2 use this for debugging missing exported symbols (ex when an extension calls a pgcore function that hasn't been exported)

# Building pglite itself needs to be the last step because of the PRELOAD_FILES parameter (a list of files and folders) need to be available.
POSTGRES_PGLITE_FLAGS="$PGLITE_CFLAGS" make -C src/backend/ -j libpglite || { echo 'make OPTFLAGS="" -j -C libpglite' ; exit 61; }
make -C src/backend/ install-libpglite || { echo 'error: make -C src/backend/ install-libpglite' ; exit 63; }
