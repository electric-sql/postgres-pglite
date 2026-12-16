# libpglitec.a: the libc overrides of PGlite (see pglitec.c).
#
# The single-process build needs pglitec.c only. The multi-process build
# (build-pglite-multi.sh) passes MULTI=1 to add the files that emulate what
# an operating system does for several processes (see pglitec_multi.h).

SRCS = pglitec.c
ifeq ($(MULTI),1)
SRCS += pglitec_multi_kernel.c pglitec_multi_signal.c pglitec_multi_io.c \
        pglitec_multi_heap.c pglitec_multi_sem.c
endif
OBJS = $(SRCS:.c=.o)
LIB  = libpglitec.a

all: $(LIB)

$(LIB): $(OBJS)
	rm -f $@
	$(AR) rcs $@ $^

%.o: %.c $(wildcard *.h)
	$(CC) $(CFLAGS) -static -fpic -o $@ -c $<

clean:
	rm -f *.o $(LIB)

.PHONY: all clean
