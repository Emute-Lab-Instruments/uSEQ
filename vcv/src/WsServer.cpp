#include "WsServer.hpp"

#include <cstdint>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_CLOSE closesocket
#define SOCK_POLL WSAPoll
#define SOCK_WOULDBLOCK() (WSAGetLastError() == WSAEWOULDBLOCK)
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_CLOSE ::close
#define SOCK_POLL ::poll
#define SOCK_WOULDBLOCK() (errno == EAGAIN || errno == EWOULDBLOCK)
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace
{

// ── SHA-1 (only used for the Sec-WebSocket-Accept handshake value) ──────────

uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

std::string sha1(const std::string& msg)
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};

    std::string data = msg;
    uint64_t bitLen = (uint64_t)msg.size() * 8;
    data.push_back((char)0x80);
    while (data.size() % 64 != 56)
        data.push_back(0);
    for (int i = 7; i >= 0; i--)
        data.push_back((char)((bitLen >> (i * 8)) & 0xff));

    for (size_t chunk = 0; chunk < data.size(); chunk += 64)
    {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
        {
            const unsigned char* p = (const unsigned char*)&data[chunk + i * 4];
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (int i = 16; i < 80; i++)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++)
        {
            uint32_t f, k;
            if (i < 20)
            {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            }
            else if (i < 40)
            {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            }
            else if (i < 60)
            {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            }
            else
            {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            uint32_t tmp = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }

    std::string out;
    for (int i = 0; i < 5; i++)
        for (int j = 3; j >= 0; j--)
            out.push_back((char)((h[i] >> (j * 8)) & 0xff));
    return out;
}

std::string base64(const std::string& in)
{
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3)
    {
        uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) |
                     (uint8_t)in[i + 2];
        out += tbl[(n >> 18) & 63];
        out += tbl[(n >> 12) & 63];
        out += tbl[(n >> 6) & 63];
        out += tbl[n & 63];
    }
    if (i + 1 == in.size())
    {
        uint32_t n = (uint8_t)in[i] << 16;
        out += tbl[(n >> 18) & 63];
        out += tbl[(n >> 12) & 63];
        out += "==";
    }
    else if (i + 2 == in.size())
    {
        uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        out += tbl[(n >> 18) & 63];
        out += tbl[(n >> 12) & 63];
        out += tbl[(n >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string lower(std::string s)
{
    for (auto& ch : s)
        if (ch >= 'A' && ch <= 'Z')
            ch = (char)(ch - 'A' + 'a');
    return s;
}

std::string trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Returns the value of an HTTP header (case-insensitive name) or "".
std::string header(const std::string& req, const std::string& name)
{
    std::string lreq = lower(req);
    std::string key = "\r\n" + lower(name) + ":";
    size_t pos = lreq.find(key);
    if (pos == std::string::npos)
        return "";
    size_t start = pos + key.size();
    size_t end = req.find("\r\n", start);
    return trim(req.substr(start, end - start));
}

bool setNonBlocking(sock_t fd)
{
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

const size_t kMaxMessage = 4 * 1024 * 1024;

} // namespace

WsServer::WsServer()
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
}

WsServer::~WsServer()
{
    stop();
#ifdef _WIN32
    WSACleanup();
#endif
}

std::string WsServer::getLastError() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    return lastError;
}

bool WsServer::start(int port)
{
    stop();

    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if ((int)fd < 0)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        lastError = "socket() failed";
        return false;
    }
#ifndef _WIN32
    // Lets a restarted Rack rebind while old connections sit in TIME_WAIT.
    // (On Windows SO_REUSEADDR would allow two live listeners, so skip it.)
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
#endif

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(fd, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0)
    {
        SOCK_CLOSE(fd);
        std::lock_guard<std::recursive_mutex> lock(mutex);
        lastError = "port " + std::to_string(port) + " unavailable";
        return false;
    }
    setNonBlocking(fd);

    listenFd = (int)fd;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        lastError.clear();
    }
    running = true;
    thread = std::thread(&WsServer::run, this);
    return true;
}

void WsServer::stop()
{
    if (!running.exchange(false))
        return;
    if (thread.joinable())
        thread.join();

    std::lock_guard<std::recursive_mutex> lock(mutex);
    for (auto& c : clients)
        if (c.fd >= 0)
            SOCK_CLOSE(c.fd);
    clients.clear();
    numClients = 0;
    if (listenFd >= 0)
        SOCK_CLOSE(listenFd);
    listenFd = -1;
}

