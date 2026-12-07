obj-m += haotian_sensors.o
ccflags-y += -I$(KDIR)/drivers/gpu/drm/msm -I$(KDIR)/drivers/gpu/drm/msm/adreno -I$(KDIR)/drivers/gpu/drm/msm/disp/dpu1

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) KDIR=$(KDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) KDIR=$(KDIR) clean
