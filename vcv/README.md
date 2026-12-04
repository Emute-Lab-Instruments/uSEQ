# uSEQ for VCV Rack

Work in progress. Step 1: the module opens a loopback WebSocket
(`ws://127.0.0.1:17890`) for the uSEQ editor and prints everything it
receives, on its panel and in Rack's `log.txt`. It answers the editor's JSON
requests (`hello`, `ping`, `eval`, ...) with minimal success responses so the
editor treats it as a connected module. No ModuLisp evaluation yet.

## Build

Needs the Rack 2 SDK. `RACK_DIR` defaults to `~/src/rack-sdk/Rack-SDK`.

    make            # build plugin.so
    make install    # install into the Rack user plugins folder

The WebSocket server (`src/WsServer.*`) is self-contained (POSIX sockets,
Winsock on Windows); there are no external dependencies.

## Connect the editor

Open useq-perform (v1.2.0 or later) with the `nativeBridge` URL parameter:

    http://localhost:5000/?nativeBridge          # default port 17890
    http://localhost:5000/?nativeBridge=17891    # another port

The editor then treats the module as connected hardware.
