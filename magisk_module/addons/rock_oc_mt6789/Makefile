# Rock OC MT6789 — standalone kernel module build
# Usage: make -C <kernel_src> M=$PWD modules

obj-m := rock_oc_mt6789.o
# optional: split build (uncomment if you split into 3 files)
# rock_oc_mt6789-y := core.o gpu.o cpu.o

ccflags-y += -O2 -Wextra -Wno-unused-parameter
ccflags-y += -DPR_FMT='"rock_oc_mt6789: "'

KERNEL_SRC ?= /path/to/kernel_mt6789

all:
	$(MAKE) -C $(KERNEL_SRC) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(CURDIR) clean

# cross (example POCO M5 — aarch64, clang)
# CROSS_COMPILE=aarch64-linux-gnu- CC=clang make KERNEL_SRC=~/kernel
