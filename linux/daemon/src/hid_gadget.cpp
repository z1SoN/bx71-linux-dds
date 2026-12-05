/* ============================================================================
 * hid_gadget.cpp — 板端 512 字节高速 USB Custom HID 协议栈（/dev/hidg0）
 *
 * 物理工作机制：
 *   1. 底层依托 Linux 内核官方 ConfigFS f_hid 驱动（setup_usb_hid.sh 创建 /dev/hidg0），
 *      对应硬件为 BX71 板载 USB3320 ULPI PHY (USB 2.0 High-Speed, 480 Mbps)。
 *   2. 每次 read()/write() 固定传输 512 字节原始 HID 报告（无 Report ID），布局如下：
 *        [0]        消息类型：START(0x10) / STOP(0x11) / KEEPALIVE(0x12)
 *                            COMMAND(0x03) / ACK(0x02)
 *                            SNAPSHOT_PAGE(0x06，扫频快照分页)
 *                            SWEEP_CHUNK(0x05, 每包 492 字节 UTF-8 JSON 分片)
 *        [1]        HID 报告格式 = 1，测量协议由 CAPS 的 PROTO 标识
 *        [2..507]   载荷区（共 506 字节）
 *        [508..511] uint32 token（浏览器每次重连随机生成的会话号，过滤重连前的迟到旧包）
 *   3. 关键驱动细节（为什么写包必须带 poll(POLLOUT)）：
 *      Linux f_hid 内核驱动一次仅允许 1 个在途 IN 传输 (write_pending)，
 *      在 O_NONBLOCK 模式下连发 9 包波形或 ~40 包扫频 JSON 时，第 2 包会立即返回 EAGAIN，
 *      必须用 poll(POLLOUT) 挂起等待 USB 主机取走上一包（通常 < 1 ms），才能做到零丢包。
 * ============================================================================ */

#include "hid_gadget.hpp"
#include "fw.hpp"

#include <chrono>
#include <charconv>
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
constexpr uint8_t  kTypeSweepChunk= 0x05u;
constexpr uint8_t  kTypeSnapshotPage = 0x06u;
constexpr uint8_t  kTypeStart     = 0x10u;
constexpr uint8_t  kTypeStop      = 0x11u;
constexpr uint8_t  kTypeKeepalive = 0x12u;
constexpr size_t   kTokenOffset   = 508u;
constexpr size_t   kTextMax       = 504u;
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

