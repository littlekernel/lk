# Included by engine.mk after every module's rules.mk, so GFX_FORMATS holds what every module
# asked for. A display driver adds the format it hands out (GFX_FORMATS += RGB_x888); if no
# module names one, or one names ALL, every format is built. Each format named here defines
# GFX_FORMAT_ENABLE_<FORMAT> in config.h, upper cased (RGB_x888 -> GFX_FORMAT_ENABLE_RGB_X888).
# ARGB_8888 and RGB_x888 share their code, so either one builds both.

GFX_ALL_FORMATS := RGB_565 RGB_332 RGB_2220 ARGB_8888 RGB_x888 MONO_1 MONO

GFX_UNKNOWN_FORMATS := $(filter-out ALL $(GFX_ALL_FORMATS),$(GFX_FORMATS))
ifneq ($(GFX_UNKNOWN_FORMATS),)
$(error GFX_FORMATS has unknown format(s) $(GFX_UNKNOWN_FORMATS); known: $(GFX_ALL_FORMATS))
endif

ifneq ($(GFX_FORMATS),)
ifeq ($(filter ALL,$(GFX_FORMATS)),)
GFX_BUILT_FORMATS := $(sort $(GFX_FORMATS))
endif
endif
GFX_BUILT_FORMATS ?= $(GFX_ALL_FORMATS)

$(info GFX_FORMATS = $(GFX_BUILT_FORMATS))
GLOBAL_DEFINES += $(addsuffix =1,$(addprefix GFX_FORMAT_ENABLE_,$(GFX_BUILT_FORMATS)))
