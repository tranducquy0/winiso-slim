CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L
LDFLAGS ?=

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

.PHONY: all clean install
all: winiso-slim

winiso-slim: src/main.c src/win10_profile.c src/bundle.c include/win10_profile.h include/bundle.h
	$(CC) $(CFLAGS) -Iinclude src/main.c src/win10_profile.c src/bundle.c -o $@ $(LDFLAGS)

install: winiso-slim
	install -Dm755 winiso-slim $(DESTDIR)$(BINDIR)/winiso-slim

clean:
	rm -f winiso-slim
