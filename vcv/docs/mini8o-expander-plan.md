# Implementation plan: uSEQ-Mini8o expanders in VCV Rack

Status: written 2026-12-08 as a plan; **built the same day** (phases 1-6 on
the VCV side, see "Implementation status" below). Background and decisions
are in `io-expanders.md`. Code references are to branch `vcv-plugin`.

## Implementation status (2026-12-08)

Built and tested: the ring library (`uSEQ/src/ring/`, meson suite
`ring_test`), `UseqEngine` / `UseqHost` / `UseqExpander`, the
`uSEQ-Mini8o` module, ring wiring in the main module, deferred eval
responses with a `module` field on diagnostics, ring expanders in
`hello.modules`, `(expanders)` and `(expander-range position first)`.
Tests: `test/ring/test_ring.cpp` (ASan/UBSan), `vcv/test/ring_host_test.cpp`
(also under TSan with worker threads), a headless Rack run with one
expander on each side, panel screenshots.

Where the build differs from the plan below:

- **Forwarding is cut-through, with no `ttl`.** Expanders pass every byte on
  as it arrives and slip their own packets (all addressed to the main
  module) between whole packets. The main module consumes everything that
  reaches it, its own packets included, so nothing can circle for ever.
  Header is 5 bytes: type, src, dst, seq, len.
- **Numbering without rewriting packets.** An expander's position is one
  more than the number of other expanders' EnumReplies it saw pass since the
  previous EnumRequest. Settles after two rounds (100 ms apart while
  settling; immediately restarted when VCV rebuilds the ring).
- **Code targets an expander by uid** (in the Code payload), not by
  position, so it can't reach the wrong module while positions settle.
  Results and diagnostics carry the sender's uid.
- **Banks are assigned by the main module** (lowest free bank of 8), which
  also detects clashes; `expander-range` overrides wait for confirmation.
- **Playback delay is 4 ms, not 2.** Interpolating at `now - delay` needs the
  next 500 Hz sample to have arrived: one period (2 ms) plus transit. Code
  chunks were cut to 96 bytes so one can hold an input sample back by at
  most ~1 ms at 1 Mbaud. `kPlaybackDelayUs` in `ring_streams.h`.
- **The main module delays its own inputs only while expanders are linked**,
  so a lone uSEQ-VCV module behaves exactly as before.
- **Time packets wait for an empty transmitter** (`ILinkPort::tx_empty()`),
  otherwise up to 32 queued bytes (~0.3 ms) skewed the timestamp.
- **Main-module-only requests are answered at once**, as before; only
  requests involving the ring are deferred to the shared apply time.
- **Apply-time alignment** is within about 1 ms in Rack (the main module
  applies from the WebSocket thread's idle loop, now every 1 ms; expanders'
  workers check every 0.5 ms), exact to the frame in the host tests.

Not done yet:

- useq-perform doesn't show the `module` field or list ring expanders.
- Expander outputs aren't streamed to the editor's visuals.
- Patch save/load was tested in the host tests, not in Rack (headless Rack
  doesn't autosave). CPU cost in Rack not measured.
- `rescan-modules` isn't supported in the VCV build (the ring renumbers by
  itself).
- Hardware: an `ILinkPort` for the ELI2350 UARTs (DMA), and `RingNode`'s
  ~40 KB of buffers would need trimming for firmware.

## 1. What we're building

A VCV module **uSEQ-Mini8o**: 8 HP, 8 bipolar CV outputs with LEDs, copying
the hardware uSeqMini8o. Up to 4 of them link to a uSEQ-VCV main module by
sitting next to it (either side). They behave like the planned hardware
expander ring:

- Each expander runs **its own engine**.
- `(a9 ...)` typed into the editor is **sent as text to the expander that
  owns `a9`**, which compiles and runs it.
