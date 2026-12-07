obj-m += ov32b40.o haotian_front_cam_dtbo.o

KDIR ?= /lib/modules/$(shell uname -r)/build
DTC  ?= dtc

all: haotian_front_cam_dtbo_blob.h
	$(MAKE) -C $(KDIR) M=$(CURDIR) KDIR=$(KDIR) modules

haotian_front_cam_dtbo_blob.h: haotian-front-cam.dts
	$(DTC) -I dts -O dtb -o haotian-front-cam.dtbo haotian-front-cam.dts
	python3 -c 'd=open("haotian-front-cam.dtbo","rb").read(); \
		open("$@","w").write("/* Auto-generated from haotian-front-cam.dts */\n" \
		"static const u8 haotian_front_cam_dtbo_data[] = {\n" + \
		"\n".join("\t" + ", ".join(f"0x{b:02x}" for b in d[i:i+12]) + "," for i in range(0,len(d),12)) + \
		"\n};\n")'
	rm -f haotian-front-cam.dtbo

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) KDIR=$(KDIR) clean
