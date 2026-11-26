#include "bx71_engine.hpp"
#include "hid_gadget.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
static constexpr sock_t kInvalidSock = INVALID_SOCKET;
static void close_sock(sock_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
using sock_t = int;
static constexpr sock_t kInvalidSock = -1;
static void close_sock(sock_t s) { close(s); }
#endif

namespace {

std::atomic<bool> g_shutdown{false};
constexpr uint32_t kMaxLocalFrame = 128u * 1024u * 1024u;
constexpr uint32_t kBxsHeaderBytes = 24u;
constexpr uint32_t kBxsChunkBytes  = 60000u;

void signal_handler(int)
{
    g_shutdown.store(true, std::memory_order_release);
    if (auto *eng = bx71::Engine::active_instance())
        eng->request_abort();
}

uint16_t rd16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t rd32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void wr32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

bool read_exact_stream(std::istream &in, uint8_t *dst, size_t n)
{
    in.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(n));
    return static_cast<size_t>(in.gcount()) == n;
}

bool read_exact_sock(sock_t s, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        auto r = recv(s, reinterpret_cast<char *>(dst + got),
                      static_cast<int>(n - got), 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

bool write_exact_sock(sock_t s, const uint8_t *src, size_t n)
{
    size_t sent = 0;
    while (sent < n) {
        auto w = send(s, reinterpret_cast<const char *>(src + sent),
                      static_cast<int>(n - sent), 0);
        if (w <= 0) return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

/* Local protocol (Unix Domain Socket / loopback TCP):
 *   Client sends: [uint32_le payload_bytes] + "<op>\n<json>"
 *   Daemon sends: [uint32_le reply_bytes]   + "<json_or_!BX71ERROR>"
 * Multiple requests can be multiplexed over one persistent connection. */
void handle_local_client(sock_t client, bx71::Engine *engine)
{
    uint8_t len_buf[4];
    while (!g_shutdown.load(std::memory_order_acquire) &&
           read_exact_sock(client, len_buf, 4)) {
        uint32_t len = rd32(len_buf);
        if (len == 0 || len > kMaxLocalFrame) {
            std::string err = "!BX71ERROR\nInvalid local frame length";
            wr32(len_buf, static_cast<uint32_t>(err.size()));
            write_exact_sock(client, len_buf, 4);
            write_exact_sock(client, reinterpret_cast<const uint8_t *>(err.data()), err.size());
            break;
        }
        std::string req(len, '\0');
        if (!read_exact_sock(client, reinterpret_cast<uint8_t *>(req.data()), len))
            break;

        std::string reply = engine->execute(req);
        wr32(len_buf, static_cast<uint32_t>(reply.size()));
        if (!write_exact_sock(client, len_buf, 4) ||
            !write_exact_sock(client, reinterpret_cast<const uint8_t *>(reply.data()), reply.size()))
            break;
    }
    close_sock(client);
}

/* Legacy BXS1 binary framing over stdin/stdout (100% compatible with AP Remix / bx71_service.py). */
int run_bxs1_stdio(bx71::Engine &engine)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::string request, result;
    uint32_t job_id = 0, expected = 0;
    bool uploading = false, ready = false;

    auto send_reply = [](const uint8_t hdr_in[kBxsHeaderBytes], uint32_t status,
                         const uint8_t *body, uint32_t bytes) {
        uint8_t hdr[kBxsHeaderBytes];
        std::memcpy(hdr, hdr_in, 16);
        hdr[4] = 1;
        hdr[5] = 0;
        hdr[7] |= 0x80u;
        wr32(hdr + 16, bytes);
        wr32(hdr + 20, status);
        std::cout.write(reinterpret_cast<const char *>(hdr), kBxsHeaderBytes);
        if (bytes && body)
            std::cout.write(reinterpret_cast<const char *>(body), bytes);
        std::cout.flush();
    };

    uint8_t hdr[kBxsHeaderBytes];
    while (read_exact_stream(std::cin, hdr, kBxsHeaderBytes)) {
        if (std::memcmp(hdr, "BXS1", 4) != 0 || rd16(hdr + 4) != 1) {
            send_reply(hdr, 1, nullptr, 0);
            continue;
        }
        uint16_t op    = rd16(hdr + 6);
        uint32_t id    = rd32(hdr + 8);
        uint32_t count = rd32(hdr + 12);
        uint32_t bytes = rd32(hdr + 16);
        if (bytes > kBxsChunkBytes) {
            send_reply(hdr, 1, nullptr, 0);
            break;
        }
        std::vector<uint8_t> body(bytes);
        if (bytes > 0 && !read_exact_stream(std::cin, body.data(), bytes))
            break;

        if (op == 1) { /* Direct PL product opcode */
            if (count == 0 || bytes != count * 32u) {
                send_reply(hdr, 1, nullptr, 0);
            } else {
                std::vector<double> out(static_cast<size_t>(count) * 2u);
                int rc = bx71_hw_sweep_product(engine.hw(),
                                               reinterpret_cast<const double *>(body.data()),
                                               out.data(), count);
                if (rc == 0)
                    send_reply(hdr, 0, reinterpret_cast<const uint8_t *>(out.data()), count * 16u);
                else
                    send_reply(hdr, 2, nullptr, 0);
            }
        } else if (op == 2) { /* BEGIN */
            if (bytes != 0 || count == 0 || count > kMaxLocalFrame) {
                send_reply(hdr, 1, nullptr, 0);
            } else {
                request.clear();
                request.reserve(count);
                result.clear();
                job_id = id;
                expected = count;
                uploading = true;
                ready = false;
                send_reply(hdr, 0, nullptr, 0);
            }
        } else if (op == 3) { /* UPLOAD */
            if (!uploading || id != job_id || count != request.size() ||
                bytes == 0 || request.size() + bytes > expected) {
                send_reply(hdr, 1, nullptr, 0);
            } else {
                request.append(reinterpret_cast<const char *>(body.data()), bytes);
                send_reply(hdr, 0, nullptr, 0);
            }
        } else if (op == 4) { /* RUN */
            if (id != job_id || count != 0 || bytes != 0) {
                send_reply(hdr, 1, nullptr, 0);
            } else if (ready) {
                uint8_t sz[4];
                wr32(sz, static_cast<uint32_t>(result.size()));
                send_reply(hdr, 0, sz, 4);
            } else if (uploading && request.size() == expected) {
                uploading = false;
                result = engine.execute(request);
                request.clear();
                ready = true;
                uint8_t sz[4];
                wr32(sz, static_cast<uint32_t>(result.size()));
                send_reply(hdr, 0, sz, 4);
            } else {
                send_reply(hdr, 1, nullptr, 0);
            }
        } else if (op == 5) { /* READ */
            if (!ready || id != job_id || bytes != 4) {
                send_reply(hdr, 1, nullptr, 0);
            } else {
                uint32_t len = rd32(body.data());
                if (len == 0 || len > kBxsChunkBytes || count > result.size() || len > result.size() - count) {
                    send_reply(hdr, 1, nullptr, 0);
                } else {
                    send_reply(hdr, 0, reinterpret_cast<const uint8_t *>(result.data()) + count, len);
                }
            }
        } else if (op == 6) { /* ABORT */
            engine.request_abort();
            request.clear();
            result.clear();
            uploading = ready = false;
            send_reply(hdr, 0, nullptr, 0);
        } else {
            send_reply(hdr, 1, nullptr, 0);
        }
    }
    return 0;
}

int run_tcp_server(bx71::Engine &engine, uint16_t port)
{
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#endif
    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == kInvalidSock) return 1;

    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(srv, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(srv, 8) != 0) {
        std::fprintf(stderr, "bx71_daemon: failed to bind 127.0.0.1:%u\n", port);
        close_sock(srv);
        return 1;
    }

    std::fprintf(stderr, "bx71_daemon: listening on tcp://127.0.0.1:%u\n", port);
    while (!g_shutdown.load(std::memory_order_acquire)) {
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == kInvalidSock) continue;
        std::thread(handle_local_client, cli, &engine).detach();
    }
    close_sock(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}

#ifndef _WIN32
int run_unix_server(bx71::Engine &engine, const std::string &path)
{
    unlink(path.c_str());
    sock_t srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv == kInvalidSock) return 1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "bx71_daemon: unix socket path too long\n");
        close_sock(srv);
        return 1;
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(srv, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(srv, 8) != 0) {
        std::fprintf(stderr, "bx71_daemon: failed to bind unix://%s\n", path.c_str());
        close_sock(srv);
        return 1;
    }

    std::fprintf(stderr, "bx71_daemon: listening on unix://%s\n", path.c_str());
    while (!g_shutdown.load(std::memory_order_acquire)) {
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == kInvalidSock) continue;
        std::thread(handle_local_client, cli, &engine).detach();
    }
    close_sock(srv);
    unlink(path.c_str());
    return 0;
}
#endif

