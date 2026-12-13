# gmrunner, PC prototype. Independent of the DosAT core build.
#   make -C gmrunner          -> gmrunner/build/gmrunner
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -std=gnu99
SRC := src/data.c src/vm.c src/inst.c src/builtins.c src/draw.c src/main.c
OUT := build/gmrunner

$(OUT): $(SRC) src/gm.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRC) -lm

clean:
	rm -rf build

.PHONY: clean