void WsServer::send(int clientId, const std::string& text)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    for (auto& c : clients)
        if (c.id == clientId && c.open && !c.closing)
            queueFrame(c, 0x1, text);
}

void WsServer::broadcast(const std::string& text)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    for (auto& c : clients)
        if (c.open && !c.closing)
            queueFrame(c, 0x1, text);
}

void WsServer::broadcastBinary(const std::string& bytes)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    for (auto& c : clients)
        if (c.open && !c.closing)
            queueFrame(c, 0x2, bytes);
}

// Must be called with mutex held.
void WsServer::queueFrame(Client& c, int opcode, const std::string& payload)
{
    std::string frame;
    frame.push_back((char)(0x80 | (opcode & 0x0f))); // FIN + opcode
    size_t n = payload.size();
    if (n < 126)
    {
        frame.push_back((char)n);
    }
    else if (n <= 0xffff)
    {
        frame.push_back((char)126);
        frame.push_back((char)((n >> 8) & 0xff));
        frame.push_back((char)(n & 0xff));
    }
    else
    {
        frame.push_back((char)127);
        for (int i = 7; i >= 0; i--)
            frame.push_back((char)(((uint64_t)n >> (i * 8)) & 0xff));
    }
    frame += payload;
    c.out += frame;

    // Try to flush right away so replies don't wait for the next poll tick.
    while (!c.out.empty())
    {
        int sent = ::send(c.fd, c.out.data(), (int)c.out.size(), MSG_NOSIGNAL);
        if (sent > 0)
            c.out.erase(0, (size_t)sent);
        else
            break; // would block or error: poll() will retry / notice
    }
}

void WsServer::closeClient(Client& c)
{
    if (c.fd >= 0)
    {
        SOCK_CLOSE(c.fd);
        c.fd = -1;
    }
}

bool WsServer::handleHandshake(Client& c)
{
    size_t end = c.in.find("\r\n\r\n");
    if (end == std::string::npos)
        return c.in.size() < 16384; // keep waiting unless absurdly large

    std::string req = c.in.substr(0, end + 2);
    c.in.erase(0, end + 4);

    std::string key = header(req, "Sec-WebSocket-Key");
    std::string upgrade = lower(header(req, "Upgrade"));
    if (req.compare(0, 4, "GET ") != 0 || key.empty() || upgrade != "websocket")
    {
        std::string resp = "HTTP/1.1 400 Bad Request\r\n"
                           "Content-Length: 0\r\nConnection: close\r\n\r\n";
        ::send(c.fd, resp.data(), (int)resp.size(), MSG_NOSIGNAL);
        return false;
    }
    c.origin = header(req, "Origin");

    std::string accept =
        base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
    c.out += "HTTP/1.1 101 Switching Protocols\r\n"
             "Upgrade: websocket\r\n"
             "Connection: Upgrade\r\n"
             "Sec-WebSocket-Accept: " +
             accept + "\r\n\r\n";
    c.open = true;
    numClients++;
    if (onOpen)
        onOpen(c.id, c.origin);
    return true;
}

