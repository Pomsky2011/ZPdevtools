# ZeroPoint text terminal example (include/zeropoint/zp_text.h): a 32 x 12 terminal with per-cell colour, cursor, escape codes and scrollback.
#
#   make              # build/term.zpb with zpcc, signed with the dev key
#   make CC=dos       # the same with def88186cc (use BUILD=build-dos to keep both)
#   make EXTRA=-DSTATIC_TEST   # a fixed screen with no cursor and no animation: what tests/terminal/run.sh checks pixel for pixel
#   make run          # zeropoint_sdl build/term.zpb
#
# ZPDEV is the toolchain checkout (executables/, include/, lib/, scripts/, ucode/, llvm_compiler/, c_compiler/, all built). Needs python3 with Pillow.
ZPDEV  ?= ../..
BIN     = $(ZPDEV)/executables
CC     ?= zpcc
EMU    ?= $(firstword $(wildcard $(ZPDEV)/../ZeroPoint/build/bin/zeropoint_sdl) zeropoint_sdl)
BUILD  ?= build
EXTRA  ?=
GAME   ?= term
FONT   ?= $(ZPDEV)/game-template/assets/font.png

# The colour pairs the font is baked with: palette index of the foreground : of the background, in main.c's pairs_init order. ANSI colour n sits at
# palette index n + 1 (0-7) or n + 9 (8-15): white 8, red 2, green 3, yellow 4, cyan 7, black 1, bright white 24.
PAIRS  = 8:1,2:1,3:1,4:1,7:1,1:8,24:2,1:3,8:0,4:0

CPU_BASE    = 0x1000
LAYERS_BASE = 0x100000
FONT_BASE   = 0x110000
WIDTHS_BASE = 0x120000
TEXT_BASE   = 0x130000

ifeq ($(CC),dos)
  COMPILE = $(ZPDEV)/c_compiler/def88186cc -DZP_CC_DOS
else
  COMPILE = $(ZPDEV)/llvm_compiler/zpcc
endif

all: $(BUILD)/$(GAME).zpb

$(BUILD)/layers.bin: $(ZPDEV)/ucode/layers/gen_layers.py
	mkdir -p $(BUILD)
	python3 $< -o $(BUILD)/layers.raw > /dev/null
	python3 -c "d=open('$(BUILD)/layers.raw','rb').read(); d+=bytes(-len(d)%256); open('$@','wb').write(d); open('$(BUILD)/pages.txt','w').write(str(len(d)//256))"

$(BUILD)/font.bin $(BUILD)/widths.bin $(BUILD)/font.h: $(FONT) $(ZPDEV)/scripts/mkfont.py
	python3 $(ZPDEV)/scripts/mkfont.py $(FONT) --pairs $(PAIRS) -o $(BUILD)

$(BUILD)/text.bin $(BUILD)/text.h $(BUILD)/expected.json: demo_text.py
	python3 demo_text.py $(BUILD)

$(BUILD)/main.asm: src/main.c $(BUILD)/font.h $(BUILD)/text.h $(BUILD)/layers.bin $(wildcard $(ZPDEV)/include/zeropoint/*.h)
	$(COMPILE) $(EXTRA) -DLAYERS_PAGES=$$(cat $(BUILD)/pages.txt) -I $(ZPDEV)/include -I $(BUILD) src/main.c -o $@

$(BUILD)/$(GAME).asm: $(BUILD)/main.asm
	printf '.org $(CPU_BASE)\n.include "$(abspath $(ZPDEV))/lib/crt0_entry.asm"\n.include "$(abspath $<)"\n.include "$(abspath $(ZPDEV))/lib/zp_mmio.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_cop.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_long.asm"\n' > $@

$(BUILD)/$(GAME).bin: $(BUILD)/$(GAME).asm
	$(BIN)/cpuasm $< $@

$(BUILD)/$(GAME).elf: $(BUILD)/$(GAME).bin $(BUILD)/layers.bin $(BUILD)/font.bin $(BUILD)/widths.bin $(BUILD)/text.bin
	$(BIN)/zplink -o $@ --cpu $(BUILD)/$(GAME).bin@$(CPU_BASE) --ppu $(BUILD)/layers.bin@$(LAYERS_BASE) --data $(BUILD)/font.bin@$(FONT_BASE) --data $(BUILD)/widths.bin@$(WIDTHS_BASE) --data $(BUILD)/text.bin@$(TEXT_BASE) --entry $(CPU_BASE)

$(BUILD)/$(GAME).zpb: $(BUILD)/$(GAME).elf
	$(BIN)/zpbuild $< -o $@ --title "ZP TERMINAL" --dev ZP --codesize $$(python3 -c "import os; print(($(CPU_BASE) + os.path.getsize('$(BUILD)/$(GAME).bin') + 255) // 256 * 256)") --trailer 2

run: $(BUILD)/$(GAME).zpb
	$(EMU) $<

clean:
	rm -rf $(BUILD)

.PHONY: all run clean
