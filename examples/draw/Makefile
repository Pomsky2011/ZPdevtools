# A scene drawn by the CPU through the PPU's rev 17 engines (include/zeropoint/zp_draw.h).
#
#   make              # build/draw.zpb with zpcc, signed with the dev key
#   make CC=dos       # the same with def88186cc (BUILD=build-dos keeps both)
#   make EXTRA=-DSTATIC_TEST   # the unrotated scene tests/draw/run.sh checks pixel for pixel
#   make run          # zeropoint_sdl build/draw.zpb
ZPDEV  ?= ../..
BIN     = $(ZPDEV)/executables
CC     ?= zpcc
EMU    ?= $(firstword $(wildcard $(ZPDEV)/../ZeroPoint/build/bin/zeropoint_sdl) zeropoint_sdl)
BUILD  ?= build
EXTRA  ?=
GAME   ?= draw
CPU_BASE = 0x1000

ifeq ($(CC),dos)
  COMPILE = $(ZPDEV)/c_compiler/def88186cc -DZP_CC_DOS
else
  COMPILE = $(ZPDEV)/llvm_compiler/zpcc
endif

all: $(BUILD)/$(GAME).zpb

$(BUILD)/main.asm: src/main.c $(wildcard $(ZPDEV)/include/zeropoint/*.h)
	mkdir -p $(BUILD)
	$(COMPILE) $(EXTRA) -I $(ZPDEV)/include src/main.c -o $@

$(BUILD)/$(GAME).asm: $(BUILD)/main.asm
	printf '.org $(CPU_BASE)\n.include "$(abspath $(ZPDEV))/lib/crt0_entry.asm"\n.include "$(abspath $<)"\n.include "$(abspath $(ZPDEV))/lib/zp_mmio.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_cop.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_long.asm"\n' > $@

$(BUILD)/$(GAME).bin: $(BUILD)/$(GAME).asm
	$(BIN)/cpuasm $< $@

# a page of padding as the data segment: the signed code size is rounded up to 256 bytes and must fit inside the image
$(BUILD)/pad.bin:
	mkdir -p $(BUILD)
	head -c 256 /dev/zero > $@

$(BUILD)/$(GAME).elf: $(BUILD)/$(GAME).bin $(BUILD)/pad.bin
	$(BIN)/zplink -o $@ --cpu $(BUILD)/$(GAME).bin@$(CPU_BASE) --data $(BUILD)/pad.bin@0x100000 --entry $(CPU_BASE)

$(BUILD)/$(GAME).zpb: $(BUILD)/$(GAME).elf
	$(BIN)/zpbuild $< -o $@ --title "ZP DRAW" --dev ZP --codesize $$(python3 -c "import os; print(($(CPU_BASE) + os.path.getsize('$(BUILD)/$(GAME).bin') + 255) // 256 * 256)") --trailer 2

run: $(BUILD)/$(GAME).zpb
	$(EMU) $<

clean:
	rm -rf $(BUILD)

.PHONY: all run clean
