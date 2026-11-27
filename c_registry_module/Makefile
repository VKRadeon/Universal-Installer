# c_registry_module\Makefile - same flags and targets as build.bat.
#
#   make          build the static library and the self-test runner
#   make test     build and run the self-tests
#   make clean    remove build artefacts
#
# CC can be overridden: make CC=/c/VSS/mingw64/bin/gcc.exe

CC ?= gcc
AR ?= ar
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -pedantic -O2 -DUNICODE -D_UNICODE \
          -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -I.
LIBS = -ladvapi32 -lshell32

OBJS = build/win_reg_core.o build/win_reg_parse.o build/win_reg_overlay.o \
       build/win_reg_elevate.o

all: build/test_runner.exe

build:
	mkdir -p build

build/win_reg_core.o: win_reg_core.c win_reg_core.h win_reg_parse.h | build
	$(CC) $(CFLAGS) -c win_reg_core.c -o $@

build/win_reg_parse.o: win_reg_parse.c win_reg_core.h win_reg_parse.h | build
	$(CC) $(CFLAGS) -c win_reg_parse.c -o $@

build/win_reg_overlay.o: win_reg_overlay.c win_reg_core.h win_reg_parse.h | build
	$(CC) $(CFLAGS) -c win_reg_overlay.c -o $@

build/win_reg_elevate.o: win_reg_elevate.c win_reg_core.h win_reg_parse.h | build
	$(CC) $(CFLAGS) -c win_reg_elevate.c -o $@

build/libwin_reg_core.a: $(OBJS)
	$(AR) rcs $@ $(OBJS)

build/test_runner.exe: test_runner.c build/libwin_reg_core.a
	$(CC) $(CFLAGS) -municode test_runner.c build/libwin_reg_core.a $(LIBS) -o $@

test: build/test_runner.exe
	build/test_runner.exe

clean:
	rm -rf build

.PHONY: all test clean
