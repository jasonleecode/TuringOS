PKGDIR ?= ..
L4DIR ?= $(PKGDIR)/../../../l4mk
TARGET = rtmgr-stall
vpath main.cc $(L4DIR)/pkg/rtmgr/server
SRC_CC = main.cc
REQUIRES_LIBS = libstdc++ l4re l4re_c l4util l4re-util
DEFINES += -DTURINGOS_TEST_HANDOFF
include $(L4DIR)/mk/prog.mk
