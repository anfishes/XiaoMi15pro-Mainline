CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
LDFLAGS ?= -lsystemd

all: haotian-power-profilesd

haotian-power-profilesd: haotian_power_profiles.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f haotian-power-profilesd
