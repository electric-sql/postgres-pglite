SRCS = pglitec.c pglitec_pipe.c pglitec_launch.c pglitec_heap.c pglitec_sem.c pglitec_read.c pglitec_fe.c
OBJS = $(SRCS:.c=.o)
LIB  = libpglitec.a

all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -static -fpic -o $@ -c $<

clean:
	rm -f $(OBJS) $(LIB)

.PHONY: all clean
