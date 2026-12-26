CC ?= gcc
CFLAGS ?= -O2 -D_FORTIFY_SOURCE=0 -shared -fPIC
LIBS ?= -lpthread

all: libmoetier.so

libmoetier.so: src/moetier.c
	$(CC) $(CFLAGS) -o $@ $< $(LIBS)

clean:
	rm -f libmoetier.so
