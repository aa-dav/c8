# Build every examples/*.c8 in three variants into the top-level build directory:
#   <name>.*       -s
#   <name>-O.*     -O -s
#   <name>-O2.*    -O2 -s
#
# Run from the repository root:  make examples
# Or directly:                   make -C examples

SHELL := sh
SH ?= sh

ifeq ($(OS),Windows_NT)
    EXE := .exe
    ifneq (,$(wildcard ../.tools/w64devkit/bin/sh.exe))
        SH := ../.tools/w64devkit/bin/sh.exe
        SHELL := $(SH)
    endif
    SJASMPLUS ?= ../.tools/sjasmplus/sjasmplus-1.24.1.win
else
    EXE :=
    SJASMPLUS ?= sjasmplus
endif

OUT ?= ../build
C8C ?= $(OUT)/c8c$(EXE)

SOURCES := $(sort $(wildcard *.c8))
NAMES := $(basename $(SOURCES))
PLAIN_BINS := $(addprefix $(OUT)/,$(addsuffix .bin,$(NAMES)))
OPT_BINS := $(addprefix $(OUT)/,$(addsuffix -O.bin,$(NAMES)))
OPT2_BINS := $(addprefix $(OUT)/,$(addsuffix -O2.bin,$(NAMES)))
ALL_BINS := $(PLAIN_BINS) $(OPT_BINS) $(OPT2_BINS)
EXAMPLE_ARTIFACTS := $(foreach b,$(ALL_BINS),$(b) $(b:.bin=.asm) $(b:.bin=.tap))

export SJASMPLUS

.PHONY: all examples $(NAMES) clean help

all: $(PLAIN_BINS) $(OPT_BINS) $(OPT2_BINS)

examples: all

clean:
	rm -f $(EXAMPLE_ARTIFACTS)

help:
	@echo "make -C examples              build all examples in all variants"
	@echo "make -C examples hello        build one example in all variants"
	@echo "outputs: $(OUT)/<name>.bin, $(OUT)/<name>-O.bin, $(OUT)/<name>-O2.bin"

$(OUT):
	mkdir -p $(OUT)

$(C8C):
	$(MAKE) -C .. c8c

$(PLAIN_BINS): $(OUT)/%.bin: %.c8 $(C8C) | $(OUT)
	$(C8C) -s -C $< -o $(OUT)/$*.asm

$(OPT_BINS): $(OUT)/%-O.bin: %.c8 $(C8C) | $(OUT)
	$(C8C) -O -s -C $< -o $(OUT)/$*-O.asm

$(OPT2_BINS): $(OUT)/%-O2.bin: %.c8 $(C8C) | $(OUT)
	$(C8C) -O2 -s -C $< -o $(OUT)/$*-O2.asm

# The prototype game embeds the generated resource tables.
$(OUT)/game.bin $(OUT)/game-O.bin $(OUT)/game-O2.bin: resources.inc

$(NAMES): %: $(OUT)/%.bin $(OUT)/%-O.bin $(OUT)/%-O2.bin
