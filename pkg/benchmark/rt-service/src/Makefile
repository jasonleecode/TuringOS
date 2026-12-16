PKGDIR ?= ..
L4DIR ?= $(PKGDIR)/../../../l4mk
TARGET = rt-service
SRC_CC = main.cc schedule.cc handoff.cc
REQUIRES_LIBS = libstdc++ l4re l4re_c l4util libpthread rt-pthread devfs
include $(L4DIR)/mk/prog.mk
CPPFLAGS += -D_GNU_SOURCE
