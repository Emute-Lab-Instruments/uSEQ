# I/O expander modules for the VCV module

Status: plan in progress, written 2026-12-06/07. Nothing here is built yet.
Code references are to branch `vcv-plugin` as of that date.

**Current direction (2026-12-07):** follow the hardware expander ring (see
"Hardware expander ring" below): each VCV expander runs its own engine and
code is routed to the module that owns the output. This replaces the
single-engine design in "Engine changes" and "Expander design", which is kept
below as background.

## Decisions (2026-12-07)

1. **Definitions:** `define` and `defn` run on all modules.
2. **References:** any module can read all inputs (the main module's and any
   expander's).
3. **Addressing:** each expander's address range (e.g. `a9`-`a16`) is set
   using code.
4. **First expander:** 8 CV outputs, like the uSeqMini8o
   (`~/Documents/docsRepos/research/EmuteLabInstruments/machines/uSeqMini8o`):
   8 HP, 8 bipolar CV outputs (delta-sigma into a 2-stage NE5532 filter,
   +/-12 V output stage; four on an "audio" filter, four on a "cv" filter),
   one LED per output (four bi-colour).
5. **Errors:** compile errors on an expander propagate back through the main
   module to the editor.
6. **Link speed:** start at 1 Mbaud (~18,000 value updates/s for the whole
   ring).
7. **Frame rates:** the suggested combination (share code by default;
   timestamped fixed-rate streaming for values that can't be recomputed;
   gates as timed edges; fixed playback delay, starting at 2 ms).
8. **VCV placement:** expanders can sit on both sides of the main module.
9. **Poly jacks:** not for now.
10. **Maximum:** 4 expanders for now.

### What the decisions imply

- **Inputs travel round the ring.** Since any module can read any input,
  every input is shared: gates as timed edges, CV inputs as timestamped
  values at the fixed network rate. Budget at 1 Mbaud and 500 Hz: hardware
  main (2 CV in) ~1,000 values/s (~6%); VCV main (8 CV in) ~4,000 values/s
  (~22%). Mini8o expanders add no inputs.
- **Definitions are broadcast** round the ring as text; each module compiles
  them itself, and errors come back to the main module.
- **Routing:** the main module needs to know each expander's address range
  to send `(a9 ...)` to the right module; with code-set ranges, the ring
  must also report or confirm them.
- **VCV ring order:** with expanders on both sides, the VCV ring order needs
  a rule, e.g. left to right along the row starting from the main module and
  wrapping. Since addresses come from code, order only affects hop count.
- **VCV expander:** 8 CV outputs with LEDs, copying the Mini8o, bipolar.

## Goal

Add more inputs and outputs to the uSEQ-VCV module with expander modules,
8 jacks each, in four types:

| Type | Names | Main module has |
|---|---|---|
| Gate in | `in9`, `in10`, ... | `in1`-`in8` |
| CV in | `ain9`, `ain10`, ... | `ain1`-`ain8` |
| CV out | `a9`, `a10`, ... | `a1`-`a8` |
| Gate out | `d9`, `d10`, ... | `d1`-`d8` |

Several of each type should be possible, e.g. 5 CV-out expanders
(`a9`-`a48`) and 3 gate-in expanders (`in9`-`in32`).

## Hardware expander ring (drives the design)

The hardware is getting expander modules in a **serial ring**. They will:

- **synchronise time** (clocks drift little; a sync message every bar or less
  is enough), and
- **run code on the module that owns an output**: evaluating `(a9 bar)` on
  the main module sends that text to the module with output `a9`, which
  compiles and runs it.

The VCV plugin doesn't have to work the same way internally, but it should
**behave** the same way.

### Why match the hardware's behaviour

- **Same code, same result.** With one engine in VCV, `(a9 (half depth))`
  could use anything the main module knows. On the ring it only works if
  `half` and `depth` exist on the expander that owns `a9`. A single-engine
  VCV would accept code that fails or differs on hardware.
- **VCV as a test bed.** If the ring's routing ("which module owns `a9`, send
  it this form") is written as plain C++ like `firmware/serial_protocol*`, the
  plugin can compile the same code, so routing and sync rules can be built
  and tested in Rack before the hardware exists.
- **One shape for the editor.** The editor talks to the main module, which
  lists its expanders in `hello.modules` and forwards code. No special case
  for VCV.
- **Cheap in VCV.** Several engines per process already work (two uSEQ
  modules run side by side today; `GraphBuilder`'s process-wide tables are
  guarded by `compileMutex()` in `UseqHost.cpp`). Rack modules share the
  sample clock, so there's no drift: expanders can take the main module's
  time exactly each frame, or run the real sync message every bar to
  exercise that code.

### What changes from the single-engine design

- **No longer needed:** the 64-per-kind slot expansion in one engine and the
  shared block of output values.
- **Still worth fixing:** the fixed `Sample hw_inputs[32]` arrays in
  `cold_eval.cpp` (latent bug, only bites if an engine gets more than 32
  input slots).
- **Still needed:**
  - Names `a9` and up: at least in the router, and in each expander's engine
    if expanders use the global names rather than mapping them to local
    `a1`-`a8`.
  - Expander addressing that copies the hardware's (banks, ring position or
    stored address; see questions).
  - Adjacent row, linked LED, per-expander patch saving, expanders listed to
    the editor.
