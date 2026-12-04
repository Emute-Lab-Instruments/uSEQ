#pragma once
// Minimal loopback WebSocket server (RFC 6455) with no external dependencies.
//
// Scope: enough for the uSEQ editor's native bridge (src/transport/
// webSocketSerialPort.ts in useq-perform). Text and binary messages,
// fragmentation, ping/pong and close are handled. No extensions, no TLS.
// One background thread multiplexes the listening socket and all clients
// with poll().

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class WsServer
{
public:
    // Called on the server thread for every complete message. `binary` is
    // true for opcode 0x2 frames. Calling send()/broadcast() from inside the
    // callback is allowed.
    using MessageHandler =
        std::function<void(int clientId, const std::string& payload, bool binary)>;
    using EventHandler = std::function<void(int clientId, const std::string& info)>;
    // Called on the server thread every loop iteration (at least every
    // 5 ms), outside any server lock: a place to flush queued output.
    using IdleHandler = std::function<void()>;

    WsServer();
    ~WsServer();

    void setOnMessage(MessageHandler h) { onMessage = std::move(h); }
    void setOnOpen(EventHandler h) { onOpen = std::move(h); }
    void setOnClose(EventHandler h) { onClose = std::move(h); }
    void setOnIdle(IdleHandler h) { onIdle = std::move(h); }

    // Binds to 127.0.0.1:port and starts the thread. Returns false (and
    // fills lastError) if the port cannot be bound.
    bool start(int port);
    void stop();

    bool isRunning() const { return running.load(); }
    int clientCount() const { return numClients.load(); }
    std::string getLastError() const;

    // Queue a text frame to one client / all open clients. Thread-safe.
    void send(int clientId, const std::string& text);
    void broadcast(const std::string& text);
    // Binary frame (opcode 0x2) to all open clients. Thread-safe.
    void broadcastBinary(const std::string& bytes);

private:
    struct Client
    {
        int fd = -1;
        int id = 0;
        bool open = false; // handshake complete
        bool closing = false;
        std::string in;   // unparsed inbound bytes
        std::string out;  // pending outbound bytes
        std::string frag; // fragmented message accumulator
        bool fragBinary = false;
        std::string origin;
    };

    void run();
    bool handleHandshake(Client& c);
    bool handleFrames(Client& c);
    void queueFrame(Client& c, int opcode, const std::string& payload);
    void closeClient(Client& c);

    MessageHandler onMessage;
    EventHandler onOpen;
    EventHandler onClose;
    IdleHandler onIdle;

    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<int> numClients{0};
    int listenFd = -1;
    int nextId = 1;

    mutable std::recursive_mutex mutex; // guards clients and lastError; recursive so
                                      // handlers may call send() re-entrantly
    std::vector<Client> clients;
    std::string lastError;
};
