PKGDIR ?= ..
L4DIR ?= $(PKGDIR)/../../../l4mk
vpath %.cc $(L4DIR)/pkg/$(CHECK_SOURCE) $(PKGDIR)
SRC_CC += observe.cc
REQUIRES_LIBS += libstdc++ l4re l4re_c l4util l4re-util libpthread
DEFINES += -DTURINGOS_TEST_RECOVERY
CXXFLAGS_main.cc += -finstrument-functions
PRIVATE_INCDIR += $(L4DIR)/pkg/benchmark/rt-recovery
LDFLAGS += --wrap=malloc --wrap=calloc --wrap=realloc --wrap=free
include $(L4DIR)/mk/prog.mk
