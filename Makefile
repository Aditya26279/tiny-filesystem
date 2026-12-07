CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic

.PHONY: all test clean
all: tinyfs

tinyfs: tinyfs.c
	$(PKG_CONFIG) --exists fuse3
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -std=c11 $$( $(PKG_CONFIG) --cflags fuse3 ) -o $@ $< $(LDFLAGS) $$( $(PKG_CONFIG) --libs fuse3 ) $(LDLIBS)

test: tinyfs
	bash smoke-test.sh

clean:
	$(RM) tinyfs
