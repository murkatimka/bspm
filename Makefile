CC := clang
CFLAGS := -std=c17 -O3 -Wall -Wextra
FRAMEWORKS := -framework ApplicationServices -framework CoreFoundation -framework CoreGraphics

.PHONY: all test clean

all: bspm bspc

bspm: bspm.o tree.o ax.o
	$(CC) $(CFLAGS) $^ -o $@ $(FRAMEWORKS)

bspc: bspc.o
	$(CC) $(CFLAGS) $^ -o $@

bspm.o: bspm.c tree.h ax.h
	$(CC) $(CFLAGS) -c bspm.c -o $@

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
	rm -f bspm bspc test_tree *.o
