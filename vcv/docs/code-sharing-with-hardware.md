# Sharing code between the VCV module and uSEQ hardware

Status: notes for a future plan, written 2026-12-06. Nothing here is built yet.
Code references are to `vcv-plugin` (this repo) and `vcv-websocket`
(useq-perform) as of that date.

## How code reaches modules today

**1. The editor talks to one device at a time.**
- `src/transport/connector.ts` in useq-perform keeps a single `serialport`.
- `?nativeBridge` wraps the VCV WebSocket as a fake serial port and passes it
  through the same `connectToSerialPort()` call
  (`src/runtime/bootstrap.ts`, `maybeConnectNativeBridge`). So the VCV module
  replaces the hardware for that editor tab; it doesn't sit beside it.
- The only fan-out that exists is device plus the in-browser WASM engine. In
  "both" mode each eval goes to the device and to a WASM copy that only drives
  the visuals. Play, pause, stop, rewind and clear go to both
  (useq-perform `docs/specs/runtime-modes.md` §1.5, §1.11).

**2. Two editor tabs work today, but they're independent.** One tab on the
hardware over Web Serial and one on `?nativeBridge` each work. You would
evaluate everything twice, and nothing keeps the two in time.

**3. Module-to-module links carry values, not code.** This is the I2C bus
between modules (`uSEQ/src/firmware/i2c_network.cpp`,
`docs/specs/i2c-expander.md`).
- The main module scans the bus for output expanders (`aout08`). They are
  reported to the editor in `hello.modules` and refreshed with
  `rescan-modules`.
- On every tick the main module sends `a1`-`a8` to each expander as a `$vals`
  frame. Expanders have no engine, so they can't run code.
- `I2CNetwork::send_eval_to()` and `broadcast_tempo()` exist but nothing calls
  them, and no receiver handles them. They're leftovers from the old
  host/client code.

**4. Each engine keeps its own clock.**
- The hardware can follow an external clock on I1/I2
  (`uSEQ/src/firmware/clock_sync.cpp`: tempo estimation and phase alignment).
- The VCV module runs on Rack's sample clock. Following an external clock
  hasn't been ported yet (phase 3 of the plugin plan).
- `useq-set-time-offset` exists in the engine.
- Both devices stream their time to the editor, but the editor only uses one
  time source.

## What's missing for sharing code between VCV and hardware

- **One editor connection:** there's no way to address two devices from one
  editor.
- **No shared timing:** nothing keeps the two engines' beat and bar in step.
- **Different jacks:** VCV has `in3`-`in8` and `ain3`-`ain8`
  (`USEQ_EXTENDED_INPUTS`), which the hardware rejects. Hardware 1.0 has
  2 gate in, 2 CV in, 3 CV out and 3 gate out, against VCV's 8 of each. Code
  written for one won't always compile on the other.
- **Different saving:** VCV saves code in the patch as ModuLisp forms. The
  hardware uses its flash format, which drops `defn` parameter lists
  (https://github.com/Emute-Lab-Instruments/uSEQ/issues/159).

## Possible designs

**A. The editor sends to several devices.**
- How: turn the single `serialport` into a list of connections, each with a
  name. An eval goes to all of them, or to one chosen by a prefix or a
  per-block setting. One device is the time source for the editor's display.
- For: it reuses the existing fan-out idea and the protocol already works on
  both devices. It's also the most flexible, since it allows several VCV
  modules or several hardware units.
- Against: it's the biggest editor change, because the connector is a
  singleton throughout the code.

**B. The VCV module relays to the hardware.**
- How: the plugin opens the hardware's USB serial port itself and forwards
  evals. The editor connects only to VCV.
- For: the plugin can also read the hardware's time stream and lock its own
  clock to it, which gives tight sync with no cable.
- Against: the plugin takes the USB port, so the editor can't also connect to
  the hardware directly. It also needs serial-port code for each platform
  inside Rack.

**C. Two tabs plus a clock cable.**
- How: finish clock-input sync in VCV (phase 3) and patch a clock between the
  two, through a DC-coupled audio interface or a hardware gate output.
- For: almost no new software.
- Against: you evaluate everything twice.

Leaning: A for code plus a clock link for timing. If tight sync without
patching a cable matters more than flexibility, B is the stronger choice.

## Questions that decide the design

1. Should both devices get the same code, or will you choose which device
   each block goes to?
2. Is following a patched clock in Rack tight enough, or does it need to stay
   in sync without a cable?
3. Will it always be one VCV module and one hardware unit, or possibly more
   of either?
