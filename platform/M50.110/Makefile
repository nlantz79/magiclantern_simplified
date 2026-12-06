MODEL = M50
FW_VERSION = 110

TOP_DIR = ../..

AUTOEXEC_BASE = 0x800000
FIR_BASE = 0x800120

#CANON_FIR  = CCF19110.FIR
#UPDATE_NAME_FIR = D_M50110.FIR
FIRMWARE_ID     = 0x00000412
MAIN_FIRMWARE_ADDR = 0xE0040000

# user_mem_start from cstart struct. Align to 0x10 up
RESTARTSTART = 0xdc870

# Cortex A9, binaries loaded as Thumb
CFLAGS_PLATFORM = -mthumb -mlong-calls

# CRX (lossless CR3) probe code: off by default. It pushed the image over a 64 KB
# boundary (bss moved 0x120000 -> 0x130000, 64 KB more reserved memory) in the
# build that did not boot. Build with `make CRX=1` to include it.
ifeq ($(CRX),1)
CFLAGS_PLATFORM += -DM50_WITH_CRX
endif
PLATFORM_ARCH = armv7-a

ML_BOOT_OBJ = boot-d678.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/function_overrides.o $(BUILD_DIR)/raw_probe.o $(BUILD_DIR)/edmac-d8.o

include ../Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/cam_complete