- **Up for question:** the four single-type expanders. A gate-in-only
  expander running its own engine has no outputs to drive; its inputs only
  help if other modules can read them, which on hardware means sending input
  values around the ring. VCV expanders should probably copy the hardware
  expanders' jack layouts instead.

### Sketch of the VCV version

- Each expander module owns a `UseqHost`-style engine for its own jacks.
- The main module runs the shared ring router: a form for an output it
  doesn't own goes to the expander that owns it; definitions go wherever the
  hardware rules say (see questions).
- Time: expanders take the main module's time each frame (exact), with the
  hardware's sync message available as an option for testing.
- Diagnostics and eval results from expanders return through the main module
  to the editor.
- Each expander saves its own forms in the patch (or the main module saves
  all, keyed by expander), matching what the hardware does with flash.

### Questions about the hardware ring (answered 2026-12-07, see Decisions)

1. **Definitions:** is a `define` or `defn` on the main module sent to every
   module, or must it be sent to each one?
2. **References between modules:** can `a9`'s code read `ain1` (an input on
   the main module), `in9` on another expander, or the current value of
   `a1`? Or only its own module's jacks?
3. **Numbering:** does ring position decide an expander's names (first
   expander = `a9`-`a16`), or does each expander have a stored address?
4. **Expander jacks:** what does a hardware expander have (e.g. 8 CV out plus
   some gate in/out)? VCV expanders would copy it.
5. **Errors and saving:** do compile errors on an expander come back to the
   editor through the main module? Does each module save its own code to
   flash?

## Ring link: ELI2350 serial capacity and frame rates

Hardware expanders use the ELI2350 board
(`~/Documents/docsRepos/research/EmuteLabInstruments/machines/ELI2350`,
RP2350). The ring sends on **uart0 TX (GPIO0) via CN2** and receives on
**uart1 RX (GPIO21) via CN3** (confirmed by the user and by the schematic,
2026-12-07). CN2 and CN3 are 2-pin JST ZH (1.5 mm) connectors: one signal
wire plus, presumably, ground per hop. Plain 3.3 V signals, no line drivers on
the core or Dock boards. uart0 RX (GPIO1) and uart1 TX (GPIO20) are not on
any connector.

So the ring is **one-way**: each module hears only the module before it and
talks only to the module after it. A message to the module just before you
goes all the way round the ring (n-1 hops), and replies to the main module
(eval results, diagnostics) travel on round to it.

### Capacity (estimates)

- RP2350 UART limit is about 9 Mbaud on paper (clock/16). For a bare 3.3 V
  signal over a short ZH lead, **1-3 Mbaud** is a realistic target; higher
  needs careful wiring or line drivers. Lead length and the firmware's actual
  RP2350 clock setup haven't been checked.
- 10 bits per byte (8N1): 100-300 kB/s per link, per direction.
- **A ring shares one link's capacity across all modules**: a value every
  module can see passes through every link, so the whole ring's shared
  traffic must fit in one link, however many modules there are.
- Assuming ~5 bytes per shared value (1-byte id + 4-byte float, packed into
  packets with a few bytes of header and checksum):

