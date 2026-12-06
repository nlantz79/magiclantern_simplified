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

# CRX (lossless CR3) probe code: off by default. Root cause of the boot hang of
# 5601aa78f / the first CRX variant: the image crossed 0x120000, the 64 KB-aligned
# MMU space pushed bss to 0x130000, ML reserved 0x9c090 B and Canon's user_mem had
# only 0x78890 left (< MINIMUM_USER_MEM_LEFT 0x80010) -> boot-d678.c "not enough
# user mem" -> while(1). `make CRX=1` includes the probe and splits bss around the
# MMU space (-DM50_BSS_SPLIT) so the reservation stays at the old size.
ifeq ($(CRX),1)
CFLAGS_PLATFORM += -DM50_WITH_CRX
# v23 trace probe patches ROM in different 64 KB ranges; pool pages are never given back by unpatch, so keep one spare beyond the HW pack hook (E054) and algsmgr (E024): v27 ran out after a REC test
CFLAGS_PLATFORM += -DM50_MMU_EXTRA_PAGES=2
SPLIT = 1
endif
# SPLIT=1: bss split around the 64 KB-aligned MMU space (see src/magiclantern.lds.S)
ifeq ($(SPLIT),1)
CFLAGS_PLATFORM += -DM50_BSS_SPLIT
endif
PLATFORM_ARCH = armv7-a

ML_BOOT_OBJ = boot-d678.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/function_overrides.o $(BUILD_DIR)/raw_probe.o $(BUILD_DIR)/edmac-d8.o

include ../Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/cam_complete