// Parses as many complete frames as are buffered. Returns false to drop.
bool WsServer::handleFrames(Client& c)
{
    while (true)
    {
        if (c.in.size() < 2)
            return true;
        const uint8_t* p = (const uint8_t*)c.in.data();
        bool fin = (p[0] & 0x80) != 0;
        int opcode = p[0] & 0x0f;
        bool masked = (p[1] & 0x80) != 0;
        uint64_t len = p[1] & 0x7f;
        size_t pos = 2;
        if (len == 126)
        {
            if (c.in.size() < 4)
                return true;
            len = ((uint64_t)p[2] << 8) | p[3];
            pos = 4;
        }
        else if (len == 127)
        {
            if (c.in.size() < 10)
                return true;
            len = 0;
            for (int i = 0; i < 8; i++)
                len = (len << 8) | p[2 + i];
            pos = 10;
        }
        if (!masked || len > kMaxMessage)
            return false; // clients must mask (RFC 6455 §5.1)
        if (c.in.size() < pos + 4 + len)
            return true;

        const uint8_t* mask = p + pos;
        pos += 4;
        std::string payload(c.in, pos, (size_t)len);
        for (size_t i = 0; i < payload.size(); i++)
            payload[i] = (char)(payload[i] ^ mask[i % 4]);
        c.in.erase(0, pos + (size_t)len);

        switch (opcode)
        {
        case 0x0: // continuation
            c.frag += payload;
            if (c.frag.size() > kMaxMessage)
                return false;
            if (fin)
            {
                std::string msg;
                msg.swap(c.frag);
                if (onMessage)
                    onMessage(c.id, msg, c.fragBinary);
            }
            break;
        case 0x1:
        case 0x2:
            if (fin)
            {
                if (onMessage)
                    onMessage(c.id, payload, opcode == 0x2);
            }
            else
            {
                c.frag = payload;
                c.fragBinary = opcode == 0x2;
            }
            break;
        case 0x8: // close: echo status and drop once flushed
            queueFrame(c, 0x8, payload.substr(0, 2));
            c.closing = true;
            return true;
        case 0x9: // ping
            queueFrame(c, 0xA, payload);
            break;
        case 0xA: // pong
            break;
        default:
            return false;
        }
    }
}

void WsServer::run()
{
    char buf[8192];
    while (running)
    {
        if (onIdle)
            onIdle();

        std::vector<pollfd> fds;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex);
            pollfd lp;
            lp.fd = (sock_t)listenFd;
            lp.events = POLLIN;
            lp.revents = 0;
            fds.push_back(lp);
            for (auto& c : clients)
            {
                pollfd cp;
                cp.fd = (sock_t)c.fd;
                cp.events = POLLIN | (c.out.empty() ? 0 : POLLOUT);
                cp.revents = 0;
                fds.push_back(cp);
            }
        }

        // Short timeout: stop() is noticed promptly and onIdle runs often
        // enough to stream values to the editor smoothly and to apply code
        // at its agreed ring time within about a millisecond.
        int ready = SOCK_POLL(fds.data(), (unsigned long)fds.size(), 1);
        if (ready <= 0)
            continue;

        std::lock_guard<std::recursive_mutex> lock(mutex);

        // Clients first (indices in fds match clients as they were before
        // any accept below appends to the vector).
        for (size_t i = 1; i < fds.size() && i - 1 < clients.size(); i++)
        {
            Client& c = clients[i - 1];
            short re = fds[i].revents;
            bool drop = false;

            if (re & (POLLERR | POLLHUP | POLLNVAL))
                drop = !(re & POLLIN); // still drain readable data first

            if (re & POLLIN)
            {
                int n = recv(c.fd, buf, sizeof(buf), 0);
                if (n <= 0)
                {
                    if (n == 0 || !SOCK_WOULDBLOCK())
                        drop = true;
                }
                else
                {
                    c.in.append(buf, (size_t)n);
                    if (!c.open)
                        drop = !handleHandshake(c);
                    if (!drop && c.open)
                        drop = !handleFrames(c);
                }
            }

            if (!drop && !c.out.empty() && (re & POLLOUT))
            {
                int sent =
                    ::send(c.fd, c.out.data(), (int)c.out.size(), MSG_NOSIGNAL);
                if (sent > 0)
                    c.out.erase(0, (size_t)sent);
                else if (sent < 0 && !SOCK_WOULDBLOCK())
                    drop = true;
            }

            if (c.closing && c.out.empty())
                drop = true;

            if (drop)
            {
                if (c.open)
                {
                    numClients--;
                    if (onClose)
                        onClose(c.id, "");
                }
                closeClient(c);
            }
        }

        // Remove dropped clients.
        for (size_t i = 0; i < clients.size();)
        {
            if (clients[i].fd < 0)
                clients.erase(clients.begin() + (long)i);
            else
                i++;
        }

        if (fds[0].revents & POLLIN)
        {
            sockaddr_in addr;
            socklen_t alen = sizeof(addr);
            sock_t cfd = accept((sock_t)listenFd, (sockaddr*)&addr, &alen);
            if ((int)cfd >= 0)
            {
                setNonBlocking(cfd);
                int one = 1;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one,
                           sizeof(one));
                Client c;
                c.fd = (int)cfd;
                c.id = nextId++;
                clients.push_back(c);
            }
        }
    }
}