| Baud rate | Value updates/s, whole ring | e.g. at 1 kHz | e.g. at 200 Hz |
|---|---|---|---|
| 1 Mbaud | ~18,000 | ~16 values | ~90 values |
| 3 Mbaud | ~55,000 | ~50 values | ~250 values |

- **Delay per hop:** passing bytes on as they arrive (interrupt or DMA) adds
  tens of us per hop. Passing them on from the main loop adds up to one loop
  period of that module, which is much worse and depends on load.
- **Sending code:** a 200-byte form takes ~2 ms at 1 Mbaud; split it into
  chunks so it doesn't hold up live values.
- **Time sync** every bar is negligible traffic.
- **No second ring:** with 2-pin connectors there's no spare wire for a
  ring running the opposite way. Doubling capacity or halving hops would
  need a board change.

### Modules running at different frame rates

1. **Latest value wins:** receiver keeps the last value and reads it at its
   own rate. Simplest; fast-moving values come out stepped and jittery.
2. **Timestamped values, smoothed by the receiver:** time is synced, so each
   value carries the time it was computed and the receiver interpolates to
   its own frame time. Smooth, costs about one sender frame of delay.
3. **Fixed network rate:** every module sends shared values at one common
   rate tied to synced time (e.g. 500 Hz), whatever its own frame rate.
   Predictable bandwidth, independent of load.
4. **Gates as timed edges:** send "rose at time t", not a stream of 0/1. The
   receiver switches at exactly t plus a small fixed delay. Accurate whatever
   the frame rates, almost no bandwidth.
5. **Share the code instead of the value:** uSEQ signals are functions of
   time, so each module can run the same definition of anything
   deterministic (`(sin bar)`, sequences) on synced time. Exact at any frame
   rate, no bandwidth. Only values that can't be recomputed elsewhere need
   streaming: jack inputs, random values, anything using `prev` or feedback.
   Ties in with ring question 1 (are definitions sent to every module?).

**Suggested combination:** share code by default (5); stream only values that
can't be recomputed, at a fixed rate with timestamps (2 + 3); gates as timed
edges (4); every module plays remote values back with the same small fixed
delay (e.g. 2 ms), so all modules agree on what a value was at time t.

### For VCV

The in-process link between VCV modules can imitate a chosen baud rate and
delay, and each module's frame rate is already set from its menu, so these
rules can be tested in Rack under realistic conditions before the hardware
exists.

## Options considered for linking (background)

1. **Rack expander modules next to the main module** (chosen direction).
   Found automatically, safe across threads, LED shows when linked. Must touch
   the main module or another expander. Mirrors the hardware, where the main
   module feeds I2C output expanders.
2. **Poly jacks on the main module** (16 channels each). No linking logic,
   works at any distance, good with poly modules. Max 16 channels per cable,
   no labels unless we make a breakout. Could sit alongside expanders, e.g. an
   optional poly output on each expander.
3. **Linked module anywhere in the rack** (picked from a menu, shared
   memory). Not supported by Rack, fragile across saves, deletes and
   copy-paste. Rejected.
4. **A second independent uSEQ module.** Works today, but it's a separate
   engine, not more I/O. Rejected for this purpose.

## Engine changes for a single engine (superseded by the ring direction)

- **Limit:** suggested 7 expanders per type, giving **64 of each kind**
  (`a1`-`a64`, `d1`-`d64`, `in1`-`in64`, `ain1`-`ain64`). VCV builds only,
  behind a build flag like `USEQ_EXTENDED_INPUTS`; hardware sizes unchanged
  and hardware keeps rejecting the names.
- **Output slots:** `MAX_OUTPUTS` is 42 today (0-23 used: a1-a8, d1-d8,
  s1-s8). Needs about 136. `MAX_OUTPUTS` is also the base for some internal
  context ids (`cold_eval.cpp`, `MAX_OUTPUTS + state_slot`), which shift with
  it.
- **Input slots:** `firmware::MAX_HW_INPUTS` is 32 (0-27 used: hardware
  0-15, in3-in8 at 16-21, ain3-ain8 at 22-27). Needs about 144.
- **Hidden limit:** `cold_eval.cpp` lines ~808 and ~2370 declare
  `Sample hw_inputs[32]` directly. They must use the constant, or one-off
  evaluations read past the end of the array once input slots go past 32.
