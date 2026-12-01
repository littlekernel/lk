LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_OPTIONS := test

# two implementations, modern and legacy
# legacy implies older hardware, pre pentium, pre pci
CPU ?= modern

MODULE_DEPS += lib/bio
MODULE_DEPS += lib/cbuf
MODULE_DEPS += lib/cmdline
MODULE_DEPS += lib/fixed_point
MODULE_DEPS += lib/term

ifneq ($(CPU),legacy)
MODULE_DEPS += dev/bus/pci/drivers
MODULE_DEPS += lib/acpi
else
# ISA devices, probed at their well known ports by legacy.c
MODULE_DEPS += dev/block/floppy
MODULE_DEPS += dev/block/ide
MODULE_DEPS += lib/gfx
# vga_gfx.c hands out RGB 3:3:2
GFX_FORMATS += RGB_332
endif

MODULE_SRCS += \
    $(LOCAL_DIR)/cmos.c \
    $(LOCAL_DIR)/vga_console.c \
    $(LOCAL_DIR)/debug.c \
    $(LOCAL_DIR)/fb_console.c \
    $(LOCAL_DIR)/hpet.c \
    $(LOCAL_DIR)/interrupts.c \
    $(LOCAL_DIR)/kbd_decode.c \
    $(LOCAL_DIR)/keyboard.c \
    $(LOCAL_DIR)/mp.c \
    $(LOCAL_DIR)/mp-boot.S \
    $(LOCAL_DIR)/pci.c \
    $(LOCAL_DIR)/pic.c \
    $(LOCAL_DIR)/pit.c \
    $(LOCAL_DIR)/platform.c \
    $(LOCAL_DIR)/power.c \
    $(LOCAL_DIR)/timer.c \

ifeq ($(CPU),legacy)
MODULE_SRCS += \
    $(LOCAL_DIR)/et4000.c \
    $(LOCAL_DIR)/legacy.c \
    $(LOCAL_DIR)/vga.c \
    $(LOCAL_DIR)/vga_gfx.c
endif

LK_HEAP_IMPLEMENTATION ?= dlmalloc

GLOBAL_DEFINES += \
	PLATFORM_HAS_DYNAMIC_TIMER=1 \
	PLATFORM_SUPPORTS_PANIC_SHELL=1

# TODO: This probably needs to be different for 32 and 64 bit.
RUST_TARGET := x86_64-llvm
RUST_TARGET_PATH := $(abspath $(LKROOT))/arch/x86/64/x86_64-llvm.json

RUST_CFLAGS := \
    -Ctarget-feature=-sse,-sse2,-sse3,-ssse3,-sse4.1,-sse4.2,-avx,-avx2 \
    -Ctarget-cpu=x86-64 \
    -Ztune-cpu=generic \
    -Cno-redzone=y \
    -Copt-level=2 \
    -Cdebug-assertions=n \
    -Coverflow-checks=y \
    -Ccode-model=kernel \
    -Cforce-frame-pointers=y
    #  -Zdwarf-version=5 -Cdebuginfo=2
    # -Zfunction-return=thunk-extern
    # -Zpatchable-function-entry=16,16

MODULE_WEAK_DEPS += \
	dev/bus/pci \
	dev/virtio \
	lib/minip

include make/module.mk
