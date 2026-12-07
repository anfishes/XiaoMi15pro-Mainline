CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -fPIC -shared
LDFLAGS ?= -ldl -lm -lpthread

TARGET = libhaotian-steinerd-tcs3720.so

all: $(TARGET)

$(TARGET): haotian_steinerd_tcs3720.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)
	strip --strip-unneeded $@

install: $(TARGET)
	install -Dm755 $(TARGET) /usr/local/lib/$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all install clean