- **Names:** `signal_engine/output_names.h` and
  `GraphBuilder::resolve_hardware_input()` only read single-digit names.
  They need to accept numbers up to 64.
- **CPU:** measured 0.8 us per frame for 16 busy outputs; ~60 busy outputs
  should still be a few us per 1 kHz frame.

## Expander design for a single engine (partly superseded)

- **Bank numbers (recommended):** each expander shows and stores its bank
  ("bank 2: a9-a16"), set from its menu and saved in the patch. A new
  expander takes the next free bank. Moving modules never renames jacks. Two
  expanders claiming the same bank: the second shows an error LED and stays
  silent. (Alternative rejected for now: numbering by position in the row,
  which renames outputs when modules move.)
- **Data path:** not Rack's hop-by-hop expander messages, which with many
  expanders cost a copy per module per sample and add a sample of delay per
  hop. Instead each expander follows the row to find the main module and
  reads/writes one shared block of values owned by the main module. Values
  must be atomic (Rack runs modules on parallel threads). No per-hop delay,
  cost independent of expander count.
- **Row:** expanders must touch; a gap or unrelated module breaks the row
  from that point. A linked LED on each expander.
- **Panel:** about 4 HP each, one column of 8 jacks with numbers, LEDs on
  outputs (pink CV, blue gate), Myriad style like the main module.

## Plugin, editor and protocol

- **Plugin:** `UseqHost` limits per kind grow from 8; gate edge events
  (`hw-input`) cover all gate inputs; patch save (`outputName()` in
  `UseqHost.cpp`) learns the new names.
- **Editor:** must learn which banks exist (overlaps with plugin phase 1,
  telling the editor the module's jack layout). `hello.modules` lists each
  expander with its type and bank, as it does for hardware I2C expanders.
- **Visuals:** the protocol streams at most 12 channels at once
  (`SerialProtocol::MAX_STREAM_CHANNELS`). The editor needs a way to choose
  what to watch, e.g. the outputs used by the code being edited.

## Effect on sharing code with hardware

See `code-sharing-with-hardware.md`. Code using expander names won't run on
hardware. Possible later alignment: hardware I2C output expanders (today
they copy `a1`-`a8`) could take banks too, so both use the same names. That's
a separate firmware project.

## Suggested build order (ring direction)

1. Settle the remaining ring details (open questions 1-3 below).
2. Write the ring router as host-portable C++ shared by firmware and plugin:
   address ranges set by code, `define`/`defn` broadcast, forms for an
   output sent to its owner, errors routed back to the main module.
3. VCV 8-CV-out expander (Mini8o-style, 8 HP, LEDs) with its own engine,
   linked through the adjacent row on either side of the main module; up to
   4 expanders.
4. Time from the main module; optional sync-message mode for testing.
5. Shared inputs: gates as timed edges, CV inputs as timestamped values at a
   fixed rate, 2 ms playback delay; an imitated 1 Mbaud link in VCV for
   testing.
6. Report expanders to the editor (`hello.modules`) and route their eval
   results and diagnostics back; stream-channel selection in the editor.

## Open questions

Raised by the 2026-12-07 decisions:

1. **Address syntax:** what does the code that sets an expander's range look
   like, and how is a new expander reached before it has one (e.g. by ring
   position)? Is the range saved on the expander (flash / patch) or sent by
   the main module at startup?
2. **Other modules' outputs:** can code read another module's output value
   (e.g. `a9`'s code using `a1`), or only inputs? Outputs would need
   streaming too, unless recomputed from shared code.
3. **`set`, `set-bpm` and transport:** do these also run on all modules like
   `define`/`defn`, or does the main module's time sync cover tempo?
4. **Expander output range:** what voltage range do the Mini8o's bipolar
   outputs map 0..1 (or -1..1) to? The VCV expander should match.
5. **Audio-rate outputs:** four Mini8o outputs have an "audio" filter. Should
   the VCV expander treat those differently (e.g. faster frame rate), or
   ignore it for now?
6. **Lead length** between hardware modules (affects whether 1 Mbaud is
   comfortable or can go higher).

Still open from earlier:

7. **Sharing code with hardware** (see `code-sharing-with-hardware.md`):
   same code or split per device; patched clock or cable-free sync; how many
   devices.