- `define` / `defn` (and other cell-changing forms) **run on every module**.
- Code on any module can read **the main module's inputs** (`in1`-`in8`,
  `ain1`-`ain8`), which are **streamed round the ring**.
- **Time** comes from the main module.
- **Compile errors** on an expander come back to the editor through the
  main module, with inline positions in the original text.
- Messages travel over an **imitated one-way serial ring at 1 Mbaud**, so
  the ring code is the same code the hardware will run.

The central idea: **the ring logic is written once, as host-portable C++ in
the firmware tree** (no Arduino, no allocation after init, fixed buffers),
and used by both the VCV plugin and later the ELI2350 firmware. VCV supplies
only a byte pipe that behaves like a UART.

## 2. Assumptions to confirm

Some decisions were still open (questions 1-5 in `io-expanders.md`). The plan
uses these defaults; each is isolated so changing it is local.

| # | Question | Default used in this plan | Where it lives |
|---|---|---|---|
| A1 | Address syntax | `(expander-range 1 9)`: the expander at ring position 1 owns `a9`-`a16`. `(expanders)` lists the ring. A new expander with no stored range takes the next free bank automatically, then keeps it. | `ring_router.cpp` |
| A2 | Range storage | Stored on the expander (Rack: patch JSON; hardware: flash). The main module learns ranges by enumeration. | `ring_node.cpp`, module JSON |
| A3 | Reading other modules' outputs | Not supported in v1. Only inputs are shared. | n/a |
| A4 | `set-bpm`, `set-time-sig` | Broadcast like `define` (they change cells). Play / pause / stop / rewind run on the main module only and reach expanders through time packets. | `ring_router.cpp` table |
| A5 | Output voltage | Engine 0..1 maps to **-5..+5 V** by default; menu offers 0..10 V and -10..+10 V. Values clamped to 0..1 as on the main module. | `Mini8oModule.cpp` |
| A6 | "Audio" outputs 1-4 | Treated like the others in v1 (labelled only). The frame-rate menu (default 1 kHz, as the main module) applies to all 8. | n/a |
| A7 | Ring order in VCV | Main, then expanders to its right in order, then wrapping to the leftmost expander and moving right back to the main module. | `RingFabric.cpp` |
| A8 | LEDs | One bipolar light per output (pink = positive, blue = negative), positions copied from the Mini8o panel once checked. | `Mini8oModule.cpp` |
| A9 | Lead length | 10 cm (answered). 1 Mbaud is comfortable, 3 Mbaud is a later option. | `ring_link.h` constant |

## 3. Architecture

```
          editor (WebSocket)
               │ eval JSON
   ┌───────────▼────────────────────────────────┐
   │ uSEQ-VCV main module                        │
   │  WsServer thread: SerialProtocol → Router   │
   │      │ local forms     │ remote forms        │
   │      ▼                 ▼                     │
   │   engine          RingNode (main role) ◄─┐   │
   │  (audio thread)    │ tx                 │rx │
   └────────────────────┼────────────────────┼───┘
                        ▼ VirtualUart 1 Mbaud │
   ┌───────────────┐   ┌───────────────┐     │
   │ Mini8o pos 1  │──►│ Mini8o pos 2  │─ ─ ─┘ (ring wraps back to main)
   │ RingNode      │   │ RingNode      │
   │ engine+worker │   │ engine+worker │
   └───────────────┘   └───────────────┘
```

Layers:

1. **Shared ring library** (`uSEQ/src/ring/`, firmware tree): packets,
   framing, node state machine, router, time follower, input streams. Built
   by meson (tests), by the plugin Makefile, and later by PlatformIO.
2. **Link port interface** (`uSEQ/src/ports/ILinkPort.h`): a byte stream like
   a UART. Hardware: uart0 TX / uart1 RX with DMA. VCV: `VirtualUart`.
   Tests: `MockLinkPort` and a deterministic ring simulator.
