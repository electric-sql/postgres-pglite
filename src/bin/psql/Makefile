#-------------------------------------------------------------------------
#
# Makefile for src/bin/psql
#
# Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 1994, Regents of the University of California
#
# src/bin/psql/Makefile
#
#-------------------------------------------------------------------------

PGFILEDESC = "psql - the PostgreSQL interactive terminal"
PGAPPICON=win32

subdir = src/bin/psql
top_builddir = ../../..
include $(top_builddir)/src/Makefile.global

# make this available to TAP test scripts
export with_readline

REFDOCDIR= $(top_srcdir)/doc/src/sgml/ref

override CPPFLAGS := -I. -I$(srcdir) -I$(libpq_srcdir) $(CPPFLAGS)
LDFLAGS_INTERNAL += -L$(top_builddir)/src/fe_utils -lpgfeutils $(libpq_pgport)

OBJS = \
	$(WIN32RES) \
	command.o \
	common.o \
	copy.o \
	crosstabview.o \
	describe.o \
	help.o \
	input.o \
	large_obj.o \
	mainloop.o \
	prompt.o \
	psqlscanslash.o \
	sql_help.o \
	startup.o \
	stringutils.o \
	tab-complete.o \
	variables.o

ifeq ($(PORTNAME), emscripten) # __PGLITE__
# psql blocks while waiting for the server and for user input. ASYNCIFY lets it
# suspend instead, so that the JS event loop can deliver data in the meantime:
# poll() suspends out of the box, fd_read is wrapped by the frontend (see
# packages/psql-websockets), which needs access to the Asyncify object.
PSQL_LDFLAGS_EX = \
	-sASYNCIFY \
	-sASYNCIFY_STACK_SIZE=65536 \
	-sASYNCIFY_IMPORTS=fd_read \
	-sEXPORTED_RUNTIME_METHODS=FS,ENV,callMain,Asyncify \
	-sINCOMING_MODULE_JS_API=instantiateWasm,locateFile,noInitialRun,onAbort,onExit,preRun,print,printErr,stderr,stdin,stdout,thisProgram,websocket
# libpq is linked statically, so we don't get the encoding functions that
# libpq.so exports (see USE_PRIVATE_ENCODING_FUNCS in pg_wchar.h). Take them from
# libpgcommon_shlib, which also duplicates the encoding tables of libpgcommon.
PSQL_LDFLAGS_EX += -lpgcommon_shlib -Wl,--allow-multiple-definition
endif


all: psql

psql: $(OBJS) | submake-libpq submake-libpgport submake-libpgfeutils
	$(CC) $(CFLAGS) $(OBJS) $(LDFLAGS) $(LDFLAGS_EX) $(LIBS) $(PSQL_LDFLAGS_EX) -o $@$(X)

help.o: sql_help.h

# See notes in src/backend/parser/Makefile about the following two rules
sql_help.c: sql_help.h
	touch $@

sql_help.h: create_help.pl $(wildcard $(REFDOCDIR)/*.sgml)
	$(PERL) $< --docdir $(REFDOCDIR) --basename $*

psqlscanslash.c: FLEXFLAGS = -Cfe -p -p
psqlscanslash.c: FLEX_NO_BACKUP=yes

tab-complete.c: gen_tabcomplete.pl tab-complete.in.c
	$(PERL) $^ --outfile $@

install: all installdirs
	$(INSTALL_PROGRAM) psql$(X) '$(DESTDIR)$(bindir)/psql$(X)'
ifeq ($(PORTNAME), emscripten) # __PGLITE__
	$(INSTALL_PROGRAM) psql.wasm '$(DESTDIR)$(bindir)/psql.wasm'
endif
	$(INSTALL_DATA) $(srcdir)/psqlrc.sample '$(DESTDIR)$(datadir)/psqlrc.sample'

installdirs:
	$(MKDIR_P) '$(DESTDIR)$(bindir)' '$(DESTDIR)$(datadir)'

uninstall:
	rm -f '$(DESTDIR)$(bindir)/psql$(X)' '$(DESTDIR)$(datadir)/psqlrc.sample'
ifeq ($(PORTNAME), emscripten) # __PGLITE__
	rm -f '$(DESTDIR)$(bindir)/psql.wasm'
endif

clean distclean:
	rm -f psql$(X) $(OBJS) lex.backup
ifeq ($(PORTNAME), emscripten) # __PGLITE__
	rm -f psql.wasm
endif
	rm -rf tmp_check
	rm -f sql_help.h sql_help.c psqlscanslash.c tab-complete.c

check:
	$(prove_check)

installcheck:
	$(prove_installcheck)
