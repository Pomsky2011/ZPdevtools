; zp_mmio.asm - libzp bus accessors: zp_peek8 / zp_poke8.
;
; These are the single hardware-touch primitives the C SDK builds on
; (zp_dma.h, zp_ppu.h, zp_apu.h, zp_timer.h all reduce to peek8/poke8).  They
; reach any bank the SDK uses - RAM ($80), APU window ($A0), PPU window ($B0),
; and I/O ($D8) - with the DEF88186 absolute-long indexed store/load.
;
; Calling convention (shared zpcc / def88186cc ABI, 16-bit mode):
;   zp_poke8(addr, value): A = addr low 16, X = addr high 16 (bank in low byte),
;                          Y = value.  No return.
;   zp_peek8(addr)       : A = addr low 16, X = addr high 16.  Returns byte in A.
;
; Both are true byte accesses (the store/load is done with 8-bit A): a 16-bit STA here wrote a second byte, which
; for the I/O registers (the DMA config stream advances an index per write) corrupted the hardware state.
;
; Assemble standalone:  cpuasm zp_mmio.asm zp_mmio.bin
; (Or .include it into the program so the labels resolve at link time.)

; ---------------------------------------------------------------------------
; void zp_poke8(zpaddr addr, zpu8 value)
; ---------------------------------------------------------------------------
zp_poke8:
        PHA                     ; save offset (addr low 16)
        TXA                     ; A = addr high 16 (bank in low byte)
        SEP #$20                ; 8-bit A for the bank compare
        CMP #$D8                ; I/O bank?
        BEQ __poke_io
        CMP #$B0                ; PPU window?
        BEQ __poke_ppu
        CMP #$A0                ; APU window?
        BEQ __poke_apu
        CMP #$80                ; RAM?
        BEQ __poke_ram
        REP #$20                ; unknown/ROM bank: drop the write
        PLA
        RTS
__poke_io:
        REP #$20
        PLA                     ; A = offset
        TAX                     ; X = index
        TYA                     ; A = value
        SEP #$20                ; byte store
        STA $D80000,X
        REP #$20
        RTS
__poke_ppu:
        REP #$20
        PLA
        TAX
        TYA
        SEP #$20
        STA $B00000,X
        REP #$20
        RTS
__poke_apu:
        REP #$20
        PLA
        TAX
        TYA
        SEP #$20
        STA $A00000,X
        REP #$20
        RTS
__poke_ram:
        REP #$20
        PLA
        TAX
        TYA
        SEP #$20
        STA $800000,X
        REP #$20
        RTS

; ---------------------------------------------------------------------------
; zpu8 zp_peek8(zpaddr addr)  -> byte in A (upper byte zero)
; ---------------------------------------------------------------------------
zp_peek8:
        PHA
        TXA
        SEP #$20
        CMP #$D8
        BEQ __peek_io
        CMP #$B0
        BEQ __peek_ppu
        CMP #$A0
        BEQ __peek_apu
        CMP #$80
        BEQ __peek_ram
        REP #$20                ; ROM ($00) / unknown -> read from bank $00
        PLA
        TAX
        SEP #$20
        LDA $000000,X
        BRA __peek_done
__peek_io:
        REP #$20
        PLA
        TAX
        SEP #$20
        LDA $D80000,X
        BRA __peek_done
__peek_ppu:
        REP #$20
        PLA
        TAX
        SEP #$20
        LDA $B00000,X
        BRA __peek_done
__peek_apu:
        REP #$20
        PLA
        TAX
        SEP #$20
        LDA $A00000,X
        BRA __peek_done
__peek_ram:
        REP #$20
        PLA
        TAX
        SEP #$20
        LDA $800000,X
__peek_done:
        REP #$20
        AND #$00FF              ; the hidden high byte is whatever A held: return a clean byte
        RTS

; ---------------------------------------------------------------------------
; void zp_ppu_poke16(unsigned off, unsigned value)  /  unsigned zp_ppu_peek16(unsigned off)
;
; A whole word of the PPU window ($B0:off) in one instruction: the PPU ports are words, and a program that launches
; a few hundred PPU draws a frame (zp_draw.h) cannot afford two zp_poke8 calls, each with a bank compare chain and 32-bit
; address arithmetic, for every one.  A = off, X = value (the first two words of arguments); the peek returns in A.
; 16-bit mode, like everything here: the store and the load touch two consecutive PPU addresses, low byte first.
; ---------------------------------------------------------------------------
zp_ppu_poke16:
        TAY                     ; Y = off
        TXA                     ; A = value
        TYX                     ; X = off
        STA $B00000,X
        RTS

zp_ppu_peek16:
        TAX                     ; X = off
        LDA $B00000,X
        RTS