3. **VCV plugin**: `RingFabric` (pipes between neighbouring modules, ring
   order), the Mini8o module, and changes to `UseqHost` and the main module.

### Threads in VCV

| Thread | Main module | Mini8o |
|---|---|---|
| Audio (`process()`) | Move ring bytes in/out, run `RingNode::poll()`, tick engine, stream inputs, play time packets | Move ring bytes, `RingNode::poll()`, follow time, play shared inputs, tick engine |
| Network (WsServer) | Parse requests, route forms, compile local forms, queue remote forms, send responses | — |
| Worker (new, one per expander) | — | Compile received forms (`eval_cold`), queue replies |

Compiling never happens on the audio thread, as now. Hand-offs between
threads use fixed-size single-producer/single-consumer queues.

## 4. Shared ring library: `uSEQ/src/ring/`

All code: C++17, no exceptions, no heap after init, no Arduino headers, no
`std::string` in the per-byte path. Namespace `ring`.

### 4.1 `ring_packet.{h,cpp}`: packets and framing

- **Framing**: COBS, with `0x00` ending each packet. A receiver that sees
  garbage (hot-plug, reorder in Rack) recovers at the next `0x00`.
- **Checksum**: CRC-16/CCITT over the header and payload. Bad packets are
  dropped and counted.
- **Header** (6 bytes):

| Field | Size | Meaning |
|---|---|---|
| `type` | 1 | packet type (below) |
| `src` | 1 | sender's ring position (0 = main) |
| `dst` | 1 | position, or `0xFF` = everyone |
| `seq` | 1 | per-sender counter (duplicate / loss detection) |
| `ttl` | 1 | starts at 8, minus 1 per hop, dropped at 0 |
| `len` | 1 | payload length (max 240) |

- **Packet types**:

| Type | Direction | Payload |
|---|---|---|
| `ENUM` | main → round | list of `{uid:u32, product:u8, range_first:u8, range_kind:u8, flags:u8}` each node appends to |
| `SET_RANGE` | main → node | `kind, first` |
| `CODE` | main → node or all | `request:u16, chunk:u8, last:u8, apply_at:u32 µs, text...` |
| `RESULT` | node → main | `request:u16, ok:u8, text` |
| `DIAG` | node → main | `request:u16, severity, category, start:u16, len:u16, message\0suggestion` |
| `TIME` | main → all | `ring_us:u32, logical_time:f64, playing:u8, bpm:f32, beats:u8` |
| `INPUTS` | main → all | `ring_us:u32, cv[8]:f32` (one sample of the 8 CV inputs) |
| `EDGE` | main → all | `ring_us:u32, gate:u8, level:u8` |
| `STATUS` | node → main | `flags` (clash, overflow, free-running) |

- Long code is split into `CODE` chunks of ≤ 200 bytes, so a stream packet
  waits at most ~2.4 ms behind a chunk at 1 Mbaud.
- API: `encode(const Packet&, uint8_t* out) -> size_t`,
  `class Decoder { feed(uint8_t) -> bool; const Packet& packet(); Stats stats(); }`.

### 4.2 `ring_node.{h,cpp}`: one module's place in the ring

```cpp
class RingNode {
public:
    enum class Role { Main, Expander };
    void init(Role, uint32_t uid, uint8_t product, ILinkPort* link, Clock* clock);
    void poll();                        // audio thread, every sample/loop
    // Main only
    bool sendCode(uint8_t dst, uint16_t request, const char* text, uint16_t len, uint32_t applyAt);
    bool sendSetRange(uint8_t dst, uint8_t kind, uint8_t first);
    void startEnumeration();
    const RingMap& map() const;         // positions, uids, ranges, last-seen
    // Expanders
    bool popCode(CodeMessage&);          // worker thread takes received code
    bool queueResult(const ResultMessage&);
    // Both
    InputPlayback& inputs();            // shared input playback
    TimeFollower& time();
};
```

Rules:

