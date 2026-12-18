ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
HERE := $(ROOT)/tools/xe-timeout-client
XE := $(ROOT)/userspace/BigSurfXe
OUT ?= /tmp/xe-timeout-client

.PHONY: all
all:
	xcrun clang -arch x86_64 -std=c11 -Wall -Wextra -Werror -O2 \
	  -I$(XE)/include -I$(XE)/xetool \
	  $(HERE)/main.c $(HERE)/guard.c $(XE)/xetool/io_fd.c $(XE)/xetool/io_iokit.c \
	  -framework IOKit -framework CoreFoundation -o $(OUT)
