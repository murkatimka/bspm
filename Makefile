CC := clang
CFLAGS := -std=c17 -O3 -Wall -Wextra
OBJCFLAGS := -fobjc-arc -O3 -Wall -Wextra
FRAMEWORKS := -framework ApplicationServices -framework CoreFoundation -framework CoreGraphics -framework AppKit
BAR_FRAMEWORKS := -framework AppKit
CODESIGN_IDENTITY ?= bspm-codesign

.PHONY: all test clean

all: bspm bspc bspm-bar

bspm: bspm.o tree.o ax.o workspace.o
	$(CC) $(CFLAGS) $^ -o $@ $(FRAMEWORKS)
	@if security find-identity -v -p codesigning 2>/dev/null | grep -Fq '"$(CODESIGN_IDENTITY)"'; then \
		codesign --force --sign "$(CODESIGN_IDENTITY)" --identifier "com.local.bspm" $@; \
	else \
		echo "Note: codesign identity '$(CODESIGN_IDENTITY)' not found; skipping signing."; \
	fi

bspc: bspc.o
	$(CC) $(CFLAGS) $^ -o $@

bspm-bar: bspm_bar.m
	$(CC) $(OBJCFLAGS) bspm_bar.m -o $@ $(BAR_FRAMEWORKS)

bspm.o: bspm.c tree.h ax.h workspace.h
	$(CC) $(CFLAGS) -c bspm.c -o $@

workspace.o: workspace.m workspace.h
	$(CC) $(OBJCFLAGS) -c workspace.m -o $@

ax.o: ax.c ax.h
	$(CC) $(CFLAGS) -c ax.c -o $@

bspc.o: bspc.c
	$(CC) $(CFLAGS) -c bspc.c -o $@

tree.o: tree.c tree.h
	$(CC) $(CFLAGS) -c tree.c -o $@

test_tree: test_tree.c tree.c tree.h
	$(CC) $(CFLAGS) test_tree.c tree.c -o $@

test: test_tree
	./test_tree

clean:
	rm -f bspm bspc bspm-bar test_tree *.o