- **Forwarding**: a packet not for this node, or a broadcast, is passed on
  unchanged (except `ttl`), byte for byte as it is decoded. A node drops its
  own packets when they come back round (`src == self`). Broadcasts are
  delivered to every node exactly once this way.
- **Transmit priority**: forwarded traffic first (keeps the ring moving),
  then `TIME`/`EDGE`, then `INPUTS`, then `RESULT`/`DIAG`, then `CODE`.
  `INPUTS` replaces any older unsent `INPUTS` (latest wins when the link is
  full); code and results are never dropped, they wait.
- **Enumeration**: the main module sends `ENUM` at start, after a topology
  change, and every second. Each expander appends itself and takes
  `position = entries so far`. When `ENUM` returns, the main module has the
  ring map. A node missing from two enumerations is removed from the map.
- **Ranges**: `SET_RANGE` is stored by the node and reported in the next
  `ENUM`. A node with no range takes the lowest free bank of 8 when it sees
  the map (A1). Two nodes claiming overlapping ranges: the later one in ring
  order gets `STATUS clash`, stays silent and blinks its LEDs.
- **Free running**: an expander with no `TIME` for 2 s keeps running its
  code on its own clock (as hardware would when the ring breaks), and flags
  it in `STATUS`.

### 4.3 `ring_router.{h,cpp}`: what goes where (main only)

Input: the text of one eval request. Output: a list of `RoutedForm {dst,
offset, length}` plus any routing errors as `Diagnostic`s.

1. Split the text into top-level forms with the engine tokenizer
   (`signal_engine/token.h`), so strings and comments are handled the same
   way as the compiler. Each form keeps its offset in the original text.
2. A top-level `(do ...)` whose children are all routable forms is split into
   its children; any other `do` goes to the main module whole.
3. Classify each form by its head symbol:

| Head | Destination |
|---|---|
| `a1`-`a8`, `d1`-`d8`, `s1`-`s8` | main |
| `aN`, `dN`, `sN` with N > 8 | owner from the ring map; error if no owner: "No module owns a20", suggestion "Try: (expanders) to see the ranges" |
| `define`, `defn`, `set-bpm`, `set-time-sig`, and any other cell-changing form (list taken from `symbols.def`) | everyone (main runs it too) |
| `expander-range`, `expanders` | handled by the router on the main module |
| anything else (expressions, transport, `memory-save`) | main |

4. **Broadcast timing**: a broadcast form gets `apply_at = now + delay`,
   where `delay` covers the ring's transit time (enough for the farthest
   node at the current baud, at least 2 ms). Every module, including the
   main one, applies it at that moment, so a redefinition changes every
   output in the same frame.
5. **Names on the expander**: the expander rewrites the head `a9` to its
   local `a1` before compiling (only the head token), and shifts diagnostic
   positions after it by the length difference (`a10` → `a2` is one shorter).
   The engine needs no changes for names above 8.

Error positions: the main module adds each form's offset to the positions
reported by the expander, so the editor's inline marks land on the right
characters of what the user sent.

### 4.4 `ring_time.{h,cpp}`: time follower

- **Ring time** = the main module's monotonic clock (µs, `u32`, wraps after
  71 min, compared with wrap-safe subtraction). **Logical time** (what
  `bar` etc. use) can pause and rewind, so both are sent.
- `TIME` packets: every bar, at least every 500 ms, and immediately after
  play / pause / stop / rewind / tempo change.
- The follower estimates `offset = main_ring_time - local_clock`, corrected
  for the packet's known transit time (bytes × 10 / baud × hops plus a fixed
  forwarding delay), smoothed with a simple filter. It drives the expander's
  engine with `logical_time` and playing state from the latest `TIME`,
  extrapolated with the local clock.
- In VCV all modules share Rack's sample clock, so the offset is exact. The
  simulator can add drift (± 100 ppm) and jitter to test the filter.

