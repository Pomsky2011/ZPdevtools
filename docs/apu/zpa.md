# ZPA: APU Sound Pack and BIOS Sequencer

STATUS: implemented and tested end to end. The pack format and `zpsnd` baker (scripts/zpsnd.py,
zpsnd.md), the assembly engine in the APU BIOS (ZPbootROM apu/internalBIOS/engine.uas, "LLE"),
the emulator's built-in C++ BIOS (ZeroPoint src/apu_hle.cpp, "HLE") and the Boot ROM upload
(ZPbootROM def88186/gen_apu_upload.py) all exist. Tests:
- `python3 scripts/test_zpa_engine.py`: hand-encoded scores (every op, clamping, REP nesting, WAIT,
  long deltas, all 16 channels) through the reference interpreter, the LLE and the HLE; the MMP
  register writes must be identical tick for tick (needs ZeroPoint's build/bin/test_zpa_engine).
- ZeroPoint `build/bin/test_boot_jingle <bootrom.bin> <cart.zpb> [--bios bios_full.bin] [--expect 1|2]`:
  boots the real ZPbootROM with a signed (or tampered) ROM and checks the jingle end to end.
This builds on the MMP/SST behaviour in mmp.md and sst.md (ZeroPoint `tools/test_mmp.cpp`).

## Goal

The CPU Boot ROM starts the APU and uploads a sound pack. The APU BIOS plays it:
thunder, then a charge-up that keeps playing until the CPU reports the signature
check result. At that point the boot music simply stops (all channels silenced) and
the BIOS goes back to waiting for a program, so the cartridge's own APU program can
be loaded and started. There is no release sound and no failure sting. The
electric-guitar riff is deferred: version 1 is thunder + charge-up only (the format
and engine are riff-ready, the notes are not).

Decisions already made:
- The sequencer engine lives in the BIOS (not in the uploaded data).
- The charge-up plays (loops/holds) until the CPU says the verify finished.
- The Boot ROM does NOT wait for the jingle; it hands off as soon as verification
  passes, and a cartridge may replace the APU program immediately.
- The emulator gets a default HLE (high-level-emulated) APU BIOS, used whenever no
  BIOS image is loaded. A real BIOS image (`--apu-bios`) still runs as LLE.

## Constraints that shape it (all from the current core)

- SST holds 12,288 8-bit samples (256 ms at the 48 kHz native rate), so samples
  are stored at low rates and pitched up, with loop points for sustain.
- No hardware envelopes: volume/pitch/pan are changed by the engine as "slides".
- No APU timer: the LLE engine keeps its tick with the mixer instead (see "Engine tick"). The engine tick is
  120 Hz = 4,250,710 / 120 = 35,422.6 APU cycles = exactly 400 mixer samples.
- ARAM $3000-$5FFF is where the BIOS looks for a header and the score (see below). The engine's
  per-channel state is one 256-byte page per channel at $6000-$6FFF (the checksum stops at
  $5FFF, so a score never overlaps it); its globals are in General RAM page $0200; $1000 is the
  CPU mailbox. After the engine ENDs a cartridge program may reuse all of it.
- BIOS space: $8000-$8EFF (the sine table owns $8F00). The handoff code is under 128 bytes; the
  engine takes pages $81-$88 (about 2 KB) plus dispatch tables at $8E00. Jumps carry only an 8-bit
  offset, so the code is split into 256-byte pages and every routine declares its page with
  `.rp`; apuasm refuses a jump into another page (programming-guide.md, "Assembler directives").

## Upload protocol (Boot ROM -> APU)

1. The Boot ROM already halts the APU at init (`APUCTRL = $02`), so the BIOS cannot see a
   half-written pack.
2. After the PPU splash has loaded, `apu_upload` DMAs three blocks from bank $E1 offset $A000
   (right after the 40 KiB PPU payload) into the APU window (bank `$A0`; DMA transfers are
   multiples of 256 bytes, at most 1024): header + score to `$A0:3000`, the STL image to
   `$A0:7000`, the SST image to `$A0:9000`. The header goes in the same block as the score;
   it needs no separate "magic last" write because the APU is halted.
3. It writes `$00` to the mailbox (`$A0:1000`) and `$04` to `APUCTRL` (resume).
4. The BIOS sees the header, checks the checksum, and starts the engine.
5. When verification finishes the Boot ROM writes `$01` (passed) or `$02` (failed) to `$A0:1000`
   (main.def), then continues. On pass it jumps to the cartridge immediately.

Header at `$3000` (extends the existing program header; byte 0 selects the type):

    $3000      magic: $0A = APU program (jump to the entry point, as today)
                      $0B = ZPA score (play it with the BIOS engine)
    $3004-05   $0A: entry point.  $0B: address of the first event (normally $3020)
    $301F      8-bit wrapping sum of $3020-$5FFF (same as today)

The BIOS ZEROES the magic byte as soon as it has accepted a header, before running
anything. Otherwise a program (or the engine) that returns to the BIOS would find the
same valid header and run again forever. It then idles in the existing
`wait_for_header` loop until a new header appears: "loop in the BIOS until a new
program is loaded".

## Pack contents (built offline by a `zpsnd` tool, baked into the Boot ROM)

The tool turns WAV files plus a text score into three ready-to-copy images, so the
Boot ROM needs no parser, only three DMA copies:

    STL image   N entries x 4 bytes, DMA'd to $7000
    SST image   16-byte blocks in the native format (W/Z flags, loop words already
                correct), DMA'd to $9000
    score       the event stream below, DMA'd to $3020

The sound budget (all resident in SST, no streaming needed):
- guitar (deferred with the riff): one note at ~16 kHz, attack plus a ~512-sample
  sustain loop (STL loop word), repitched; a power chord uses two channels
- thunder: a short noise crack plus a low-passed rumble loop with a crossfaded seam
- charge-up: a 64-sample saw/sine cycle with pitch and volume slides on 2-3 detuned
  channels
- total without the guitar: a few thousand samples (the riff will add ~2 KB)

Source samples must be mono, 8-bit signed, resampled by the tool.

## Container (`.zpa`, written by zpsnd)

    +0   "ZPA1"
    +4   u8   tick rate in Hz (v1: 120)
    +5   u8   flags (0)
    +6   u16  STL image size in bytes          (little-endian, like the hardware tables)
    +8   u16  SST image size in bytes
    +10  u16  score size in bytes
    +12  u16  reserved (0)
    +14  u16  reserved (0)
    +16  STL image   (N x 4 bytes; sample addresses are absolute, $9000 + offset)
         SST image   (16-byte blocks)
         score       (bytes for $3020)
         BIOS header (32 bytes for $3000: magic $0B, entry $3020, checksum at $301F over
                      the score zero-padded to $3020-$5FFF)

The Boot ROM copies STL -> $7000, SST -> $9000, score -> $3020, then bytes 1-31 of the
BIOS header -> $3001-$301F, and writes the magic byte ($3000) last of all.

## Score event stream

A score is a sequence of events. Each event is `delta` then `op` then its arguments.

    delta   ticks to wait before this event: 0-127 as one byte; $80|hi, lo = up to
            32,767 ticks (two bytes)
    op      one byte
    args    big-endian 16-bit values; slide deltas are precomputed by the tool, so
            the engine never divides

    op   name        args                        effect
    $00  END         -                           silence all channels, return to the BIOS idle loop
    $01  NOTE        ch, stl, pitch16, vol, pan  cancel slides on ch, set pitch/vol/pan, write STL
                                                 0 then address $7000 + stl*4 (a same-address write
                                                 would not retrigger)
    $02  PITCH       ch, delta16, ticks(u8)      add signed delta16 to the pitch each tick for `ticks` ticks
    $03  VOL         ch, delta16 (8.8), ticks    same, on volume (8.8 fixed point, clamped 0-255)
    $04  PAN         ch, delta16 (8.8), ticks    same, on pan
    $05  OFF         ch                          write STL address 0 (stop; also ends a one-shot early)
    $06  SET         ch, pitch16, vol, pan       change values without retriggering; cancels slides on ch
    $07  POST        byte                        write byte to the status register $1800
    $08  NOP         -                           do nothing (gives slides time to finish before a label)
    $0A  NOTEB       ch, stl, pitch16, vol, pan, bank   NOTE, and select audio ROM bank `bank` (0-17) in the APU's bank register ($0080)
                                                 right before the STL write that starts the note (revision 18; see "Audio ROM")
    $10  MARK        -                           loop target for REP (nest depth 4)
    $11  REP         count                       jump back to the matching MARK `count` times
    $12  JUMP        off16                       jump to a score offset (infinite loops)
    $13  JZ          off16                       jump if the mailbox byte ($1000) == 0
    $14  JEQ         val, off16                  jump if the mailbox byte == val
    $15  WAIT        -                           stall until the mailbox byte is non-zero
    $16  LOOP        window, addr16              jump to `addr16` ($D000-$FFFF) of audio ROM window `window`. Only in a score
                                                 streamed from the audio ROM; anywhere else it is END (see "Audio ROM")

The looping ops are what keep the charge-up playing for as long as verification takes
(about 4 s for a small ROM, longer for a big one):

    ; intro
    NOTE thunder crack ...  ; NOTE rumble loop ...
    ; charge-up: ramp up once, then hold at the top
    PITCH/VOL slides ... (rising over ~1.5 s)
    HOLD: ... a short held segment (slow shimmer slides) ...
        JZ   HOLD           ; mailbox still 0: keep charging
        END                 ; any result (1 or 2): stop the music, back to the BIOS idle loop

The ramp plays once; only the hold segment repeats, so the charge-up never restarts
from the bottom while it waits. (If you would rather have the whole sweep repeat, put
the label before the ramp instead; it is one label's difference in the score.)

A jump is only checked at event boundaries, so the loop point is musically clean.

### Audio ROM

A sample can live in the cartridge's audio ROM ([sst.md](sst.md) "Audio ROM"): its STL entry's `start` is `$D000` plus its offset in its bank's window, and the score plays it with
`NOTEB` instead of `NOTE`. `NOTEB` is a NOTE that also carries the bank. The engine writes the bank to `$0080` immediately before the STL write that starts the note, in the same pass, so
several notes of different banks in one tick each start under their own bank (the mixer latches the bank when the channel starts). A plain NOTE writes no bank; a `NOTEB` that is stopped
(OFF) or replaced by a plain NOTE before its start writes none either. The trace lines `tNNNN bank  B` show the writes. The pack carries the windows after its BIOS header (the word at
header `+12` is the window count, 12 KiB each) for the host that builds the cartridge; the cartridge itself carries them as audio ROM (`zpbuild --arom`).

**A score in the audio ROM.** A score too long for `$3020-$5FFF` is streamed from the audio ROM instead: the BIOS header's entry point is `$D000`, and byte `n` of the score is byte
`n % 12288` of window `n / 12288`. The engine selects window 0 before the first read, the next window the moment its pointer runs off `$FFFF`, and the score's window again at the start
of every tick (a `NOTEB` may have left a sample bank selected). While a score plays the engine owns `$0080`: it writes the register only when the bank it wants differs from the one it
last selected, so nothing else should write it. Such a score has no MARK, REP, JUMP, JZ or JEQ (WAIT is fine); it loops with `LOOP`, which names its target by window and address. In a `.zps` it is the `audioscore` directive; in a pack it
is flags bit 0, with a score size of 0 and the score as the first windows. The BIOS still checksums `$3020-$5FFF`, so a loader must leave that area zero for the pack's header to match.
Without an audio ROM none of this exists, and `$0A` is an unknown op (END) in the HLE BIOS, as on revision 17.

Semantics the baker and every engine (LLE, HLE, the zpsnd reference interpreter) share:
- Order within one tick: (1) run every event whose delta has elapsed, (2) advance all
  slides one step, (3) write the channel values to the MMP. So a slide event with
  `ticks = T` produces T steps on the tick it appears and the next T-1 ticks, and the
  channel then holds the final value.
- A jump (JUMP, taken JZ/JEQ, REP) resets the delta counter: the delta of the first event
  at the target counts from the moment of the jump, not from the event before the label.
- Pitch is an integer (no fraction), volume and pan are 8.8 fixed point whose high byte
  is the MMP register. Slides longer than 255 ticks are split into chained events by
  zpsnd. zpsnd tracks each channel's pitch/volume/pan through the score and refuses a
  backward jump whose state differs from the state at the label (put a SET after the
  label), so slide deltas are always computed from known values.
- Time is quantized to ticks (1/120 s); the tool rounds seconds to the nearest tick.
- `scripts/zpsnd.py trace` runs a baked score through a reference interpreter that
  implements exactly these rules and prints the MMP register writes per tick. It is
  the golden trace the BIOS engines are tested against.

## Engine tick (LLE)

Per tick: (1) clear a WAIT if the mailbox is non-zero, then run every event whose delta has
elapsed, (2) for each of the 16 channels advance its pitch/volume/pan slides (16-bit add with
clamping) and write what changed to the MMP (one channel per page, DP walks the pages; STAX with
DP = $00 and a precomputed offset turns a channel into a register address), (3) count the delta
down, bump the tick counter, (4) wait for the end of the tick.

**The tick clock.** The APU has no timer, and a fixed stall (what the engine used to do) makes a tick
as long as the stall plus whatever the tick's work cost, so a busy song ran 1.5-2% slow. The
mixer does keep time, at 48 kHz, and a tick is exactly 400 of its samples. So the engine runs the
**stream port** ([mmp.md](mmp.md)) silent (`VOL` 0, ring = the first 512 bytes of the BIOS,
`SIZE` 256 frames, `PITCH $0200` = one frame per 8 samples): `RDPTR`'s low byte is then a clock that
counts 8-sample steps and wraps by itself, and 50 steps are a tick. A tick ends when `RDPTR` reaches
`$022c`, which then moves 50 on; each look at `RDPTR` also puts the ring's `WRPTR` right behind it, so the
mixer never runs dry (it holds its position with fewer than 3 frames ahead, and a stopped clock could not
wake itself up). A long tick shortens its wait and the next tick starts on time; one that overruns by
more than 127 frames (about 21 ms, 90,000 APU cycles) can look like it has up to 128 to go and waits that
long, and one over about 250 frames (22 ms of work) stops the clock until the engine looks again: time
is lost, never deadlocked. It does not matter how fast the APU runs (fast mode included). (The HLE engine is scheduled by APU cycles and leaves the port alone.) The port is
the engine's while a score plays and `END` gives it back as a reset leaves it, so a cartridge
cannot use the stream port at the same time as the score engine.

Timing (`test_zpa_engine --timing`): the average tick is 35,422.5 APU cycles over Akrillic (54,583 ticks;
the fixed stall averaged 36,074, +1.84%, and an idle tick was 35,605). Ticks *start* on the mixer's grid;
the tick counter is bumped after the tick's work, so the interval between counter changes still moves
with how much work a tick did (up to ~7,000 cycles, one-off event bursts), but it does not add up.

State: tick counter at $0207/$0208 (little-endian; the test harness uses it to attribute writes),
score pointer $0202/3, delta counter $0204/5, WAIT flag $0206, REP stack $0209-$0219 (four
4-byte frames), decoded event arguments $0220-$0227. A channel page ($60 + ch) holds the pitch /
volume / pan values, slide deltas and tick counts, the last values written, the playing and
pending STL address and the MMP offsets (the layout is in the comment above chan_pass in
engine.uas). A score never needs any of this; it is the engine's own workspace.

Event decoding is table-driven: $8E00 (handler low bytes), $8E20 (argument byte counts) and
$8E40 (handler pages) are indexed by op; an unknown op acts as END.

## HLE BIOS (emulator default when no APU BIOS image is loaded)

A native C++ implementation of exactly the BIOS contract above (ZeroPoint src/apu_hle.cpp), so the
jingle plays with no `--apu-bios` file:
- header wait, checksum check, magic-zeroing, and `$0A` program handoff (RP=$80, DP=$30, SP=$0100,
  X/Y = the entry point, as the real BIOS leaves them)
- the engine, ticking on APU cycles at exactly 4,250,710 / 120 (integer arithmetic, no drift)
- the mailbox ($1000) and status ($1800) protocol, and the tick counter at $0207
- the real BIOS's startup time: 589,328 cycles for the header poll and checksum scan, then 8,000
  for the engine's channel setup (constants measured with `test_zpa_engine --timing`)

It is opt-in on a bare `APU` (`enableHLEBios(true)`; unit tests and demos that load code at
$8000 run exactly what they are given) and `System` turns it on unless `loadAPUBios()` /
`--apu-bios` supplies the real image. It only takes over when execution sits at an EMPTY BIOS
entry ($8000), and drops out as soon as anything moves PC elsewhere (a program handoff,
`loadAPUProgram`), so code loaded at $8000 still runs.

The LLE BIOS and the HLE give the same MMP register writes at every tick (tested against the
zpsnd reference); they differ only in cycle-level timing within a tick.

## Boot ROM test plan (implemented: ZeroPoint tools/test_boot_jingle.cpp)

Boots a signed ROM through ZPbootROM on the real core, with the HLE or the assembled BIOS, and
checks: the jingle starts (0.16 s after power-on) and is audible, the engine ticks at 120 Hz right
up to the verify result (the hold loops while the mailbox is 0), the result lands in $A0:1000
(1 for a good signature, 2 for a tampered ROM), every channel is silent within 0.7 s of it (the
hold loop polls the mailbox at its JZ events), the APU is back in the BIOS idle loop, and a
cartridge `$0A` program is then accepted and run. A System "frame" is a 261x4343 raster at the
68 MHz master clock, 1/60 s since core revision 13 (it was 261x340, ~1.3 ms); the test converts through the master clock.

## Open items

- The guitar riff (notes and source audio) is deferred. Thunder source audio and the
  licensing of anything from Freesound before it goes in a public repo (the v1 jingle is
  fully synthesized, so it has none).
- Exact tick rate if 120 Hz turns out too coarse for the riff.
- Streaming of longer samples (reserved op `$20 LOADSEG`, not designed).
- The REP stack is 4 deep in the HLE; the LLE does not bound it (a fifth MARK overruns into
  the next RAM bytes). The baker refuses deeper nesting.
