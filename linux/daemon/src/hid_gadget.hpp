#pragma once

#include "bx71_engine.hpp"
#include <atomic>
#include <string>

namespace bx71 {

/* 512 字节 USB 2.0 High-Speed Custom HID 报告协议服务（基于 Linux 内核官方 f_hid -> /dev/hidg0）。
 * 协议结构沿用 ADS1115_TestProject 的 WebHID 设计：
 *   - 无 Report ID，单包固定 512 字节小端编码；
 *   - report[0] = 消息类型 (0x10 START / 0x11 STOP / 0x12 KEEPALIVE / 0x03 CMD / 0x02 ACK / 0x05 SWEEP_CHUNK / 0x06 SNAPSHOT_PAGE)
 *   - report[1] = 协议版本 1
 *   - report[508..511] = uint32_le 会话编号 token（屏蔽旧连接迟到包）
 */
int run_hid_gadget_server(Engine &engine, const std::string &hidg_path,
                          const std::atomic<bool> &shutdown_flag);

} // namespace bx71
