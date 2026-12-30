CC := clang
CFLAGS := -std=c17 -O3 -Wall -Wextra
OBJCFLAGS := -fobjc-arc -O3 -Wall -Wextra
FRAMEWORKS := -framework ApplicationServices -framework CoreFoundation -framework CoreGraphics -framework AppKit
BAR_FRAMEWORKS := -framework AppKit
CODESIGN_IDENTITY ?= bspm-codesign

BSPM_SRCS := bspm.c tracked.c scratchpad.c state.c ipc.c events.c layout.c park_geom.c parked_ledger.c limbo.c restore_fsm.c
BSPM_OBJS := $(BSPM_SRCS:.c=.o)
BSPM_HDRS := bspm_internal.h tree.h ax.h workspace.h park_geom.h parked_ledger.h limbo.h restore_fsm.h

.PHONY: all test clean

all: bspm bspc bspm-bar

bspm: $(BSPM_OBJS) tree.o ax.o skylight.o workspace.o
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

$(BSPM_OBJS): %.o: %.c $(BSPM_HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

workspace.o: workspace.m workspace.h
	$(CC) $(OBJCFLAGS) -c workspace.m -o $@

ax.o: ax.c ax.h skylight.h workspace.h park_geom.h
	$(CC) $(CFLAGS) -c ax.c -o $@

skylight.o: skylight.c skylight.h
	$(CC) $(CFLAGS) -c skylight.c -o $@

bspc.o: bspc.c
	$(CC) $(CFLAGS) -c bspc.c -o $@

tree.o: tree.c tree.h
	$(CC) $(CFLAGS) -c tree.c -o $@

test_tree: test_tree.c tree.c tree.h
	$(CC) $(CFLAGS) test_tree.c tree.c -o $@

test_park_geom: test_park_geom.c park_geom.c park_geom.h
	$(CC) $(CFLAGS) test_park_geom.c park_geom.c -o $@

test_parked_ledger: test_parked_ledger.c parked_ledger.c parked_ledger.h park_geom.c park_geom.h
	$(CC) $(CFLAGS) test_parked_ledger.c parked_ledger.c park_geom.c -o $@

test_limbo: test_limbo.c limbo.c limbo.h park_geom.c park_geom.h
	$(CC) $(CFLAGS) test_limbo.c limbo.c park_geom.c -o $@

test_restore_fsm: test_restore_fsm.c restore_fsm.c restore_fsm.h
	$(CC) $(CFLAGS) test_restore_fsm.c restore_fsm.c -o $@

test: test_tree test_park_geom test_parked_ledger test_limbo test_restore_fsm
	./test_tree
	./test_park_geom
	./test_parked_ledger
	./test_limbo
	./test_restore_fsm

clean:
	rm -f bspm bspc bspm-bar test_tree test_park_geom test_parked_ledger test_limbo test_restore_fsm *.o