### 4.5 `ring_streams.{h,cpp}`: shared inputs

- **Main side, `InputStreamer`**: sends `INPUTS` (8 CV inputs) at a fixed
  500 Hz on ring time, whatever the main module's frame rate. Gate inputs are
  sent as `EDGE` packets when they change, stamped with the time of the edge.
- **Receiving side, `InputPlayback`**: a small buffer of timestamped CV
  samples and edges. For local time t it returns CV values linearly
  interpolated at `t - 2 ms`, and gate levels from edges at or before
  `t - 2 ms`. The 2 ms delay is one constant (`kPlaybackDelayUs`).
- **The main module plays back its own inputs with the same delay**, so
  `(a1 ain1)` and `(a9 ain1)` agree sample for sample. This adds 2 ms of
  latency to input-driven outputs on the main module. *To confirm*: the
  alternative is no delay locally and outputs on expanders 2 ms late.
- Missing packets: hold the last value; gaps are counted in `Stats`.
- Budget at 1 Mbaud: `INPUTS` is 6 header + 4 + 32 + 2 CRC + ~2 framing ≈ 46
  bytes × 500/s ≈ 23 kB/s ≈ **23% of the link**. `TIME` and `EDGE` add under
  1%. If that's too much, a later version sends only CV inputs that changed,
  or 16-bit values.

### 4.6 `uSEQ/src/ports/ILinkPort.h`

```cpp
struct ILinkPort {
    virtual size_t writable() const = 0;            // bytes the TX can take now
    virtual size_t write(const uint8_t*, size_t) = 0;
    virtual size_t read(uint8_t*, size_t) = 0;      // bytes received so far
    virtual uint32_t baud() const = 0;
};
```

Plus `ports/mocks/MockLinkPort.h` for tests.

## 5. Engine and protocol changes (firmware tree)

Kept small. Anything here also benefits the hardware.

1. **Deferred eval responses** (`firmware/serial_protocol*`): today
   `send_eval_response()` uses the current `m_request_id`. Add
   `send_eval_response(const char* requestId, const sig::EvalResult&,
   const ModuleDiagnostic* extra, size_t n)`, so the main module can answer
   after the expanders reply. Diagnostics gain an optional `"module"` field
   (`"main"`, `"expander-1"` ...). Update `protocol/useq-json-v1.json`,
   regenerate the schema header, add contract tests.
2. **`hello.modules`**: list ring expanders as
   `{kind: "ring-expander", product: "uSEQ-Mini8o", position, range: "a9-a16",
   connectedVia: "ring", uid}` alongside I2C ones. `rescan-modules` triggers
   an `ENUM`.
3. **`hw_inputs[32]` fix** in `cold_eval.cpp` (~808, ~2370): use
   `firmware::MAX_HW_INPUTS`. Not needed by this plan (expanders use the
   normal 32 slots) but it's a latent bug; separate small commit.
4. **No changes** to the compiler or output slots: expanders use local
   `a1`-`a8` and the router renames.

## 6. VCV plugin changes (`vcv/`)

### 6.1 New files

| File | Contents |
|---|---|
| `src/VirtualUart.hpp/.cpp` | `ILinkPort` over a lock-free SPSC byte ring (4 KB). Each byte carries the Rack frame at which it is "received" (`write` time + 10 bits / baud), so reads respect the baud rate. Writer = upstream module's audio thread, reader = downstream's. |
| `src/RingFabric.hpp/.cpp` | Owned by the main module. Holds 5 `VirtualUart`s for the current ring generation, ring order, and an epoch counter. `rebuild(order)` makes a new generation (from a preallocated pair, so no allocation on the audio thread) and publishes it with an atomic pointer swap. |
| `src/ExpanderWorker.hpp/.cpp` | One thread per Mini8o: waits on a condition variable, pops `CODE`, compiles with `UseqHost::evalLocal`, queues `RESULT`/`DIAG`. Stops cleanly in the destructor. |
| `src/Mini8oModule.cpp` | Module, panel and widget. |
| `test/ring_host_test.cpp` | Multi-module tests without Rack (section 8.2). |

