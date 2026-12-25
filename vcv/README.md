# uSEQ for VCV Rack

The uSEQ signal engine running as a VCV Rack module, live-coded from the uSEQ
editor exactly like the hardware.

- **Jacks:** 8 gate inputs (`in1`-`in8`), 8 CV inputs (`ain1`-`ain8`),
  8 CV outputs (`a1`-`a8`) and 8 gate outputs (`d1`-`d8`), on a 12 HP panel.
  `in3`-`in8` and `ain3`-`ain8` exist only in this build.
- **Saved in the patch:** the module's program is stored in the patch as
  ModuLisp forms (`"code"` in the module's data: `(define ...)` for values
  and tables, `(defn ...)` for functions, `(a1 ...)` etc. for outputs) and
  evaluated again when the patch loads. `(memory-save)` succeeds but has
  nothing to do: saving the patch (or Rack's autosave) keeps the code.
- **Frame rate:** the engine runs one frame every N samples at a fixed rate
  (250 Hz-4 kHz, default 1 kHz), not "as fast as possible" like the hardware.
  Time comes from Rack's sample count, so sequences follow Rack's engine.
  Gates are held between frames; CV is held, or interpolated across the frame
  (menu option, adds one frame of latency).
- **Voltages:** CV outputs map 0..1 to 0-10 V (or -5..+5 V, menu option),
  clamped like the hardware DAC. Gate outputs are 0/10 V. Gate inputs are high
  at 1 V or more; CV inputs map 0-10 V to 0..1.
- **Editor link:** each module serves the editor's JSON protocol on
  `ws://127.0.0.1:17890` (the next module takes 17891, and so on; the port
  is shown on the panel and in the menu).

## uSEQ-Mini8o expanders

`uSEQ-Mini8o` (4 HP, 8 bipolar CV outputs in one column lined up with the main module's rows, copying the uSeqMini8o hardware)
adds outputs to a uSEQ-VCV module. Place up to 4 of them touching the
uSEQ-VCV module, on either side. They behave like the planned hardware
expander ring (`docs/mini8o-expander-plan.md`):

- Each expander runs its own engine. Code for its outputs, e.g.
  `(a9 (sin bar))`, is sent to it and compiled there; errors come back to
  the editor at the right place in your code, tagged with the module.
- `define`, `defn`, `set`, `set-bpm` and other definitions run on every
  module, so `(a9 (half depth))` works if `half` and `depth` are defined.
  A request's code takes effect on all modules together, a few ms after
  it's sent.
- Each expander gets the next free bank of 8 (`a9`-`a16`, `a17`-`a24`, ...)
  and keeps it. `(expanders)` lists them; `(expander-range 2 33)` gives the
  expander at ring position 2 `a33`-`a40`. Ring order: the uSEQ-VCV module,
  expanders to its right (nearest first), then those to its left (farthest
  first).
- Time and the main module's inputs come round the ring. With expanders
  linked, every module (the main one too) reads `in1`-`in8` / `ain1`-`ain8`
  4 ms late, so all agree on their values. Without expanders the main
  module reads them straight away, as before.
- Modules talk over imitated 1 Mbaud serial links, the speed planned for
  the hardware, using the ring code the hardware will run
  (`uSEQ/src/ring/`).
- Each expander saves its own code and range in the patch. An expander that
  isn't linked keeps running its code on its own clock.
- Outputs: -5..+5 V by default (0-10 V or -10..+10 V in the menu). LEDs are
  pink for positive, blue for negative; all blink pink on a range clash.
  The light under the logo is on while linked.

Code for `a9` and up only works in VCV Rack until the hardware ring exists.

## Panel

Drawn in code in the style of the Emute Lab Myriad
faceplate (`graphics/myriad`, Faceplate V5b): black, Anybody type in pink, blue text on the display,
the Emute Lab logo, white rings marking outputs, two-colour LEDs on CV outputs (pink for positive voltage, blue for negative) and
blue on gate outputs. `res/fonts/Anybody-*.ttf` are static Medium/Light
instances of the variable Anybody font (SIL OFL 1.1, `Anybody-OFL.txt`);
nanovg can only use a variable font's default (Thin) instance.

## Build

Needs the Rack 2 SDK. `RACK_DIR` defaults to `~/src/rack-sdk/Rack-SDK`.

    make              # build plugin.so (engine compiled from ../uSEQ/src)
    make install      # install into the Rack user plugins folder
    make host-test    # engine, protocol and expander-ring tests, no Rack
    make host-test-tsan   # the ring test under ThreadSanitizer

GitHub Actions (`.github/workflows/vcv-plugin.yml`) builds the plugin for
Linux, Windows and macOS (Intel and Apple Silicon) on every push that
touches `vcv/` or `uSEQ/src/`; the `.vcvplugin` files are the run's
artifacts.

The WebSocket server (`src/WsServer.*`) has no external dependencies.
`src/UseqEngine.*` wraps one engine; `src/UseqHost.*` adds the firmware's
serial protocol and the main end of the ring; `src/UseqExpander.*` is an
expander's engine and ring end. None depends on Rack: `test/host_test.cpp`
and `test/ring_host_test.cpp` exercise them. The ring library's own tests
are in `../test/ring/` (meson suite `ring_test`).

## Connect the editor

Open useq-perform (v1.2.0 or later) with the `nativeBridge` URL parameter:

    http://localhost:5000/?nativeBridge          # first module, port 17890
    http://localhost:5000/?nativeBridge=17891    # second module

## Not yet

- The editor is not told about the module's jack layout.
- No external clock sync from a gate input.

## Licence

The plugin, like uSEQ, is licensed under the Mozilla Public License 2.0
(`LICENSE-MPL-2.0.txt`). The Anybody fonts are under the SIL OFL 1.1
(`res/fonts/Anybody-OFL.txt`).
