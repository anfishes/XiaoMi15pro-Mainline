CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -fPIC
LDFLAGS ?= -shared -ldl -lpthread

all: libhaotian-dmail-nr5g.so

libhaotian-dmail-nr5g.so: haotian_dmail_nr5g.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

install: libhaotian-dmail-nr5g.so
	install -Dm755 libhaotian-dmail-nr5g.so $(DESTDIR)/usr/local/lib/libhaotian-dmail-nr5g.so

clean:
	rm -f libhaotian-dmail-nr5g.so

.PHONY: all install clean