void print_usage()
{
    std::fprintf(stderr,
        "Usage: bx71_daemon [--mode auto|hw|sim] [--trace] <transport>\n"
        "Transports:\n"
        "  --hidg <dev_path>        Linux USB ConfigFS f_hid 512B WebHID (/dev/hidg0)\n"
        "  --stdio                  Legacy BXS1 binary protocol over stdin/stdout\n"
        "  --unix <socket_path>     Linux Unix Domain Socket local UI protocol\n"
        "  --tcp <port>             Loopback TCP local protocol (127.0.0.1:<port>)\n"
        "  --once <req> <out>       Run one request file and write response file\n"
        "  --caps                   Print PL/engine capabilities JSON and exit\n"
        "Options:\n"
        "  --trace                  Print live sweep/PL action trace to stderr (or set BX71_TRACE=1)\n");
}

} // namespace

int main(int argc, char **argv)
{
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    bx71_hw_mode_t mode = BX71_HW_MODE_AUTO;
    const char *env_trace = std::getenv("BX71_TRACE");
    bool trace_stderr = (env_trace && env_trace[0] == '1');
    std::string transport;
    std::string arg1, arg2;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "auto") mode = BX71_HW_MODE_AUTO;
            else if (m == "hw" || m == "hardware") mode = BX71_HW_MODE_HARDWARE;
            else if (m == "sim" || m == "emulator") mode = BX71_HW_MODE_SIM;
            else { print_usage(); return 2; }
        } else if (a == "--trace") {
            trace_stderr = true;
        } else if (a == "--stdio" || a == "--caps") {
            transport = a;
        } else if ((a == "--unix" || a == "--tcp" || a == "--hidg") && i + 1 < argc) {
            transport = a;
            arg1 = argv[++i];
        } else if (a == "--once" && i + 2 < argc) {
            transport = a;
            arg1 = argv[++i];
            arg2 = argv[++i];
        } else {
            print_usage();
            return 2;
        }
    }

    if (transport.empty()) {
        print_usage();
        return 2;
    }

    bx71::Engine engine(mode, trace_stderr);
    if (!engine.is_open()) {
        std::fprintf(stderr, "bx71_daemon: failed to initialize hardware/sim backend\n");
        return 1;
    }

    if (transport == "--caps") {
        std::cout << engine.execute("capabilities\n{}") << "\n";
        return 0;
    }
    if (transport == "--hidg") {
        return bx71::run_hid_gadget_server(engine, arg1, g_shutdown);
    }
    if (transport == "--stdio") {
        return run_bxs1_stdio(engine);
    }
    if (transport == "--tcp") {
        return run_tcp_server(engine, static_cast<uint16_t>(std::atoi(arg1.c_str())));
    }
    if (transport == "--unix") {
#ifdef _WIN32
        std::fprintf(stderr, "bx71_daemon: --unix is only supported on Linux; use --tcp on Windows\n");
        return 2;
#else
        return run_unix_server(engine, arg1);
#endif
    }
    if (transport == "--once") {
        std::ifstream in(arg1, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "bx71_daemon: cannot open %s\n", arg1.c_str());
            return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string reply = engine.execute(ss.str());
        std::ofstream out(arg2, std::ios::binary);
        if (!out) {
            std::fprintf(stderr, "bx71_daemon: cannot write %s\n", arg2.c_str());
            return 1;
        }
        out.write(reply.data(), static_cast<std::streamsize>(reply.size()));
        return 0;
    }
    return 2;
}
