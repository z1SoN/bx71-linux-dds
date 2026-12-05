#include "fw.hpp"
#include <cstdlib>
#include <cstring>
#include <new>

namespace {
constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr size_t max_document = 128u * 1024 * 1024;

unsigned decode_digit(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    throw std::invalid_argument("Invalid waveform Base64");
}
int copy_reply(const char *data, size_t n, unsigned char **output, size_t *size) {
    if (n > max_document) return -1;
    auto *copy = static_cast<unsigned char *>(std::malloc(n));
    if (!copy) return -1;
    std::memcpy(copy, data, n);
    *output = copy;
    *size = n;
    return 0;
}
}

Wave wave(const J &encoded) {
    static_assert(sizeof(double) == 8, "Binary64 is required");
    const auto &s = encoded.get_ref<const std::string &>();
    if (s.empty()) return {};
    if (s.size() % 4 || s.size() > max_document) throw std::invalid_argument("Invalid waveform length");
    size_t bytes = s.size() / 4 * 3 - (s.back() == '=') - (s[s.size()-2] == '=');
    if (bytes % 8) throw std::invalid_argument("Incomplete binary64 sample");
    Wave samples(bytes / 8);
    auto *dst = reinterpret_cast<unsigned char *>(samples.data());
    size_t j = 0;
    for (size_t i = 0; i < s.size(); i += 4) {
        if ((i & 65535) == 0) checkpoint();
        const bool pad2 = s[i+2] == '=', pad3 = s[i+3] == '=';
        if ((pad2 || pad3) && (i + 4 != s.size() || (pad2 && !pad3)))
            throw std::invalid_argument("Invalid waveform padding");
        unsigned value = (decode_digit(s[i]) << 18) | (decode_digit(s[i+1]) << 12)
                       | ((pad2 ? 0 : decode_digit(s[i+2])) << 6) | (pad3 ? 0 : decode_digit(s[i+3]));
        dst[j++] = static_cast<unsigned char>(value >> 16);
        if (!pad2) dst[j++] = static_cast<unsigned char>(value >> 8);
        if (!pad3) dst[j++] = static_cast<unsigned char>(value);
    }
    return samples;
}

J packed(const Wave &values) {
    const auto *p = reinterpret_cast<const unsigned char *>(values.data());
    size_t bytes = values.size() * sizeof(double);
    std::string result((bytes + 2) / 3 * 4, '=');
    for (size_t i = 0, j = 0; i < bytes; i += 3, j += 4) {
        if ((i & 65535) == 0) checkpoint();
        unsigned v = static_cast<unsigned>(p[i]) << 16;
        if (i + 1 < bytes) v |= static_cast<unsigned>(p[i+1]) << 8;
        if (i + 2 < bytes) v |= p[i+2];
        result[j] = alphabet[v >> 18]; result[j+1] = alphabet[(v >> 12) & 63];
        if (i + 1 < bytes) result[j+2] = alphabet[(v >> 6) & 63];
        if (i + 2 < bytes) result[j+3] = alphabet[v & 63];
    }
    return J(std::move(result));
}

extern "C" int bx71_job(const unsigned char *input, size_t size, unsigned char **output, size_t *out_size) {
    if (!input || !output || !out_size || size == 0 || size > max_document) return -1;
    *output = nullptr;
    *out_size = 0;
    try {
        const auto *nl = std::find(input, input + std::min(size, size_t(32)), '\n');
        if (nl == input + std::min(size, size_t(32))) throw std::invalid_argument("Missing operation");
        std::string op(reinterpret_cast<const char *>(input), nl - input);
        // Windows 保存的回放文件常用 CRLF，与 TCP 入口接受同一种操作名。
        if (!op.empty() && op.back()=='\r') op.pop_back();
        auto guard = [](int depth, J::parse_event_t, J &) {
            if (depth > 64) throw std::invalid_argument("Request is too deeply nested");
            return true;
        };
        J response;
        {
            J request = J::parse(nl + 1, input + size, guard);
            checkpoint();
            if (op == "prepare") response = fw_prepare(request);
            else if (op == "window") response = fw_window(request);
            else if (op == "open-loop") response = fw_open_loop(request);
            else if (op == "measure") response = fw_measure(request);
            else if (op == "present") response = fw_present(request);
            else throw std::invalid_argument("Unknown measurement operation");
        }
        const std::string reply = response.dump();
        response = nullptr;
        return copy_reply(reply.data(), reply.size(), output, out_size);
    } catch (const std::exception &e) {
        char error[320] = "!BX71ERROR\n";
        std::strncat(error, e.what(), sizeof(error) - std::strlen(error) - 1);
        return copy_reply(error, std::strlen(error), output, out_size);
    }
}
