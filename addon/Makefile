KDIR          ?= /path/to/kernel_mt6789
ARCH          ?= arm64
CC            ?= clang
CLANG_TRIPLE  ?= aarch64-linux-gnu-
CROSS_COMPILE ?= aarch64-linux-gnu-
LLVM          ?= 1
LLVM_IAS      ?= 1

obj-m := rock_oc_mt6789.o

EXTRA_CFLAGS := \
	-O2 \
	--target=aarch64-linux-gnu \
	-fno-sanitize=shadow-call-stack \
	-DPR_FMT='"rock_oc_mt6789: "' \
	-Wno-unused-parameter \
	-Wno-unused-variable \
	-Wno-unused-function \
	-Wno-int-to-pointer-cast \
	-Wno-pointer-to-int-cast \
	-Wno-unused-command-line-argument

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) \
		ARCH=$(ARCH) \
		CC=$(CC) \
		CLANG_TRIPLE=$(CLANG_TRIPLE) \
		CROSS_COMPILE=$(CROSS_COMPILE) \
		LLVM=$(LLVM) \
		LLVM_IAS=$(LLVM_IAS) \
		EXTRA_CFLAGS="$(EXTRA_CFLAGS)" \
		modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
