PKGDIR ?= ..
L4DIR ?= $(PKGDIR)/../../../l4mk
TARGET = rt-loop
SRC_CC = main.cc gpio.cc
DEFINES += $(if $(filter omap3_am33xx,$(PLATFORM_TYPE)),-DTURINGOS_BBB)
REQUIRES_LIBS = libstdc++ l4re l4re_c l4util libpthread libio-vbus
include $(L4DIR)/mk/prog.mk
