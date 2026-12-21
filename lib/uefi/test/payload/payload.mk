# The UEFI application that ../payload_tests.cpp loads, to call lib/uefi's services
# the way their users do. UEFI_TEST_PAYLOAD is the image, or empty if it is not built.
#
# It is PE/COFF, which the kernel's ELF toolchain does not produce, so it is built
# with clang and lld-link whatever compiles the kernel. They are taken from the first
# directory that has both: the kernel's compiler's when that is clang, the one of the
# clang on the path, then those a Debian or Ubuntu package installed, newest first.
# Set UEFI_PAYLOAD_LLVM_BINDIR to name the directory, or to nothing to leave the
# payload and its test out.

UEFI_PAYLOAD_DIR := $(GET_LOCAL_DIR)

ifeq ($(origin UEFI_PAYLOAD_LLVM_BINDIR),undefined)
UEFI_PAYLOAD_LLVM_BINDIR := $(firstword $(foreach d,$(CLANG_BINDIR) \
    $(patsubst %/,%,$(dir $(realpath $(shell which clang 2>/dev/null)))) \
    $(shell ls -d /usr/lib/llvm-*/bin 2>/dev/null | sort -rV),\
    $(if $(and $(wildcard $(d)/clang),$(wildcard $(d)/lld-link)),$(d))))
endif

ifeq ($(UEFI_PAYLOAD_LLVM_BINDIR),)
UEFI_TEST_PAYLOAD :=
$(info $(UEFI_PAYLOAD_DIR): no clang with lld-link, leaving out the UEFI test payload)
else
UEFI_TEST_PAYLOAD := $(call TOBUILDDIR,$(UEFI_PAYLOAD_DIR)/payload.efi)
UEFI_PAYLOAD_CC := $(UEFI_PAYLOAD_LLVM_BINDIR)/clang
UEFI_PAYLOAD_LD := $(UEFI_PAYLOAD_LLVM_BINDIR)/lld-link

UEFI_PAYLOAD_SRCS := $(wildcard $(UEFI_PAYLOAD_DIR)/*.cpp)
UEFI_PAYLOAD_OBJS := $(call TOBUILDDIR,$(UEFI_PAYLOAD_SRCS:%=%.o))

# aarch64 is the one machine the loader takes. The windows-gnu environment is the one
# where a 64 bit enumerator stays 64 bit, which the EFI_STATUS_* values need:
# payload.h has the check.
UEFI_PAYLOAD_CXXFLAGS := --target=aarch64-unknown-windows-gnu -std=c++17 -O2 \
    -ffreestanding -fno-exceptions -fno-rtti -nostdinc++ \
    -fno-stack-protector -mno-stack-arg-probe \
    -Wall -Wextra $(if $(filter true,$(call TOBOOL,$(WERROR))),-Werror) \
    -DGBL_EFI_DISABLE_CPP_ENUMS=1 -I$(UEFI_PAYLOAD_DIR)/../../include

$(UEFI_PAYLOAD_OBJS): $(BUILDDIR)/%.cpp.o: %.cpp $(UEFI_PAYLOAD_DIR)/payload.mk
	@$(MKDIR)
	$(info compiling $<)
	$(NOECHO)$(UEFI_PAYLOAD_CC) $(UEFI_PAYLOAD_CXXFLAGS) -c $< -MD -MP -MT $@ -MF $(@:%o=%d) -o $@

# 64K is the largest page the kernel is built with, and the loader gives each section
# pages of its own. -driver only quiets lld-link, which expects -align from a driver.
$(UEFI_TEST_PAYLOAD): $(UEFI_PAYLOAD_OBJS)
	@$(MKDIR)
	$(info linking $@)
	$(NOECHO)$(UEFI_PAYLOAD_LD) -subsystem:efi_application -entry:efi_main -nodefaultlib \
	    -align:65536 -driver -out:$@ $^

-include $(UEFI_PAYLOAD_OBJS:%o=%d)
GENERATED += $(UEFI_TEST_PAYLOAD) $(UEFI_PAYLOAD_OBJS) $(UEFI_PAYLOAD_OBJS:%o=%d)
endif
