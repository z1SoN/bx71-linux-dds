/* ============================================================================
 * main.cpp — bx71_daemon 常驻测量服务统一入口
 *
 * 运行方式（共享同一个 bx71::Engine 实例与 libbx71_hw 硬件句柄）：
 *   1. --hidg /dev/hidg0 : 板端主模式，通过 512B USB Custom HID 直接服务 Chrome/Edge WebHID；
 *   2. --tcp <port>      : PC 本机联调模式，配合 web/server.mjs 的 /api/rpc 脱离板卡验证算法；
 *   3. --unix <sock>     : 板端本地 Unix Domain Socket，供 J3 触摸屏本地 GUI 进程通信；
 *   4. --caps / --once   : 单次自检能力探测或单条请求调试（上板排错利器）。
 * ============================================================================ */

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
#include <poll.h>
#include <unistd.h>
using sock_t = int;
static constexpr sock_t kInvalidSock = -1;
static void close_sock(sock_t s) { close(s); }
#endif

namespace {

std::atomic<bool> g_shutdown{false};
constexpr uint32_t kMaxLocalFrame = 128u * 1024u * 1024u;

void signal_handler(int)
{
    g_shutdown.store(true, std::memory_order_release);
    if (auto *eng = bx71::Engine::active_instance())
        eng->request_abort();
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

bool read_exact_sock(sock_t s, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
#ifndef _WIN32
        pollfd input{s, POLLIN, 0};
        if (g_shutdown.load()) return false;
        if (poll(&input, 1, 200) == 0) continue;
#endif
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
    bx71::BenchHistory monitor;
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

        std::string reply = engine->execute(req, &monitor);
        wr32(len_buf, static_cast<uint32_t>(reply.size()));
        if (!write_exact_sock(client, len_buf, 4) ||
            !write_exact_sock(client, reinterpret_cast<const uint8_t *>(reply.data()), reply.size()))
            break;
    }
    close_sock(client);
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
int run_unix_server(bx71::Engine &engine, const std::string &path, const std::string &hid = {})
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
    int result = 0;
    std::thread gadget;
    if (!hid.empty()) {
        // 临时上板重启时可在面板接管唯一的本地连接前恢复两路数字输出。
        // 复用正常的 io_set 参数校验和一次性提交，不把 USB 会话设为这些输出所有者。
        const char *initial = std::getenv("BX71_PANEL_IO");
        const auto enabled = initial && *initial
            ? engine.execute(std::string("io_set\n") + initial)
            : engine.execute("dds_enable\n{\"Enabled\":true}");
        if (enabled.find("!BX71ERROR") == 0) {
            std::fprintf(stderr, "%s\n", enabled.c_str());
            close_sock(srv);
            unlink(path.c_str());
            return 1;
        }
        gadget = std::thread([&] {
            result = bx71::run_hid_gadget_server(engine, hid, g_shutdown);
            g_shutdown.store(true);
        });
    }
    while (!g_shutdown.load()) {
        pollfd input{srv, POLLIN, 0};
        if (poll(&input, 1, 200) <= 0) continue;
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == kInvalidSock) continue;
        if (gadget.joinable()) {
            // One local panel. Finish its request before destroying the shared engine.
            timeval timeout{2, 0};
            setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            handle_local_client(cli, &engine);
        } else {
            std::thread(handle_local_client, cli, &engine).detach();
        }
    }
    if (gadget.joinable()) gadget.join();
    close_sock(srv);
    unlink(path.c_str());
    return result;
}
#endif

void print_usage()
{
    std::fprintf(stderr,
        "Usage: bx71_daemon [--mode hw|sim] [--trace] <transport>\n"
        "Transports:\n"
        "  --hidg <dev_path> [--panel-socket PATH]  Linux USB ConfigFS f_hid 512B WebHID (/dev/hidg0)\n"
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

    // 只有显式 --mode sim 才能产生模拟结果。硬件打开失败不能伪装成测量成功。
    bx71_hw_mode_t mode = BX71_HW_MODE_HARDWARE;
    const char *env_trace = std::getenv("BX71_TRACE");
    bool trace_stderr = (env_trace && env_trace[0] == '1');
    std::string panel_socket;
    std::string transport;
    std::string arg1, arg2;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "hw") mode = BX71_HW_MODE_HARDWARE;
            else if (m == "sim") mode = BX71_HW_MODE_SIM;
            else { print_usage(); return 2; }
        } else if (a == "--trace") {
            trace_stderr = true;
        } else if (a == "--caps") {
            transport = a;
#ifndef _WIN32
        } else if (a == "--panel-socket" && i + 1 < argc) {
            panel_socket = argv[++i];
#endif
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

    if (transport.empty() || (!panel_socket.empty() && transport != "--hidg")) {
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
#ifndef _WIN32
        if (!panel_socket.empty()) {
            std::signal(SIGPIPE, SIG_IGN);
            return run_unix_server(engine, panel_socket, arg1);
        }
#endif
        return bx71::run_hid_gadget_server(engine, arg1, g_shutdown);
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
