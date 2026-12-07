CC ?= gcc
CFLAGS ?= -O2 -fPIC -Wall -Wextra -Werror
LDFLAGS ?= -shared -ldl -lm -lpthread

all: libhaotian-denial-ime.so

libhaotian-denial-ime.so: haotian_denial_ime.c
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

clean:
	rm -f libhaotian-denial-ime.so

.PHONY: all clean
