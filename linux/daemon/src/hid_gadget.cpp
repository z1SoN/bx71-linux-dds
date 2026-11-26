#include "hid_gadget.hpp"
#include "fw.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace bx71 {

namespace {

constexpr size_t   kHidBytes      = 512u;
constexpr uint8_t  kHidVersion    = 1u;
constexpr uint8_t  kTypeAck       = 0x02u;
constexpr uint8_t  kTypeCmd       = 0x03u;
constexpr uint8_t  kTypeWaveChunk = 0x04u;
constexpr uint8_t  kTypeSweepChunk= 0x05u;
constexpr uint8_t  kTypeStart     = 0x10u;
constexpr uint8_t  kTypeStop      = 0x11u;
constexpr uint8_t  kTypeKeepalive = 0x12u;
constexpr size_t   kTokenOffset   = 508u;
constexpr size_t   kTextMax       = 504u;
constexpr uint16_t kWaveSamplesPerChunk = 240u; // 28 + 240*2 = 508
constexpr size_t   kSweepBytesPerChunk  = 492u; // 16 + 492 = 508

void wr16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void wr32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void wrf32(uint8_t *p, float f)
{
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    wr32(p, u);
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

std::vector<std::string> split_csv(const std::string &line)
{
    std::vector<std::string> out;
    std::stringstream ss(line);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' || tok.back() == ' '))
            tok.pop_back();
        out.push_back(tok);
    }
    return out;
}

#ifndef _WIN32
/* Linux f_hid 内核驱动默认只有 4 个 IN 发送槽位 (qlen=4)。
 * 发送 2048 点波形需要连续写 9 个 512B 报告，在 O_NONBLOCK 下第 5 包必遇 EAGAIN；
 * 因此必须用 poll(POLLOUT) 等待 USB 主机取走旧包后再写下一片，保证零丢片。 */
bool write_hid_report(int fd, const uint8_t rep[kHidBytes])
{
    for (int retry = 0; retry < 50; ++retry) {
        ssize_t n = write(fd, rep, kHidBytes);
        if (n == static_cast<ssize_t>(kHidBytes))
            return true;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            pollfd pfd{fd, POLLOUT, 0};
            int pr = poll(&pfd, 1, 50);
            if (pr < 0 && errno != EINTR) return false;
            continue;
        }
        return false;
    }
    return false;
}

void send_ack(int fd, uint32_t token, const std::string &text)
{
    uint8_t rep[kHidBytes]{};
    rep[0] = kTypeAck;
    rep[1] = kHidVersion;
    size_t len = std::min(text.size(), kTextMax);
    wr16(rep + 2, static_cast<uint16_t>(len));
    std::memcpy(rep + 4, text.data(), len);
    wr32(rep + kTokenOffset, token);
    write_hid_report(fd, rep);
}

void send_wave_frame(int fd, uint32_t token, uint32_t frame_id,
                     const bx71_dds_state_t &st, bool is_hw,
                     const std::vector<int16_t> &samples)
{
    const uint16_t total = static_cast<uint16_t>(samples.size());
    const uint16_t chunks = static_cast<uint16_t>((total + kWaveSamplesPerChunk - 1u) / kWaveSamplesPerChunk);
    for (uint16_t c = 0; c < chunks; ++c) {
        const uint16_t offset = static_cast<uint16_t>(c * kWaveSamplesPerChunk);
        const uint16_t n = static_cast<uint16_t>(std::min<uint32_t>(kWaveSamplesPerChunk, total - offset));
        uint8_t rep[kHidBytes]{};
        rep[0] = kTypeWaveChunk;
        rep[1] = kHidVersion;
        rep[2] = static_cast<uint8_t>(st.wave_type & 0xFFu);
        rep[3] = is_hw ? 1u : 0u;
        wr32(rep + 4, frame_id);
        wr16(rep + 8, c);
        wr16(rep + 10, chunks);
        wr16(rep + 12, total);
        wr16(rep + 14, n);
        wr32(rep + 16, st.sample_rate_hz);
        wr32(rep + 20, st.pinc);
        wrf32(rep + 24, static_cast<float>(st.actual_freq_hz));
        for (uint16_t i = 0; i < n; ++i)
            wr16(rep + 28 + 2u * i, static_cast<uint16_t>(samples[offset + i]));
        wr32(rep + kTokenOffset, token);
        if (!write_hid_report(fd, rep)) break;
    }
}

