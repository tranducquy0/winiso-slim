CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L
LDFLAGS ?=
UDFREAD_AVAILABLE := $(shell $(PKG_CONFIG) --exists libudfread 2>/dev/null && echo yes)
ifeq ($(UDFREAD_AVAILABLE),yes)
CFLAGS += -DHAVE_LIBUDFREAD $(shell $(PKG_CONFIG) --cflags libudfread)
UDFREAD_LIBDIR := $(shell $(PKG_CONFIG) --variable=libdir libudfread)
UDFREAD_STATIC_LIB := $(wildcard $(UDFREAD_LIBDIR)/libudfread.a)
ifeq ($(UDFREAD_STATIC_LIB),)
UDFREAD_LIBS := $(shell $(PKG_CONFIG) --libs libudfread)
else
UDFREAD_LIBS := $(UDFREAD_STATIC_LIB)
endif
endif

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

.PHONY: all clean install
all: winiso-slim

winiso-slim: src/main.c src/win10_profile.c src/bundle.c src/udf_image.c include/win10_profile.h include/bundle.h include/udf_image.h
	$(CC) $(CFLAGS) -Iinclude src/main.c src/win10_profile.c src/bundle.c src/udf_image.c -o $@ $(LDFLAGS) $(UDFREAD_LIBS)

install: winiso-slim
	install -Dm755 winiso-slim $(DESTDIR)$(BINDIR)/winiso-slim

clean:
	rm -f winiso-slim