### 6.2 `UseqHost` (split, not rewritten)

Pull the engine-only part out so expanders don't carry the editor protocol:

- **`UseqEngineCore`** (new, from the current `UseqHost::Impl` engine
  parts): engine, `tick(t)`, inputs/outputs, `saveState`/`loadState`, the
  `compileMutex()` rule. New: `evalLocal(text, len) -> EvalOutcome` (copies
  result text and diagnostics out, so they outlive the lock) and
  `tickFollower(ringTime, logicalTime, playing)` which sets the engine's time
  from the main module instead of its own transport.
- **`UseqHost`** = `UseqEngineCore` + `SerialProtocol` + `ring::Router` +
  pending-request table. `receive()` routes each request: local forms are
  compiled at once, remote ones are queued to the `RingNode`, and the
  response is sent when all replies are in or after 250 ms (then with
  "expander-2 did not reply").
- Input mapping (`gateSlot`, `cvSlot`) moves into the core and is shared.

### 6.3 Main module (`uSEQModule.cpp`)

- Owns `RingFabric` and a `RingNode` (role Main, uid = Rack module id).
- **Finding expanders**: on `onExpanderChange`, set a dirty flag. In the
  next `process()`, walk left and right while the neighbour is a Mini8o
  model, stopping at anything else or at another main module; up to 4 in
  total. An expander between two main modules belongs to the one on its
  left. If the order changed, `fabric.rebuild()` and tell each expander its
  pipes and position through an atomic pointer on the expander (module
  pointers are valid during `process()`; modules are only removed with the
  engine locked).
- **Clock**: use `APP->engine->getFrame()` / sample rate as ring time for
  every module, so all agree exactly.
- **Inputs**: feed jack values to `InputStreamer` (every sample, it decides
  when to send) and play its own inputs back with the 2 ms delay
  (section 4.5).
- **Status**: panel status line shows `ring: 2 expanders`, or `range clash`.

### 6.4 uSEQ-Mini8o module (`Mini8oModule.cpp`)

- 8 HP, Myriad-style like the main module, drawn in code (`USeqPanel` style).
  One column of 8 outputs with labels that follow the range (`a9`...`a16`,
  or `--` when unassigned), one light per output, a "linked" light at the top.
- `process()`: pump the ring, follow time, read shared inputs, tick the
  engine at the module's frame rate, write voltages (A5), lights.
- Menu: frame rate, voltage range, interpolate (as the main module); shows
  position and range (read-only; ranges are set in code).
- Patch JSON: `range`, `frameRate`, `voltage`, `interpolate`, `code` (its own
  forms, from `saveState`). On load it restores its own program, like
  hardware loading from flash.
- `plugin.json`: new module slug `uSEQMini8o`, name `uSEQ-Mini8o`, tags
  `Expander`, `Sequencer`. `plugin.cpp` registers `modelMini8o`.

### 6.5 Build

- `Makefile`: add `ring/*.cpp` to `ENGINE_SOURCES`; add `ring-host-test`
  target; `host-test` runs both.
- `uSEQ/meson.build` / `test/meson.build`: add the ring library and its tests.
- CI: the VCV workflow's host-test job runs both host tests; the meson tests
  run where the firmware tests already run. Add a ThreadSanitizer variant of
  `ring-host-test` (`make ring-host-test-tsan`), run in CI on Linux.

## 7. Build phases

Each phase ends with its tests passing and a commit. Nothing reaches Rack
until phase 4.

1. **Packets and node** (`ring_packet`, `ring_node`, `ILinkPort`,
   `MockLinkPort`, the simulator): framing, forwarding, enumeration, ranges,
   priorities. Tests 8.1.1-8.1.4.
