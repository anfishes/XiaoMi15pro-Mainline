# Build rules for Haotian DroidLoom container compatibility helpers
#
# - haotian-android-init: static Linux aarch64 binary (built natively on phone or cross-compiled)
# - libhaotian_vk_proxy.so: Android Bionic aarch64 shared library (linked against
#   Android container's /apex/com.android.runtime/lib64/bionic/{libc.so,libdl.so})

CC ?= gcc
CLANG ?= clang
BIONIC_DIR ?= /apex/com.android.runtime/lib64/bionic

all: haotian-android-init

haotian-android-init: haotian_android_init.c
	$(CC) -static -O2 -Wall -Wextra -Werror -o $@ $<

libhaotian_vk_proxy.so: haotian_vk_proxy.c
	$(CLANG) --target=aarch64-linux-android35 -march=armv8.2-a+lse -mno-outline-atomics \
		-fPIC -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -fvisibility=hidden \
		-shared -nostdlib -fuse-ld=lld \
		-Wl,-soname,libhaotian_vk_proxy.so -Wl,-z,now -Wl,-z,relro \
		-Wl,--pack-dyn-relocs=none -Wl,-z,max-page-size=16384 -Wl,--no-undefined \
		-o $@ $< "$(BIONIC_DIR)/libc.so" "$(BIONIC_DIR)/libdl.so"

clean:
	rm -f haotian-android-init libhaotian_vk_proxy.so

.PHONY: all clean