bool parse_u32(const std::string &text, uint32_t &value)
{
    const char *end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

// A page is produced only after the browser requests it. A repeated read
// returns the same bytes until the next snapshot, even if more points finish.
bool send_snapshot_page(int fd, uint32_t token, uint32_t request_id,
                        uint32_t snapshot_id, uint32_t offset, const std::string &snapshot)
{
    const auto count = std::min<size_t>(kSweepBytesPerChunk, snapshot.size() - offset);
    uint8_t rep[kHidBytes]{};
    rep[0] = kTypeSnapshotPage;
    rep[1] = kHidVersion;
    wr16(rep + 2, static_cast<uint16_t>(count));
    wr32(rep + 4, request_id);
    wr32(rep + 8, snapshot_id);
    wr32(rep + 12, offset);
    std::memcpy(rep + 16, snapshot.data() + offset, count);
    wr32(rep + kTokenOffset, token);
    return write_hid_report(fd, rep);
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

// IO 回包按请求号分片，扫频结果另走固定快照分页。
bool send_sweep_json(int fd, uint32_t token, uint32_t req_id, const std::string &json_text)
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
        if (!write_hid_report(fd, rep)) return false;
    }
    return true;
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
    uint64_t session_job = 0;
    uint32_t snapshot_id = 0;
    std::string snapshot;
    auto stop_session = [&] {
        if (session_job) engine.execute("rf_cancel\n" + J{{"JobId",session_job}}.dump());
        session_job=0;
        snapshot.clear();
        engine.hid_dds_gate(false, true);
    };
    auto last_hb = std::chrono::steady_clock::now();

    while (!shutdown_flag.load(std::memory_order_acquire)) {
        pollfd pfd{fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 200);
        auto now = std::chrono::steady_clock::now();
        if (session_active &&
            std::chrono::duration_cast<std::chrono::seconds>(now - last_hb).count() >= 15) {
            stop_session();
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
            if (session_active && token != active_token) stop_session();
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
            stop_session();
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

            if (verb=="IOGET" || verb=="IOSET" || verb=="IOCAP") {
                // The first two fields are CSV. Keep the full JSON tail including commas.
                const size_t pos=cmd.find(',',cmd.find(',')+1);
                const std::string body=pos==std::string::npos?"{}":cmd.substr(pos+1);
                const auto result=engine.hid_io(verb=="IOGET"?"io_status":verb=="IOSET"?"io_set":"io_capture",body);
                std::string status;
                if(result.rfind("!BX71ERROR\n",0)==0) status="ERR,"+result.substr(11);
                else status=send_sweep_json(fd,token,req_id,result)?"OK,IO_SENT":"ERR,IO_TRANSFER";
                send_ack(fd,token,"ACK,"+req_id_str+","+status+"\r\n");
            } else if (verb == "CAPS") {
                bx71_hw_caps_t c{};
                bx71_hw_get_caps(engine.hw(), &c);
                char buf[160];
                std::snprintf(buf, sizeof(buf), "ACK,%u,OK,MAGIC=0x%08X,VER=0x%08X,CAPS=0x%X,HW=%d,DDS_ON=%d,RF_PAGE=1,PRECISE=1,STEP_MODE=1,METERS=1,PROTO=3\r\n",
                              req_id, c.magic, c.pl_version, c.caps_flags,
                              (c.caps_flags & BX71_CAP_SIMULATED) ? 0 : 1, bx71_hw_dds_is_enabled(engine.hw()) == 1);
                send_ack(fd, token, buf);
            } else if (verb == "DDSRUN" && parts.size()==3 && (parts[2]=="0" || parts[2]=="1")) {
                const bool ok=engine.hid_dds_gate(parts[2]=="1");
                send_ack(fd,token,"ACK,"+req_id_str+(ok ? ",OK,DDS_ON="+parts[2] :
                         ",ERR,DDS gate write/readback failed")+"\r\n");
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
            } else if (verb == "RF" && parts.size()>=3 && parts.size()==(parts[2]=="stepped" ? 14u : 13u)) {
                J start = J::parse(parts[3], nullptr, false);
                J stop = J::parse(parts[4], nullptr, false);
                J points = J::parse(parts[5], nullptr, false);
                if (!start.is_number() || !stop.is_number() || !points.is_number_integer()) {
                    send_ack(fd, token, "ACK," + req_id_str + ",ERR,Invalid RF frequency or point count\r\n");
                    continue;
                }
                J request = {{"Mode", parts[2]}, {"StartHz", start}, {"StopHz", stop},
                             {"Points", points}, {"Dut", parts[6]}};
                request["Estimator"]=parts[7];
                {
                    auto frames=J::parse(parts[8],nullptr,false);
                    if (!frames.is_number_integer()) {
                        send_ack(fd,token,"ACK,"+req_id_str+",ERR,Invalid Welch frame count\r\n");
                        continue;
                    }
                    request["WelchFrames"]=frames;
                    {
                        uint32_t matrix,out,ref,resp;
                        if(!parse_u32(parts[9],matrix)||matrix>1||!parse_u32(parts[10],out)||out<1||out>2||
                           !parse_u32(parts[11],ref)||ref>2||!parse_u32(parts[12],resp)||resp>2){
                            send_ack(fd,token,"ACK,"+req_id_str+",ERR,Invalid sweep routing\r\n");continue;
                        }
                        request["Routing"]={{"Matrix",matrix!=0},{"Output",out},{"Reference",ref},{"Response",resp}};
                        request["ApplyCalibration"]=true;
                        if(parts[2]=="stepped"){
                            const auto profile=parts[13];
                            if(profile!="fast" && profile!="flat" && profile!="average" && profile!="harmonics"){
                                send_ack(fd,token,"ACK,"+req_id_str+",ERR,Invalid stepped profile\r\n");
                                continue;
                            }
                            request["SettlingAlgorithm"]=profile=="fast" ? "none" :
                                profile=="average" ? "average" : "flat";
                            request["Harmonics"]=profile=="harmonics" ? 5 : 0;
                        }
                    }
                }
                std::string r=engine.execute("rf_begin\n"+request.dump());
                std::string status;
                if (r.rfind("!BX71ERROR\n",0)==0) status="ERR,"+r.substr(11);
                else {
                    session_job=J::parse(r).at("JobId").get<uint64_t>();
                    snapshot.clear();
                    status="OK,JOB="+std::to_string(session_job);
                }
                send_ack(fd,token,"ACK,"+req_id_str+","+status+"\r\n");
            } else if (verb=="RFSNAPSHOT" && parts.size()==4) {
                uint32_t since;
                J id=J::parse(parts[2],nullptr,false);
                std::string status;
                if (!session_job || id!=session_job || !parse_u32(parts[3],since)) {
                    status="ERR,Invalid session job or point cursor";
                } else {
                    std::string reply=engine.execute("rf_poll\n"+J{{"JobId",id},{"SincePoint",since}}.dump());
                    if (reply.rfind("!BX71ERROR\n",0)==0) status="ERR,"+reply.substr(11);
                    else {
                        const auto state=J::parse(reply).at("State").get<std::string>();
                        snapshot=std::move(reply);
                        snapshot_id=req_id;
                        status="OK,BYTES="+std::to_string(snapshot.size())+",STATE="+state;
                    }
                }
                send_ack(fd,token,"ACK,"+req_id_str+","+status+"\r\n");
            } else if (verb=="RFREAD" && parts.size()==4) {
                uint32_t requested_snapshot, offset;
                if (snapshot.empty() || !parse_u32(parts[2],requested_snapshot) ||
                    requested_snapshot!=snapshot_id || !parse_u32(parts[3],offset) ||
                    offset%kSweepBytesPerChunk!=0 || offset>=snapshot.size()) {
                    send_ack(fd,token,"ACK,"+req_id_str+",ERR,Invalid snapshot or page offset\r\n");
                } else if (!send_snapshot_page(fd,token,req_id,snapshot_id,offset,snapshot)) {
                    send_ack(fd,token,"ACK,"+req_id_str+",ERR,RF_PAGE_TRANSFER\r\n");
                }
            } else if (verb=="RFCANCEL" && parts.size()==3) {
                J id=J::parse(parts[2],nullptr,false);
                if (!session_job || id!=session_job) {
                    send_ack(fd,token,"ACK,"+req_id_str+",ERR,Unknown session job\r\n");
                    continue;
                }
                snapshot.clear();
                auto raw=engine.execute("rf_cancel\n"+J{{"JobId",id}}.dump());
                const std::string status=raw.rfind("!BX71ERROR\n",0)==0 ?
                    "ERR,"+raw.substr(11) : "OK,CANCEL_REQUESTED";
                send_ack(fd,token,"ACK,"+req_id_str+","+status+"\r\n");
            } else {
                send_ack(fd, token, "ACK," + req_id_str + ",ERR,UNKNOWN_CMD\r\n");
            }
        }
    }
    stop_session();
    close(fd);
    return 0;
#endif
}

} // namespace bx71
