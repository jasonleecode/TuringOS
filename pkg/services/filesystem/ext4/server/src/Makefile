PKGDIR		?= ../..
L4DIR		?= $(PKGDIR)/../..

TARGET		= ext4fs
SRC_CC		= main.cc ram_blockdev.cc ext4_ns.cc ext4_file_svr.cc
ifeq ($(CONFIG_PLATFORM_TYPE),omap3_am33xx)
SRC_CC += bbb_blockdev.cc
DEFINES += -DBBB_STORAGE
else
SRC_CC += virtio_blockdev.cc
endif

CONTRIB   := $(SRC_DIR)/../../contrib

PRIVATE_INCDIR := $(CONTRIB)/include

# Use ext4_config.h defaults; no cmake-generated config needed
CPPFLAGS += -DCONFIG_USE_DEFAULT_CFG=1

REQUIRES_LIBS = liblwext4 l4virtio libio-vbus cxx_libc_io cxx_io libstdc++ l4util libsigma0 libgcc libgcc_eh

include $(L4DIR)/mk/prog.mk