2. **Router** (`ring_router`): splitting, classification, apply-at timing,
   head renaming, diagnostic positions. Tests 8.1.5-8.1.6.
3. **Time and inputs** (`ring_time`, `ring_streams`). Tests 8.1.7-8.1.9.
4. **Host split and multi-host tests** (`UseqEngineCore`, `UseqHost` routing,
   deferred responses, `VirtualUart`, `RingFabric` without Rack). Tests 8.2.
5. **Rack modules** (Mini8o module, main module ring support, panel).
   Tests 8.3 and the manual checklist.
6. **Editor reporting** (`hello.modules`, `module` field on diagnostics,
   protocol catalog). Contract tests; editor changes in useq-perform as a
   separate piece of work.

Later, not in this plan: changed-only input streaming, 3 Mbaud, ELI2350
firmware (UART + DMA driver for `ILinkPort`), streaming expander outputs to
the editor's visuals, other expander types.

## 8. Test plan

### 8.1 Ring library unit tests (meson, `test/ring/`, no Rack)

A deterministic **ring simulator** (`test/ring/ring_sim.h`) steps N nodes
sample by sample over `MockLinkPort`s with byte-accurate baud timing,
optional drift, jitter, byte corruption and unplug/replug. Every test below
runs on it.

1. **Framing**: COBS round trip for all lengths 0-240, payloads full of
   zeros and of `0xFF`; CRC catches every single-bit and two-bit error in a
   sample of packets; the decoder recovers after random garbage, truncated
   packets and missing delimiters; 10⁶ random bytes never crash or overrun
   (also run under ASan/UBSan).
2. **Forwarding**: on rings of 1-5 nodes, an addressed packet reaches only
   its node; a broadcast reaches every node exactly once and is removed by
   its sender; `ttl` drops packets whose sender left; order of packets from
   one sender is kept.
3. **Enumeration and ranges**: positions match ring order; auto-assigned
   banks are a9, a17, a25, a33; `SET_RANGE` survives re-enumeration;
   overlapping ranges flag the later node; removing and re-adding a node
   (unplug in the sim) updates the map within 2 enumerations.
4. **Priorities and load**: at 1 Mbaud with 4 expanders, inputs at 500 Hz,
   time packets, and a 2 KB code burst: inputs keep flowing (no gap over
   one input period), code arrives complete within the expected time
   (≈ bytes × 10 / baud plus hops), link use for inputs is 22-25%.
   Overloading the link drops only old `INPUTS`, never code.
5. **Routing table**: one case per row of the 4.3 table, plus several forms
   in one request, `do` splitting, comments and strings containing
   parentheses, unknown output (`a40` with no owner → diagnostic with
   suggestion), forms for an expander that's gone.
6. **Renaming and positions**: `(a9 x)` → `(a1 x)`, `(a10 ...)` → `(a2 ...)`;
   a deliberate error after the head reports the same start and length in
   the original text as the main engine would for the same code.
7. **Time following**: with drift ± 100 ppm and sync every bar, the
   expander's logical time stays within 0.1 ms of the main module's; after
   pause, play, rewind and stop the expander matches within one `TIME`
   packet; free-running after 2 s without `TIME`.
8. **Broadcast timing**: `(set-bpm 90)` and `(define depth 0.4)` change
   every node's output in the same sample (sim) for all ring sizes.
9. **Input playback**: a CV ramp and square wave arrive delayed exactly
   2 ms with interpolation error under 1e-6 for a ramp; gate edges land on
   the right sample; with 5% packet loss outputs hold and stats count gaps.

### 8.2 VCV host tests (`vcv/test/ring_host_test.cpp`, `make ring-host-test`, no Rack)

Real `UseqHost` + `UseqEngineCore` instances wired with `VirtualUart` and
`RingFabric`, driven by a fake audio loop at 48 kHz and a fake editor that
sends JSON eval requests and reads responses.

