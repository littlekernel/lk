LOCAL_DIR := $(GET_LOCAL_DIR)

MODULE := $(LOCAL_DIR)

MODULE_DEPS := \
	lib/heap \
	lib/io

# <stdatomic.h> maps _Atomic(T) onto std::atomic<T> for C++
MODULE_DEPS += lib/libcpp

MODULE_SRCS += \
	$(LOCAL_DIR)/abort.c \
	$(LOCAL_DIR)/atexit.c \
	$(LOCAL_DIR)/atoi.c \
	$(LOCAL_DIR)/bsearch.c \
	$(LOCAL_DIR)/ctype.c \
	$(LOCAL_DIR)/compiler_rt.c \
	$(LOCAL_DIR)/eabi.c \
	$(LOCAL_DIR)/errno.c \
	$(LOCAL_DIR)/printf.c \
	$(LOCAL_DIR)/printf_helpers.c \
	$(LOCAL_DIR)/qsort.c \
	$(LOCAL_DIR)/rand.c \
	$(LOCAL_DIR)/stdio.c \
	$(LOCAL_DIR)/strtol.c \
	$(LOCAL_DIR)/strtoll.c \

# Software fallbacks for 64-bit divide/mod and ARM EABI helper routines that
# libgcc normally provides. Only build them when no usable libgcc was found
# for this toolchain/multilib combination -- linking them unconditionally
# would let their weak definitions satisfy the reference before the linker
# ever reaches libgcc.a on the link line, silently replacing libgcc's
# optimized routines with a much slower fallback. See LIBGCC resolution in
# engine.mk.
ifeq ($(wildcard $(LIBGCC)),)
MODULE_SRCS += $(LOCAL_DIR)/compiler_rt_divmod.c
ifeq ($(ARCH),arm)
MODULE_SRCS += $(LOCAL_DIR)/eabi_libgcc_fallback.c
endif
endif

MODULE_FLOAT_SRCS += \
	$(LOCAL_DIR)/printf_float.c \
	$(LOCAL_DIR)/atof.c \

MODULE_COMPILEFLAGS += -fno-builtin

MODULE_OPTIONS := extra_warnings test

include $(LOCAL_DIR)/string/rules.mk

MODULE_WEAK_DEPS += lib/fs

include make/module.mk
