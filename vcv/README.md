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

## Panel

Drawn in code in the style of the Emute Lab Myriad
faceplate (`graphics/myriad`, Faceplate V5b): black, Anybody type in pink, blue text on the display,
the Emute Lab logo, white rings marking outputs, pink LEDs on CV outputs and
blue on gate outputs. `res/fonts/Anybody-*.ttf` are static Medium/Light
instances of the variable Anybody font (SIL OFL 1.1, `Anybody-OFL.txt`);
nanovg can only use a variable font's default (Thin) instance.

## Build

Needs the Rack 2 SDK. `RACK_DIR` defaults to `~/src/rack-sdk/Rack-SDK`.

    make              # build plugin.so (engine compiled from ../uSEQ/src)
    make install      # install into the Rack user plugins folder
    make host-test    # engine + protocol test, no Rack needed

GitHub Actions (`.github/workflows/vcv-plugin.yml`) builds the plugin for
Linux, Windows and macOS (Intel and Apple Silicon) on every push that
touches `vcv/` or `uSEQ/src/`; the `.vcvplugin` files are the run's
artifacts.

The WebSocket server (`src/WsServer.*`) has no external dependencies.
`src/UseqHost.*` wraps the engine and the firmware's serial protocol with
no Rack dependency; `test/host_test.cpp` exercises it.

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