1. **Remote output**: `(a9 (sin bar))` on the main host; expander output
   equals a reference engine running `(a1 (sin bar))` on the same logical
   time, at every frame after the code arrives.
2. **Shared definitions**: `(define depth 0.5)` then `(a9 depth)` → 0.5;
   `(define depth 0.4)` changes `a1` and `a9` on the same frame; `defn`
   with parameters works on the expander (guards against the #159 kind of
   loss).
3. **Errors to the editor**: `(a9 (nonsense` → one eval response with an
   error diagnostic tagged `expander-1` at the right position;
   `(a1 0.2) (a9 (oops))` → one response, main part applied, error on the
   second form only; an expander that never replies → response after
   250 ms saying so.
4. **Inputs**: `(a9 ain1)` with a ramp on `ain1` equals `(a1 ain1)` on the
   main module; `(a9 in1)` follows gate edges.
5. **Time**: set-bpm, pause, play, rewind on the main module keep `bar` on
   the expander equal to `bar` on the main module.
6. **Persistence**: save every module's state, build a fresh set, load, and
   check identical outputs over a bar, including the expander's range.
7. **Topology**: reorder expanders (ranges kept, positions change); remove
   one mid-transfer (no crash, its outputs stop, router reports "No module
   owns a17"); add one back; two mains with an expander between them.
8. **Threads**: 1,000 evals from the network thread while the audio loop
   runs; under ThreadSanitizer no reports; no audio frames skipped except
   while compiling.
9. **Different frame rates**: main at 1 kHz, expander at 250 Hz and 4 kHz;
   outputs agree at the sample times both compute.

### 8.3 Rack tests (headless Rack, scratch user folder, port 17895)

Never the user's Rack settings or port 17890.

1. **Smoke**: a patch with a main module and two Mini8o modules on each
   side loads; log shows `ring: 4 expanders`; evals over the WebSocket
   return ok; quitting saves; reloading restores the code (log lines).
2. **Screenshots**: panel renders at 100% and 200% zoom, labels follow the
   ranges, lights move.
3. **CPU**: Rack's CPU meter for main + 4 expanders at 1 kHz, compared with
   the main module alone. Target: each expander under the main module's
   cost.

### 8.4 Manual checklist (in Rack)

- Drag an expander away and back; drag one to the other side; the linked
  light and labels update, code keeps running.
- Duplicate an expander next to the ring: the copy reports a range clash
  until given a range with `(expander-range ...)`.
- Undo / redo of add, delete and move.
- Save, close, reopen; open the patch on a machine without the editor
  connected.
- Two main modules, each with its own expanders, in one patch.
- An expander with no main module free-runs its saved code.
- Scope check: `(a1 (sin bar))` on the main module and `(a9 (sin bar))` on
  an expander, both on one scope: identical traces, no visible offset.

### 8.5 Regression

The existing suites stay green: `./scripts/test.sh` (firmware tree, with
the new `ring` suites), `make host-test` (current plugin tests), and all
four platform builds in CI.

## 9. Risks

- **Tokenizer reuse in the router**: the engine tokenizer may not report
  form offsets in the shape the router needs; fallback is a small bracket
  scanner that follows the same string and comment rules, tested against the
  tokenizer.
- **Cell-changing form list**: the broadcast list must cover every form that
  changes cells; a missed one silently differs between modules. Mitigation:
  derive it from `symbols.def` and add a test that fails when a new
  cell-changing form isn't classified.
- **Main-module input delay** (4.5): 2 ms extra latency on the main module's
  input-driven outputs may be noticeable for fast gate-to-gate patches.
- **Rack threading**: touching a neighbour module from `process()` is only
  safe through the atomics and SPSC queues described; anything else must go
  through the fabric.
- **Effort**: phases 1-3 are the bulk and are shared with the hardware
  ring; phases 4-5 are VCV-specific.
