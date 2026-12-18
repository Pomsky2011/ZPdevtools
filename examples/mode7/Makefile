# Mode 7 on the PPU's rev 17 draw engines (src/main.c, docs/sdk/mode7.md): a spinning plane and a perspective floor, the ground a PNG through png2zp.
#
#   make              # build/mode7.zpb with zpcc, signed with the dev key
#   make run          # zeropoint_sdl build/mode7.zpb
#   make ASSETS=dir   # take assets.json and the PNG from another directory (tests/mode7/run.sh does)
#   make EXTRA="-DSTATIC_TEST -DSCENE=1"   # the pinned scene the test checks
#   make EXTRA=-DCPU_FLOOR                 # the floor launched by the CPU (rows grouped by scale) instead of the PPU microcode (every scanline)
# zpcc only: the floor does its arithmetic in 32 bits and a def88186cc image would not fit. Needs python3 with Pillow.
ZPDEV  ?= ../..
BIN     = $(ZPDEV)/executables
EMU    ?= $(firstword $(wildcard $(ZPDEV)/../ZeroPoint/build/bin/zeropoint_sdl) zeropoint_sdl)
BUILD  ?= build
ASSETS ?= assets
EXTRA  ?=
GAME   ?= mode7
CPU_BASE    = 0x8000
ASSETS_BASE = 0x110000
UCODE_BASE  = 0x100000

all: $(BUILD)/$(GAME).zpb

# the floor microcode (ucode/floor/gen_floor.py): padded to whole 256-byte pages, which is what the Boot ROM's PPU load copies; floor_layout.h says where its tables are
$(BUILD)/floor.bin $(BUILD)/floor_layout.h: $(ZPDEV)/ucode/floor/gen_floor.py
	mkdir -p $(BUILD)
	python3 $< -o $(BUILD)/floor_raw.bin --header $(BUILD)/floor_layout.h > /dev/null
	python3 -c "d=open('$(BUILD)/floor_raw.bin','rb').read(); d+=bytes(-len(d)%256); open('$(BUILD)/floor.bin','wb').write(d); open('$(BUILD)/pages.txt','w').write(str(len(d)//256))"

$(BUILD)/assets.bin $(BUILD)/assets.h: $(ASSETS)/assets.json $(filter-out $(ASSETS)/assets.json,$(wildcard $(ASSETS)/*)) $(ZPDEV)/scripts/png2zp.py
	python3 $(ZPDEV)/scripts/png2zp.py $(ASSETS)/assets.json -o $(BUILD) --rom-base $(ASSETS_BASE)

$(BUILD)/main.asm: src/main.c $(BUILD)/assets.h $(BUILD)/floor.bin $(wildcard $(ZPDEV)/include/zeropoint/*.h)
	$(ZPDEV)/llvm_compiler/zpcc $(EXTRA) -DFLOOR_PAGES=$$(cat $(BUILD)/pages.txt) -I $(ZPDEV)/include -I $(BUILD) src/main.c -o $@

$(BUILD)/$(GAME).asm: $(BUILD)/main.asm
	printf '.org $(CPU_BASE)\n.include "$(abspath $(ZPDEV))/lib/crt0_entry.asm"\n.include "$(abspath $<)"\n.include "$(abspath $(ZPDEV))/lib/zp_mmio.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_cop.asm"\n.include "$(abspath $(ZPDEV))/lib/zp_long.asm"\n' > $@

$(BUILD)/$(GAME).bin: $(BUILD)/$(GAME).asm
	$(BIN)/cpuasm $< $@

$(BUILD)/$(GAME).elf: $(BUILD)/$(GAME).bin $(BUILD)/assets.bin $(BUILD)/floor.bin
	$(BIN)/zplink -o $@ --cpu $(BUILD)/$(GAME).bin@$(CPU_BASE) --ppu $(BUILD)/floor.bin@$(UCODE_BASE) --data $(BUILD)/assets.bin@$(ASSETS_BASE) --entry $(CPU_BASE)

$(BUILD)/$(GAME).zpb: $(BUILD)/$(GAME).elf
	$(BIN)/zpbuild $< -o $@ --title "ZP MODE7" --dev ZP --codesize $$(python3 -c "import os; print(($(CPU_BASE) + os.path.getsize('$(BUILD)/$(GAME).bin') + 255) // 256 * 256)") --trailer 2

run: $(BUILD)/$(GAME).zpb
	$(EMU) $<

clean:
	rm -rf $(BUILD)

.PHONY: all run clean