void send_sweep_json(int fd, uint32_t token, uint32_t req_id, const std::string &json_text)
{
    const uint32_t total = static_cast<uint32_t>(json_text.size());
    const uint16_t chunks = static_cast<uint16_t>((total + kSweepBytesPerChunk - 1u) / kSweepBytesPerChunk);
    for (uint16_t c = 0; c < chunks; ++c) {
        const size_t offset = static_cast<size_t>(c) * kSweepBytesPerChunk;
        const uint16_t n = static_cast<uint16_t>(std::min<size_t>(kSweepBytesPerChunk, total - offset));
        uint8_t rep[kHidBytes]{};
        rep[0] = kTypeSweepChunk;
        rep[1] = kHidVersion;
        wr16(rep + 2, n);
        wr32(rep + 4, req_id);
        wr16(rep + 8, c);
        wr16(rep + 10, chunks);
        wr32(rep + 12, total);
        std::memcpy(rep + 16, json_text.data() + offset, n);
        wr32(rep + kTokenOffset, token);
        if (!write_hid_report(fd, rep)) break;
    }
}
#endif

} // namespace

int run_hid_gadget_server(Engine &engine, const std::string &hidg_path,
                          const std::atomic<bool> &shutdown_flag)
{
#ifdef _WIN32
    (void)engine;
    (void)hidg_path;
    (void)shutdown_flag;
    std::fprintf(stderr, "bx71_daemon: --hidg is only available on Linux (/dev/hidg0)\n");
    return 2;
#else
    int fd = open(hidg_path.c_str(), O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        std::fprintf(stderr, "bx71_daemon: failed to open %s: %s\n", hidg_path.c_str(), strerror(errno));
        return 1;
    }
    std::fprintf(stderr, "bx71_daemon: WebHID 512B Gadget active on %s\n", hidg_path.c_str());

    bool session_active = false;
    uint32_t active_token = 0;
    uint32_t frame_seq = 1;
    auto last_hb = std::chrono::steady_clock::now();

    while (!shutdown_flag.load(std::memory_order_acquire)) {
        pollfd pfd{fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 200);
        auto now = std::chrono::steady_clock::now();
        if (session_active &&
            std::chrono::duration_cast<std::chrono::seconds>(now - last_hb).count() >= 15) {
            session_active = false;
            engine.record_trace("HID", "Session heartbeat timeout (15s), paused");
        }
        if (pr <= 0) continue;

        uint8_t rep[kHidBytes]{};
        ssize_t n = read(fd, rep, kHidBytes);
        if (n != static_cast<ssize_t>(kHidBytes) || rep[1] != kHidVersion) continue;

        uint8_t type = rep[0];
        uint32_t token = rd32(rep + kTokenOffset);
        if (token == 0) continue;

        if (type == kTypeStart) {
            session_active = true;
            active_token = token;
            last_hb = now;
            engine.record_trace("HID", "WebHID START token=" + std::to_string(token));
            send_ack(fd, token, "ACK,0,OK,STARTED\r\n");
            continue;
        }
        if (!session_active || token != active_token) continue;
        last_hb = now;

        if (type == kTypeStop) {
            session_active = false;
            engine.record_trace("HID", "WebHID STOP");
            continue;
        }
        if (type == kTypeKeepalive) continue;

        if (type == kTypeCmd) {
            uint16_t len = rd16(rep + 2);
            if (len == 0 || len > kTextMax) {
                send_ack(fd, token, "ACK,0,ERR,BAD_LEN\r\n");
                continue;
            }
            std::string cmd(reinterpret_cast<const char *>(rep + 4), len);
            auto parts = split_csv(cmd);
            if (parts.size() < 2) {
                send_ack(fd, token, "ACK,0,ERR,BAD_CMD\r\n");
                continue;
            }
            const std::string &verb = parts[0];
            const std::string &req_id_str = parts[1];
            uint32_t req_id = static_cast<uint32_t>(std::strtoul(req_id_str.c_str(), nullptr, 10));

            if (verb == "CAPS") {
                bx71_hw_caps_t c{};
                bx71_hw_get_caps(engine.hw(), &c);
                char buf[160];
                std::snprintf(buf, sizeof(buf), "ACK,%u,OK,MAGIC=0x%08X,VER=0x%08X,CAPS=0x%X,HW=%d\r\n",
                              req_id, c.magic, c.pl_version, c.caps_flags,
                              (c.caps_flags & BX71_CAP_SIMULATED) ? 0 : 1);
                send_ack(fd, token, buf);
            } else if (verb == "DDS" && parts.size() >= 6) {
                J j = {
                    {"Wave", parts[2]},
                    {"FrequencyHz", std::strtod(parts[3].c_str(), nullptr)},
                    {"Gain", std::strtod(parts[4].c_str(), nullptr)},
                    {"SampleRateHz", std::strtoul(parts[5].c_str(), nullptr, 10)},
                    {"LoopbackSel", parts.size() >= 7 ? std::atoi(parts[6].c_str()) : 0}
                };
                std::string r = engine.execute("dds_set\n" + j.dump());
                if (r.rfind("!BX71ERROR", 0) == 0) {
                    send_ack(fd, token, "ACK," + req_id_str + ",ERR," + r.substr(11) + "\r\n");
                } else {
                    J jr = J::parse(r);
                    char buf[200];
                    std::snprintf(buf, sizeof(buf), "ACK,%u,OK,WAVE=%s,HZ=%.2f,PINC=%u,FS=%u\r\n",
                                  req_id, jr["Wave"].get<std::string>().c_str(),
                                  jr["ActualFreqHz"].get<double>(),
                                  jr["Pinc"].get<uint32_t>(),
                                  jr["SampleRateHz"].get<uint32_t>());
                    send_ack(fd, token, buf);
                }
            } else if (verb == "CAP" && parts.size() >= 3) {
                uint32_t count = static_cast<uint32_t>(std::strtoul(parts[2].c_str(), nullptr, 10));
                if (count < 64u || count > 4096u || (count & 1u)) {
                    send_ack(fd, token, "ACK," + req_id_str + ",ERR,BAD_COUNT\r\n");
                } else {
                    std::vector<int16_t> samples(count);
                    if (bx71_hw_dds_capture_i16(engine.hw(), samples.data(), count) != 0) {
                        send_ack(fd, token, "ACK," + req_id_str + ",ERR,CAPTURE_FAIL\r\n");
                    } else {
                        bx71_dds_state_t st{};
                        bx71_hw_dds_get_state(engine.hw(), &st);
                        bx71_hw_caps_t c{};
                        bx71_hw_get_caps(engine.hw(), &c);
                        bool is_hw = (c.caps_flags & BX71_CAP_SIMULATED) == 0;
                        send_wave_frame(fd, token, frame_seq++, st, is_hw, samples);
                        send_ack(fd, token, "ACK," + req_id_str + ",OK,FRAME=" + std::to_string(frame_seq - 1) + "\r\n");
                    }
                }
            } else if (verb == "SWEEP" && parts.size() >= 8) {
                J j = {
                    {"ChirpType", parts[2] == "FAST" ? 2 : 1},
                    {"StartFrequencyHz", std::strtod(parts[3].c_str(), nullptr)},
                    {"StopFrequencyHz", std::strtod(parts[4].c_str(), nullptr)},
                    {"DurationSeconds", std::strtod(parts[5].c_str(), nullptr)},
                    {"LevelDbfs", std::strtod(parts[6].c_str(), nullptr)},
                    {"SampleRate", std::atoi(parts[7].c_str())},
                    {"OutputPoints", parts.size() >= 9 ? std::atoi(parts[8].c_str()) : 81}
                };
                std::string r = engine.execute("sweep_loopback\n" + j.dump());
                if (r.rfind("!BX71ERROR", 0) == 0) {
                    send_ack(fd, token, "ACK," + req_id_str + ",ERR," + r.substr(11) + "\r\n");
                } else {
                    // 裁剪大波形，只回传网页绘图需要的紧凑扫频曲线 JSON
                    J full = J::parse(r);
                    J compact = {
                        {"SampleRate", full["Primary"]["SampleRate"]},
                        {"Ch1DelaySamples", full["Primary"]["EstimatedDelaySamples"]},
                        {"Ch1DelayMs", full["Primary"]["EstimatedDelayMs"]},
                        {"Ch2DelaySamples", full["Secondary"]["EstimatedDelaySamples"]},
                        {"Ch2DelayMs", full["Secondary"]["EstimatedDelayMs"]},
                        {"Ch1Points", full["Primary"]["ResponsePoints"]},
                        {"Ch2Points", full["Secondary"]["ResponsePoints"]},
                        {"Ch1GroupDelay", full["Primary"].value("GroupDelay", J(nullptr))},
                        {"Ch1Thd", full["Primary"].value("ThdVsFreqPoints", J::array())},
                        {"Presentation", full["Presentation"]}
                    };
                    send_sweep_json(fd, token, req_id, compact.dump());
                    send_ack(fd, token, "ACK," + req_id_str + ",OK,SWEEP_SENT\r\n");
                }
            } else {
                send_ack(fd, token, "ACK," + req_id_str + ",ERR,UNKNOWN_CMD\r\n");
            }
        }
    }
    close(fd);
    return 0;
#endif
}

} // namespace bx71
