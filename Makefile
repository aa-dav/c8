# C8 compiler build and portable test driver.
#
# Linux:        make && make test
# Windows:      run make from an environment that provides sh (w64devkit,
#               MSYS2, Git Bash, ...).  The bundled toolchain and sjasmplus
#               are used automatically when present.

SHELL := sh
SH ?= sh

BUILD ?= build

ifeq ($(OS),Windows_NT)
    EXE := .exe
    W64BIN := $(subst \,/,$(CURDIR))/.tools/w64devkit/bin
    ifneq (,$(wildcard $(W64BIN)/g++.exe))
        ifeq ($(origin CXX),default)
            CXX := $(W64BIN)/g++.exe
        endif
        ifeq ($(origin CC),default)
            CC := $(W64BIN)/gcc.exe
        endif
        export PATH := $(W64BIN):$(PATH)
    endif
    ifneq (,$(wildcard $(W64BIN)/sh.exe))
        SH := $(W64BIN)/sh.exe
        SHELL := $(SH)
    endif
    SJASMPLUS ?= .tools/sjasmplus/sjasmplus-1.24.1.win
else
    EXE :=
    CXX ?= g++
    CC ?= gcc
    SJASMPLUS ?= sjasmplus
endif

CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
CFLAGS ?= -O2

# Accept SJASMPLUS as a folder, an executable, or a bare command name.
SJASM ?= $(if $(wildcard $(SJASMPLUS)/sjasmplus$(EXE)),$(SJASMPLUS)/sjasmplus$(EXE),$(if $(wildcard $(SJASMPLUS)),$(SJASMPLUS),$(shell command -v $(SJASMPLUS) 2>/dev/null || command -v sjasmplus 2>/dev/null)))

C8C := $(BUILD)/c8c$(EXE)
RUNZ80 := $(BUILD)/runz80$(EXE)
TAPCHECK := $(BUILD)/tapcheck$(EXE)

# Paths are passed to examples/Makefile relative to examples/ when possible,
# so the same Makefile works with native, MSYS and Linux make path styles.
ifneq (,$(filter /% %:%,$(BUILD)))
    EXAMPLE_OUT := $(BUILD)
else
    EXAMPLE_OUT := ../$(BUILD)
endif
ifneq (,$(filter /% %:%,$(SJASMPLUS)))
    SJASMPLUS_EXAMPLES := $(SJASMPLUS)
else ifneq (,$(wildcard $(SJASMPLUS)))
    SJASMPLUS_EXAMPLES := ../$(SJASMPLUS)
else
    SJASMPLUS_EXAMPLES := $(SJASMPLUS)
endif

SOURCE_FILES := \
    src/lexer.cpp \
    src/parser.cpp \
    src/types.cpp \
    src/sema.cpp \
    src/codegen.cpp \
    src/ir.cpp \
    src/opt.cpp \
    src/main.cpp
HEADER_FILES := $(wildcard src/*.h)

Z80_DIR := .tools/z80
Z80_SOURCES := $(Z80_DIR)/z80.c $(Z80_DIR)/runz80.cpp

export BUILD EXE RUNZ80 SJASM SJASMPLUS TAPCHECK

.PHONY: all c8c harness test clean examples hello snake mword game help

all: c8c

c8c: $(C8C)

harness: $(RUNZ80)

test: all harness $(TAPCHECK)
	$(SH) tests/run_tests.sh -Compare
	$(SH) tests/run_tests.sh -Compare -O2
	$(SH) tests/check_ix.sh
	$(SH) tests/check_cache.sh
	$(SH) tests/check_ir.sh
	$(SH) tests/check_sign.sh
	$(SH) tests/check_compare.sh
	$(SH) tests/check_args.sh
	$(SH) tests/check_asm.sh
	$(SH) tests/check_opt.sh
	$(SH) tests/check_cse.sh
	$(SH) tests/check_macros.sh
	$(SH) tests/check_tap.sh
	$(SH) tests/check_drop.sh

EXAMPLE_MAKE = $(MAKE) -C examples OUT="$(EXAMPLE_OUT)" SJASMPLUS="$(SJASMPLUS_EXAMPLES)"

examples: $(C8C)
	$(EXAMPLE_MAKE)

hello: $(C8C)
	$(EXAMPLE_MAKE) hello

snake: $(C8C)
	$(EXAMPLE_MAKE) snake

mword: $(C8C)
	$(EXAMPLE_MAKE) mword

game: $(C8C)
	$(EXAMPLE_MAKE) game

clean:
	rm -rf $(BUILD)

help:
	@echo "make              build c8c"
	@echo "make harness      build the runz80 test harness"
	@echo "make test         build everything and run all checks"
	@echo "make examples     assemble all examples (-s, -O -s, -O2 -s)"
	@echo "make clean        remove $(BUILD)"
	@echo "make SJASMPLUS=.../sjasmplus   override the assembler"

$(BUILD):
	mkdir -p $(BUILD)

$(C8C): $(SOURCE_FILES) $(HEADER_FILES) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $(SOURCE_FILES)

$(RUNZ80): $(Z80_SOURCES) | $(BUILD)
	$(CC) $(CFLAGS) -c $(Z80_DIR)/z80.c -o $(BUILD)/z80.o
	$(CXX) $(CXXFLAGS) -I $(Z80_DIR) -o $@ $(Z80_DIR)/runz80.cpp $(BUILD)/z80.o

$(TAPCHECK): tests/tapcheck.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ tests/tapcheck.cpp
