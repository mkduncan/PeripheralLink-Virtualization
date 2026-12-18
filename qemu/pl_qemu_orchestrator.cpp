/*
 * PeripheralLink-Virtualization — Full-System Emulation QEMU QMP Orchestrator (V4).
 */

#include "pl_qemu_orchestrator.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  if defined(_MSC_VER) || defined(__clang__)
#    pragma comment(lib, "ws2_32.lib")
#  endif
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <csignal>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <sys/un.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace pl::virt::qemu {

namespace {

constexpr size_t kMaxJsonDepth = 32u;

#if defined(_WIN32)
struct WinsockGuard {
    bool initialized{false};
    int last_error{0};

    WinsockGuard() {
        WSADATA wsa{};
        int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (rc == 0) {
            initialized = true;
        } else {
            last_error = rc;
        }
    }
    ~WinsockGuard() {
        if (initialized) {
            WSACleanup();
        }
    }
};

const WinsockGuard& ensure_winsock() {
    static const WinsockGuard guard;
    return guard;
}

SOCKET to_native_socket(intptr_t h) noexcept {
    return (h == -1) ? INVALID_SOCKET : static_cast<SOCKET>(h);
}

intptr_t from_native_socket(SOCKET s) noexcept {
    return (s == INVALID_SOCKET) ? static_cast<intptr_t>(-1) : static_cast<intptr_t>(s);
}

void close_native_socket(intptr_t& h) noexcept {
    if (h != -1) {
        ::closesocket(to_native_socket(h));
        h = -1;
    }
}

int last_socket_error() noexcept {
    return ::WSAGetLastError();
}

bool set_nonblocking(SOCKET s, bool nonblocking) noexcept {
    u_long mode = nonblocking ? 1u : 0u;
    return ::ioctlsocket(s, FIONBIO, &mode) == 0;
}
#else
int to_native_socket(intptr_t h) noexcept {
    return static_cast<int>(h);
}

void close_native_socket(intptr_t& h) noexcept {
    if (h != -1) {
        ::close(static_cast<int>(h));
        h = -1;
    }
}

bool set_nonblocking(int fd, bool nonblocking) noexcept {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    int updated = nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(fd, F_SETFL, updated) == 0;
}
#endif

bool contains_control_chars(std::string_view s) noexcept {
    for (unsigned char c : s) {
        if (c < 0x20u || c == 0x7Fu) return true;
    }
    return false;
}

bool is_safe_option_token(std::string_view s) noexcept {
    if (s.empty() || s.size() > 512u || contains_control_chars(s)) return false;
    return s.find(',') == std::string_view::npos;
}

bool is_loopback_host(std::string_view host) noexcept {
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string format_hex_u32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%x", v);
    return std::string(buf);
}

/* ---------- Bounded RFC 8259 JSON Parser ---------- */

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    std::expected<QmpJson, QmpError> parse_root() {
        skip_ws();
        auto val = parse_value(0);
        if (!val) return val;
        skip_ws();
        if (pos_ != input_.size()) {
            return make_error("Trailing unexpected characters after JSON value");
        }
        return val;
    }

private:
    std::unexpected<QmpError> make_error(std::string msg) const {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {}, std::move(msg)});
    }

    void skip_ws() noexcept {
        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    std::expected<QmpJson, QmpError> parse_value(size_t depth) {
        if (depth > kMaxJsonDepth) {
            return make_error("JSON nesting depth exceeded maximum bound");
        }
        skip_ws();
        if (pos_ >= input_.size()) {
            return make_error("Unexpected end of JSON input");
        }
        char c = input_[pos_];
        switch (c) {
            case '{': return parse_object(depth + 1);
            case '[': return parse_array(depth + 1);
            case '"': {
                auto s = parse_string();
                if (!s) return std::unexpected(s.error());
                return QmpJson(std::move(*s));
            }
            case 't': return parse_literal("true", QmpJson(true));
            case 'f': return parse_literal("false", QmpJson(false));
            case 'n': return parse_literal("null", QmpJson(nullptr));
            default:
                if (c == '-' || (c >= '0' && c <= '9')) {
                    return parse_number();
                }
                return make_error(std::string("Unexpected character in JSON: '") + c + "'");
        }
    }

    std::expected<QmpJson, QmpError> parse_literal(std::string_view lit, QmpJson result) {
        if (input_.substr(pos_, lit.size()) != lit) {
            return make_error(std::string("Malformed JSON literal; expected ") + std::string(lit));
        }
        pos_ += lit.size();
        return result;
    }

    std::expected<std::string, QmpError> parse_string() {
        if (pos_ >= input_.size() || input_[pos_] != '"') {
            return make_error("Expected opening quote for JSON string");
        }
        ++pos_;
        std::string out;
        while (pos_ < input_.size()) {
            unsigned char c = static_cast<unsigned char>(input_[pos_++]);
            if (c == '"') {
                return out;
            }
            if (c < 0x20u) {
                return make_error("Unescaped control character in JSON string");
            }
            if (c == '\\') {
                if (pos_ >= input_.size()) {
                    return make_error("Unterminated escape sequence in JSON string");
                }
                char esc = input_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > input_.size()) {
                            return make_error("Incomplete \\uXXXX escape in JSON string");
                        }
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            int nib = hex_nibble(input_[pos_++]);
                            if (nib < 0) return make_error("Invalid hex digit in \\uXXXX escape");
                            cp = (cp << 4) | static_cast<uint32_t>(nib);
                        }
                        if (cp <= 0x7Fu) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp <= 0x7FFu) {
                            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        } else {
                            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                        }
                        break;
                    }
                    default:
                        return make_error("Invalid JSON escape sequence");
                }
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        return make_error("Unterminated JSON string");
    }

    std::expected<QmpJson, QmpError> parse_number() {
        size_t start = pos_;
        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        if (pos_ >= input_.size()) return make_error("Malformed JSON number");
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        } else {
            return make_error("Malformed JSON number");
        }

        bool is_float = false;
        if (pos_ < input_.size() && input_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return make_error("Malformed JSON fraction");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return make_error("Malformed JSON exponent");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }

        std::string_view token = input_.substr(start, pos_ - start);
        if (!is_float) {
            int64_t ival = 0;
            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), ival);
            if (ec == std::errc{} && ptr == token.data() + token.size()) {
                return QmpJson(ival);
            }
        }

        double dval = 0.0;
        std::string tmp(token);
        char* end_ptr = nullptr;
        dval = std::strtod(tmp.c_str(), &end_ptr);
        if (!end_ptr || static_cast<size_t>(end_ptr - tmp.c_str()) != tmp.size() || !std::isfinite(dval)) {
            return make_error("JSON number out of representable range");
        }
        return QmpJson(dval);
    }

    std::expected<QmpJson, QmpError> parse_array(size_t depth) {
        ++pos_; // consume '['
        QmpJson::Array arr;
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == ']') {
            ++pos_;
            return QmpJson(std::move(arr));
        }
        while (true) {
            auto elem = parse_value(depth);
            if (!elem) return elem;
            arr.push_back(std::move(*elem));
            skip_ws();
            if (pos_ >= input_.size()) return make_error("Unterminated JSON array");
            if (input_[pos_] == ']') {
                ++pos_;
                return QmpJson(std::move(arr));
            }
            if (input_[pos_] != ',') {
                return make_error("Expected ',' or ']' in JSON array");
            }
            ++pos_;
        }
    }

    std::expected<QmpJson, QmpError> parse_object(size_t depth) {
        ++pos_; // consume '{'
        QmpJson::Object obj;
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            return QmpJson(std::move(obj));
        }
        while (true) {
            skip_ws();
            auto key = parse_string();
            if (!key) return std::unexpected(key.error());
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
                return make_error("Expected ':' after object key in JSON");
            }
            ++pos_;
            auto val = parse_value(depth);
            if (!val) return val;
            obj.insert_or_assign(std::move(*key), std::move(*val));
            skip_ws();
            if (pos_ >= input_.size()) return make_error("Unterminated JSON object");
            if (input_[pos_] == '}') {
                ++pos_;
                return QmpJson(std::move(obj));
            }
            if (input_[pos_] != ',') {
                return make_error("Expected ',' or '}' in JSON object");
            }
            ++pos_;
        }
    }

    std::string_view input_;
    size_t pos_{0};
};

void append_escaped_json_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void serialize_json_into(std::string& out, const QmpJson& j) {
    if (j.is_null()) {
        out += "null";
    } else if (const auto* b = std::get_if<bool>(&j.value)) {
        out += (*b ? "true" : "false");
    } else if (const auto* i = std::get_if<int64_t>(&j.value)) {
        out += std::to_string(*i);
    } else if (const auto* d = std::get_if<double>(&j.value)) {
        if (!std::isfinite(*d)) {
            out += "null";
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", *d);
            out += buf;
        }
    } else if (const auto* s = std::get_if<std::string>(&j.value)) {
        append_escaped_json_string(out, *s);
    } else if (const auto* arr = std::get_if<QmpJson::Array>(&j.value)) {
        out.push_back('[');
        for (size_t idx = 0; idx < arr->size(); ++idx) {
            if (idx > 0) out.push_back(',');
            serialize_json_into(out, (*arr)[idx]);
        }
        out.push_back(']');
    } else if (const auto* obj = std::get_if<QmpJson::Object>(&j.value)) {
        out.push_back('{');
        bool first = true;
        for (const auto& [k, v] : *obj) {
            if (!first) out.push_back(',');
            first = false;
            append_escaped_json_string(out, k);
            out.push_back(':');
            serialize_json_into(out, v);
        }
        out.push_back('}');
    }
}

std::string build_chardev_cli_arg(
    std::string_view chardev_id,
    ChardevBackendKind kind,
    std::string_view host,
    uint16_t port,
    std::string_view path,
    bool server,
    bool wait) {
    std::string arg;
    switch (kind) {
        case ChardevBackendKind::TcpSocket:
            arg = "socket,id=" + std::string(chardev_id) +
                  ",host=" + std::string(host) +
                  ",port=" + std::to_string(port) +
                  ",server=" + (server ? "on" : "off") +
                  ",wait=" + (wait ? "on" : "off");
            break;
        case ChardevBackendKind::UnixSocket:
            arg = "socket,id=" + std::string(chardev_id) +
                  ",path=" + std::string(path) +
                  ",server=" + (server ? "on" : "off") +
                  ",wait=" + (wait ? "on" : "off");
            break;
        case ChardevBackendKind::File:
            arg = "file,id=" + std::string(chardev_id) +
                  ",path=" + std::string(path);
            break;
    }
    return arg;
}

std::expected<void, QmpError> validate_chardev_spec(
    std::string_view chardev_id,
    ChardevBackendKind kind,
    std::string_view host,
    uint16_t port,
    std::string_view path) {
    if (!is_valid_qemu_id(chardev_id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Invalid chardev id: " + std::string(chardev_id)});
    }
    if (kind == ChardevBackendKind::TcpSocket) {
        if (!is_safe_option_token(host) || port == 0) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid TCP socket host/port for chardev: " + std::string(chardev_id)});
        }
    } else {
        if (!is_safe_option_token(path)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid filesystem/socket path for chardev: " + std::string(chardev_id)});
        }
    }
    return {};
}

#if defined(_WIN32)
std::string quote_windows_arg(std::string_view arg) {
    bool needs_quotes = arg.empty();
    for (char c : arg) {
        if (c == ' ' || c == '\t' || c == '"') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) return std::string(arg);

    std::string out;
    out.push_back('"');
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, '\\');
                backslashes = 0;
            }
            out.push_back(c);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, '\\');
    }
    out.push_back('"');
    return out;
}
#endif

} // namespace

/* ---------- Public JSON & Validation Utilities ---------- */

std::expected<QmpJson, QmpError> parse_qmp_json(std::string_view text) {
    if (text.size() > PlQemuOrchestrator::kMaxQmpLineBytes) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "QMP JSON payload exceeds maximum allowed line size"});
    }
    JsonParser parser(text);
    return parser.parse_root();
}

std::string serialize_qmp_json(const QmpJson& json) {
    std::string out;
    out.reserve(128);
    serialize_json_into(out, json);
    return out;
}

bool is_valid_qemu_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64u) return false;
    unsigned char first = static_cast<unsigned char>(id[0]);
    if (!std::isalpha(first)) return false;
    for (unsigned char c : id) {
        if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') {
            return false;
        }
    }
    return true;
}

bool is_valid_snapshot_tag(std::string_view tag) noexcept {
    if (tag.empty() || tag.size() > 64u) return false;
    for (unsigned char c : tag) {
        if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') {
            return false;
        }
    }
    return true;
}

bool is_valid_laa_unicast_mac(std::string_view mac) noexcept {
    if (mac.size() != 17u) return false;
    std::array<uint8_t, 6> octets{};
    for (size_t i = 0; i < 6u; ++i) {
        int hi = hex_nibble(mac[i * 3]);
        int lo = hex_nibble(mac[i * 3 + 1]);
        if (hi < 0 || lo < 0) return false;
        if (i < 5u && mac[i * 3 + 2] != ':') return false;
        octets[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    /* Locally Administered (bit 1 == 1) and Unicast (bit 0 == 0). */
    return (octets[0] & 0x03u) == 0x02u;
}

/* ---------- QEMU Launch Configuration Validation & Builder ---------- */

std::expected<void, QmpError> validate_launch_config(const QemuLaunchConfig& cfg) {
    if (cfg.qemu_binary.empty() || contains_control_chars(cfg.qemu_binary)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid qemu_binary"});
    }
    if (!is_safe_option_token(cfg.machine)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid machine type"});
    }
    if (cfg.memory_mb < 64u || cfg.memory_mb > 16384u) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "memory_mb must be within bounded range 64..16384"});
    }
    if (cfg.smp_cpus < 1u || cfg.smp_cpus > 16u) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "smp_cpus must be within bounded range 1..16"});
    }

    if (cfg.qmp.transport == QmpTransport::TcpLoopback) {
        if (!is_loopback_host(cfg.qmp.host) || cfg.qmp.port == 0) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "QMP TCP endpoint must bind strictly to loopback (127.0.0.1 / ::1 / localhost) with non-zero port"});
        }
    } else {
        if (!is_safe_option_token(cfg.qmp.unix_path)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid QMP Unix domain socket path"});
        }
    }

    if (!cfg.disk_image_path.empty() && !is_safe_option_token(cfg.disk_image_path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid disk_image_path"});
    }
    if (!cfg.cdrom_iso_path.empty() && !is_safe_option_token(cfg.cdrom_iso_path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid cdrom_iso_path"});
    }
    if (!cfg.cpu_model.empty() && !is_safe_option_token(cfg.cpu_model)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid cpu_model"});
    }
    if (cfg.enable_guest_agent) {
        if (cfg.guest_agent.transport == QmpTransport::TcpLoopback) {
            if (!is_loopback_host(cfg.guest_agent.host) || cfg.guest_agent.port == 0) {
                return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                    "Guest agent TCP endpoint must bind strictly to loopback with non-zero port"});
            }
        } else if (!is_safe_option_token(cfg.guest_agent.unix_path)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid guest agent Unix domain socket path"});
        }
    }
    if (!cfg.kernel_path.empty() && contains_control_chars(cfg.kernel_path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid kernel_path"});
    }
    if (!cfg.initrd_path.empty() && contains_control_chars(cfg.initrd_path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid initrd_path"});
    }
    if (!cfg.kernel_append.empty() && contains_control_chars(cfg.kernel_append)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid kernel_append"});
    }
    if (!cfg.console_log_path.empty() && !is_safe_option_token(cfg.console_log_path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid console_log_path"});
    }
    if ((cfg.enable_xhci || !cfg.usb_redir_devices.empty()) && !is_valid_qemu_id(cfg.xhci_id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid xhci_id"});
    }

    for (const auto& s : cfg.serial_devices) {
        if (!is_valid_qemu_id(s.id)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid serial device id"});
        }
        if (auto ok = validate_chardev_spec(s.chardev_id, s.backend, s.host, s.port, s.path); !ok) return ok;
    }

    for (const auto& p : cfg.parallel_devices) {
        if (!is_valid_qemu_id(p.id)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid parallel device id"});
        }
        if (auto ok = validate_chardev_spec(p.chardev_id, p.backend, p.host, p.port, p.path); !ok) return ok;
    }

    for (const auto& u : cfg.usb_redir_devices) {
        if (!is_valid_qemu_id(u.id)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid usb-redir device id"});
        }
        if (!is_safe_option_token(u.bus)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid usb-redir bus"});
        }
        if (auto ok = validate_chardev_spec(u.chardev_id, u.backend, u.host, u.port, u.path); !ok) return ok;
    }

    for (const auto& n : cfg.nic_devices) {
        if (!is_valid_qemu_id(n.id) || !is_valid_qemu_id(n.netdev_id)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid NIC or netdev id"});
        }
        if (!n.isolated_user_net) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Security policy violation: virtual NICs must use isolated user netdev (restrict=on); physical bridging is forbidden"});
        }
        if (!is_valid_laa_unicast_mac(n.mac_address)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Virtual NIC MAC must be a Locally Administered Unicast address (e.g. 02:50:4c:xx:xx:xx)"});
        }
        if (!is_safe_option_token(n.subnet) || !is_safe_option_token(n.dhcp_start)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid isolated NIC subnet/dhcp_start"});
        }
    }

    return {};
}

std::expected<std::vector<std::string>, QmpError> build_qemu_argv(const QemuLaunchConfig& cfg) {
    if (auto ok = validate_launch_config(cfg); !ok) {
        return std::unexpected(ok.error());
    }

    std::vector<std::string> argv;
    argv.push_back(cfg.qemu_binary);

    if (cfg.nodefaults) argv.push_back("-nodefaults");
    if (cfg.nographic) argv.push_back("-nographic");
    if (cfg.snapshot_overlay) argv.push_back("-snapshot");

    argv.push_back("-machine");
    std::string machine_arg = cfg.machine;
    if (cfg.accelerator == QemuAccelerator::Kvm ||
        (cfg.accelerator == QemuAccelerator::Auto && cfg.enable_kvm)) {
        machine_arg += ",accel=kvm";
    } else if (cfg.accelerator == QemuAccelerator::Whpx) {
        machine_arg += ",accel=whpx";
    } else if (cfg.accelerator == QemuAccelerator::Tcg) {
        machine_arg += ",accel=tcg";
    }
    argv.push_back(std::move(machine_arg));

    if (!cfg.cpu_model.empty()) {
        argv.push_back("-cpu");
        argv.push_back(cfg.cpu_model);
    }

    argv.push_back("-m");
    argv.push_back(std::to_string(cfg.memory_mb));

    argv.push_back("-smp");
    argv.push_back(std::to_string(cfg.smp_cpus));

    argv.push_back("-qmp");
    if (cfg.qmp.transport == QmpTransport::TcpLoopback) {
        argv.push_back("tcp:" + cfg.qmp.host + ":" + std::to_string(cfg.qmp.port) + ",server=on,wait=off");
    } else {
        argv.push_back("unix:" + cfg.qmp.unix_path + ",server=on,wait=off");
    }

    if (!cfg.disk_image_path.empty()) {
        argv.push_back("-drive");
        argv.push_back("file=" + cfg.disk_image_path + ",if=virtio,format=qcow2");
    }
    if (!cfg.cdrom_iso_path.empty()) {
        argv.push_back("-drive");
        argv.push_back("file=" + cfg.cdrom_iso_path + ",if=virtio,media=cdrom,readonly=on");
    }
    if (!cfg.kernel_path.empty()) {
        argv.push_back("-kernel");
        argv.push_back(cfg.kernel_path);
    }
    if (!cfg.initrd_path.empty()) {
        argv.push_back("-initrd");
        argv.push_back(cfg.initrd_path);
    }
    if (!cfg.kernel_append.empty()) {
        argv.push_back("-append");
        argv.push_back(cfg.kernel_append);
    }

    if (!cfg.console_log_path.empty()) {
        argv.push_back("-chardev");
        argv.push_back("file,id=plcon0,path=" + cfg.console_log_path);
        argv.push_back("-serial");
        argv.push_back("chardev:plcon0");
    }

    bool need_vser = cfg.enable_virtio_serial || cfg.enable_guest_agent;
    for (const auto& s : cfg.serial_devices) {
        if (s.bus_type == QemuSerialSpec::BusType::VirtioSerialPort) {
            need_vser = true;
            break;
        }
    }
    if (need_vser) {
        argv.push_back("-device");
        argv.push_back("virtio-serial-pci,id=plvser0");
    }
    if (cfg.enable_guest_agent) {
        argv.push_back("-chardev");
        if (cfg.guest_agent.transport == QmpTransport::TcpLoopback) {
            argv.push_back(build_chardev_cli_arg("plqga0", ChardevBackendKind::TcpSocket,
                                                 cfg.guest_agent.host, cfg.guest_agent.port, {}, true, false));
        } else {
            argv.push_back(build_chardev_cli_arg("plqga0", ChardevBackendKind::UnixSocket,
                                                 {}, 0, cfg.guest_agent.unix_path, true, false));
        }
        argv.push_back("-device");
        argv.push_back("virtserialport,bus=plvser0.0,chardev=plqga0,name=org.qemu.guest_agent.0");
    }

    /* Stock 16550A / Virtio Serial controllers */
    for (const auto& s : cfg.serial_devices) {
        argv.push_back("-chardev");
        argv.push_back(build_chardev_cli_arg(s.chardev_id, s.backend, s.host, s.port, s.path, s.server, s.wait));
        argv.push_back("-device");
        std::string dev;
        if (s.bus_type == QemuSerialSpec::BusType::IsaSerial) {
            dev = "isa-serial";
        } else if (s.bus_type == QemuSerialSpec::BusType::VirtioSerialPort) {
            dev = "virtserialport";
        } else {
            dev = "pci-serial";
        }
        dev += ",id=" + s.id + ",chardev=" + s.chardev_id;
        if (s.bus_type == QemuSerialSpec::BusType::IsaSerial) {
            if (s.iobase != 0) dev += ",iobase=" + format_hex_u32(s.iobase);
            if (s.irq != 0) dev += ",irq=" + std::to_string(s.irq);
        } else if (s.bus_type == QemuSerialSpec::BusType::VirtioSerialPort) {
            dev += ",bus=" + (s.bus.empty() ? std::string("plvser0.0") : s.bus);
            if (!s.virtio_port_name.empty()) dev += ",name=" + s.virtio_port_name;
        } else if (!s.bus.empty()) {
            dev += ",bus=" + s.bus;
        }
        argv.push_back(std::move(dev));
    }

    /* Stock IEEE 1284 Parallel Port controllers */
    for (const auto& p : cfg.parallel_devices) {
        argv.push_back("-chardev");
        argv.push_back(build_chardev_cli_arg(p.chardev_id, p.backend, p.host, p.port, p.path, p.server, p.wait));
        argv.push_back("-device");
        std::string dev = (p.bus_type == QemuParallelSpec::BusType::IsaParallel) ? "isa-parallel" : "pci-parallel";
        dev += ",id=" + p.id + ",chardev=" + p.chardev_id;
        if (p.bus_type == QemuParallelSpec::BusType::IsaParallel) {
            if (p.iobase != 0) dev += ",iobase=" + format_hex_u32(p.iobase);
            if (p.irq != 0) dev += ",irq=" + std::to_string(p.irq);
        }
        argv.push_back(std::move(dev));
    }

    /* Stock xHCI USB host controller + usb-redir devices */
    if (cfg.enable_xhci || !cfg.usb_redir_devices.empty()) {
        argv.push_back("-device");
        argv.push_back("qemu-xhci,id=" + cfg.xhci_id);
    }
    for (const auto& u : cfg.usb_redir_devices) {
        argv.push_back("-chardev");
        argv.push_back(build_chardev_cli_arg(u.chardev_id, u.backend, u.host, u.port, u.path, u.server, u.wait));
        argv.push_back("-device");
        std::string dev = "usb-redir,id=" + u.id + ",chardev=" + u.chardev_id + ",bus=" + u.bus;
        if (u.usb_port != 0) {
            dev += ",port=" + std::to_string(u.usb_port);
        }
        argv.push_back(std::move(dev));
    }

    /* User-mode SLIRP Network Interface Cards (restrict=on by default, NEVER host-bridged) */
    for (const auto& n : cfg.nic_devices) {
        argv.push_back("-netdev");
        std::string netdev = "user,id=" + n.netdev_id +
                             (n.allow_slirp_outbound ? ",restrict=off,net=" : ",restrict=on,net=") + n.subnet +
                             ",dhcpstart=" + n.dhcp_start;
        if (n.loopback_hostfwd_host_port != 0 && n.loopback_hostfwd_guest_port != 0) {
            netdev += ",hostfwd=tcp:127.0.0.1:" + std::to_string(n.loopback_hostfwd_host_port) +
                      "-:" + std::to_string(n.loopback_hostfwd_guest_port);
        }
        argv.push_back(std::move(netdev));

        argv.push_back("-device");
        std::string dev = (n.model == QemuNicSpec::Model::VirtioNetPci) ? "virtio-net-pci" : "e1000e";
        dev += ",id=" + n.id + ",netdev=" + n.netdev_id + ",mac=" + n.mac_address;
        if (!n.bus.empty()) {
            dev += ",bus=" + n.bus;
        }
        argv.push_back(std::move(dev));
    }

    return argv;
}

std::string format_qemu_command_line(std::span<const std::string> argv) {
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) out.push_back(' ');
        const auto& a = argv[i];
        bool quote = a.empty() || (a.find_first_of(" \t\"'") != std::string::npos);
        if (!quote) {
            out += a;
        } else {
            out.push_back('"');
            for (char c : a) {
                if (c == '"' || c == '\\') out.push_back('\\');
                out.push_back(c);
            }
            out.push_back('"');
        }
    }
    return out;
}

/* ---------- PlQemuOrchestrator Lifecycle ---------- */

PlQemuOrchestrator::PlQemuOrchestrator() {
#if defined(_WIN32)
    (void)ensure_winsock();
#endif
}

PlQemuOrchestrator::~PlQemuOrchestrator() {
    cleanup();
}

PlQemuOrchestrator::PlQemuOrchestrator(PlQemuOrchestrator&& other) noexcept
    : socket_handle_(std::exchange(other.socket_handle_, static_cast<intptr_t>(-1))),
      process_handle_(std::exchange(other.process_handle_, static_cast<intptr_t>(0))),
      process_pid_(std::exchange(other.process_pid_, -1)),
      last_exit_code_(std::exchange(other.last_exit_code_, std::nullopt)),
      rx_buffer_(std::move(other.rx_buffer_)),
      greeting_(std::move(other.greeting_)),
      last_status_(std::move(other.last_status_)),
      events_(std::move(other.events_)),
      transcript_(std::move(other.transcript_)),
      attached_devices_(std::move(other.attached_devices_)),
      stderr_log_path_(std::move(other.stderr_log_path_)),
      console_log_path_(std::move(other.console_log_path_)),
      event_callback_(std::move(other.event_callback_)) {}

PlQemuOrchestrator& PlQemuOrchestrator::operator=(PlQemuOrchestrator&& other) noexcept {
    if (this != &other) {
        cleanup();
        socket_handle_ = std::exchange(other.socket_handle_, static_cast<intptr_t>(-1));
        process_handle_ = std::exchange(other.process_handle_, static_cast<intptr_t>(0));
        process_pid_ = std::exchange(other.process_pid_, -1);
        last_exit_code_ = std::exchange(other.last_exit_code_, std::nullopt);
        rx_buffer_ = std::move(other.rx_buffer_);
        greeting_ = std::move(other.greeting_);
        last_status_ = std::move(other.last_status_);
        events_ = std::move(other.events_);
        transcript_ = std::move(other.transcript_);
        attached_devices_ = std::move(other.attached_devices_);
        stderr_log_path_ = std::move(other.stderr_log_path_);
        console_log_path_ = std::move(other.console_log_path_);
        event_callback_ = std::move(other.event_callback_);
    }
    return *this;
}

/* ---------- Process Launch & Termination ---------- */

std::expected<void, QmpError> PlQemuOrchestrator::launch_process(const QemuLaunchConfig& cfg) {
    if (is_process_running()) {
        return std::unexpected(QmpError{QmpErrorCode::ProcessError, 0, {},
            "A QEMU child process is already managed by this orchestrator"});
    }

    auto argv_res = build_qemu_argv(cfg);
    if (!argv_res) return std::unexpected(argv_res.error());
    const auto& argv = *argv_res;

    console_log_path_ = cfg.console_log_path;
    stderr_log_path_.clear();
    if (!cfg.run_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cfg.run_dir, ec);
        if (ec) {
            return std::unexpected(QmpError{QmpErrorCode::IoError, ec.value(), {},
                "Failed to create QEMU run_dir: " + ec.message()});
        }
        stderr_log_path_ = (std::filesystem::path(cfg.run_dir) / "qemu_stderr.log").string();
    }

#if defined(_WIN32)
    std::string cmdline;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) cmdline.push_back(' ');
        cmdline += quote_windows_arg(argv[i]);
    }

    HANDLE log_handle = INVALID_HANDLE_VALUE;
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    BOOL inherit_handles = FALSE;

    if (!stderr_log_path_.empty()) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        log_handle = ::CreateFileA(
            stderr_log_path_.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (log_handle != INVALID_HANDLE_VALUE) {
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdOutput = log_handle;
            si.hStdError = log_handle;
            si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
            inherit_handles = TRUE;
        }
    }

    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back('\0');

    BOOL ok = ::CreateProcessA(
        nullptr,
        mutable_cmd.data(),
        nullptr,
        nullptr,
        inherit_handles,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    if (log_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(log_handle);
    }

    if (!ok) {
        int err = static_cast<int>(::GetLastError());
        return std::unexpected(QmpError{QmpErrorCode::ProcessError, err, {},
            "Failed to launch QEMU process '" + cfg.qemu_binary + "'"});
    }

    ::CloseHandle(pi.hThread);
    process_handle_ = reinterpret_cast<intptr_t>(pi.hProcess);
    process_pid_ = static_cast<int64_t>(pi.dwProcessId);
    last_exit_code_.reset();
    return {};
#else
    std::vector<char*> c_argv;
    c_argv.reserve(argv.size() + 1);
    for (const auto& a : argv) {
        c_argv.push_back(const_cast<char*>(a.c_str()));
    }
    c_argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        return std::unexpected(QmpError{QmpErrorCode::ProcessError, errno, {},
            "fork() failed while launching QEMU"});
    }
    if (pid == 0) {
        if (!stderr_log_path_.empty()) {
            int fd = ::open(stderr_log_path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0) {
                ::dup2(fd, STDOUT_FILENO);
                ::dup2(fd, STDERR_FILENO);
                ::close(fd);
            }
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    process_pid_ = static_cast<int64_t>(pid);
    process_handle_ = static_cast<intptr_t>(pid);
    last_exit_code_.reset();
    return {};
#endif
}

bool PlQemuOrchestrator::is_process_running() const noexcept {
    if (process_pid_ <= 0) return false;
#if defined(_WIN32)
    if (process_handle_ == 0) return false;
    DWORD code = 0;
    if (!::GetExitCodeProcess(reinterpret_cast<HANDLE>(process_handle_), &code)) {
        return false;
    }
    return code == STILL_ACTIVE;
#else
    int st = 0;
    pid_t pid = static_cast<pid_t>(process_pid_);
    pid_t res = ::waitpid(pid, &st, WNOHANG);
    if (res == 0) {
        return true;
    }
    if (res == pid) {
        if (WIFEXITED(st)) {
            last_exit_code_ = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            last_exit_code_ = 128 + WTERMSIG(st);
        } else {
            last_exit_code_ = -1;
        }
        process_handle_ = 0;
        process_pid_ = -1;
    }
    return false;
#endif
}

std::optional<int> PlQemuOrchestrator::poll_process_exit_code() noexcept {
    if (last_exit_code_.has_value()) return last_exit_code_;
    if (process_pid_ <= 0) return std::nullopt;
#if defined(_WIN32)
    if (process_handle_ == 0) return std::nullopt;
    DWORD code = 0;
    if (::GetExitCodeProcess(reinterpret_cast<HANDLE>(process_handle_), &code) && code != STILL_ACTIVE) {
        last_exit_code_ = static_cast<int>(code);
        ::CloseHandle(reinterpret_cast<HANDLE>(process_handle_));
        process_handle_ = 0;
        process_pid_ = -1;
        return last_exit_code_;
    }
    return std::nullopt;
#else
    int status = 0;
    pid_t res = ::waitpid(static_cast<pid_t>(process_pid_), &status, WNOHANG);
    if (res == static_cast<pid_t>(process_pid_)) {
        if (WIFEXITED(status)) {
            last_exit_code_ = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            last_exit_code_ = 128 + WTERMSIG(status);
        } else {
            last_exit_code_ = -1;
        }
        process_handle_ = 0;
        process_pid_ = -1;
        return last_exit_code_;
    }
    return std::nullopt;
#endif
}

void PlQemuOrchestrator::terminate_process(std::chrono::milliseconds grace) noexcept {
    if (process_pid_ <= 0) return;
#if defined(_WIN32)
    if (process_handle_ != 0) {
        HANDLE h = reinterpret_cast<HANDLE>(process_handle_);
        DWORD wait_ms = static_cast<DWORD>(std::max<int64_t>(0, grace.count()));
        DWORD wr = ::WaitForSingleObject(h, wait_ms);
        if (wr == WAIT_TIMEOUT) {
            ::TerminateProcess(h, 1);
            ::WaitForSingleObject(h, 2000);
        }
        DWORD code = 0;
        if (::GetExitCodeProcess(h, &code) && code != STILL_ACTIVE) {
            last_exit_code_ = static_cast<int>(code);
        }
        ::CloseHandle(h);
        process_handle_ = 0;
        process_pid_ = -1;
    }
#else
    pid_t pid = static_cast<pid_t>(process_pid_);
    ::kill(pid, SIGTERM);
    auto deadline = std::chrono::steady_clock::now() + grace;
    while (std::chrono::steady_clock::now() < deadline) {
        if (poll_process_exit_code().has_value()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(pid, SIGKILL);
    int status = 0;
    if (::waitpid(pid, &status, 0) == pid) {
        last_exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 137;
    }
    process_handle_ = 0;
    process_pid_ = -1;
#endif
}

/* ---------- QMP Socket Transport & Handshake ---------- */

std::expected<QmpGreeting, QmpError> PlQemuOrchestrator::connect(
    const QmpEndpoint& endpoint,
    std::chrono::milliseconds timeout) {
    if (is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::AlreadyConnected, 0, {},
            "QMP orchestrator is already connected"});
    }
    if (timeout.count() <= 0) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Connection timeout must be positive"});
    }

#if defined(_WIN32)
    const auto& wsa = ensure_winsock();
    if (!wsa.initialized) {
        return std::unexpected(QmpError{QmpErrorCode::SocketError, wsa.last_error, {},
            "WSAStartup failed"});
    }
#endif

    auto deadline = std::chrono::steady_clock::now() + timeout;
    intptr_t sock_h = -1;

    if (endpoint.transport == QmpTransport::UnixDomain) {
#if defined(_WIN32)
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Unix domain QMP sockets are supported on POSIX hosts; use QmpTransport::TcpLoopback on Windows"});
#else
        if (endpoint.unix_path.empty() || endpoint.unix_path.size() >= sizeof(sockaddr_un::sun_path)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid or overly long Unix domain socket path"});
        }
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            return std::unexpected(QmpError{QmpErrorCode::SocketError, errno, {},
                "Failed to create AF_UNIX socket"});
        }
        set_nonblocking(fd, true);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, endpoint.unix_path.data(), endpoint.unix_path.size() + 1);

        int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        if (rc != 0 && errno != EINPROGRESS) {
            int err = errno;
            ::close(fd);
            return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {},
                "connect() to QMP Unix socket failed"});
        }
        if (rc != 0) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            int wait_ms = static_cast<int>(std::max<int64_t>(1, rem.count()));
            pollfd pfd{fd, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, wait_ms);
            if (pr <= 0) {
                int err = (pr == 0) ? 0 : errno;
                ::close(fd);
                return std::unexpected(QmpError{
                    pr == 0 ? QmpErrorCode::Timeout : QmpErrorCode::SocketError,
                    err, {}, pr == 0 ? "Timed out connecting to QMP Unix socket" : "poll() failed"});
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                ::close(fd);
                return std::unexpected(QmpError{QmpErrorCode::SocketError, so_err, {},
                    "Async connect to QMP Unix socket failed"});
            }
        }
        sock_h = static_cast<intptr_t>(fd);
#endif
    } else {
        if (endpoint.host.empty() || endpoint.port == 0) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "QMP TCP endpoint requires non-empty host and non-zero port"});
        }

        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;

        std::string port_str = std::to_string(endpoint.port);
        addrinfo* res = nullptr;
        int gai = ::getaddrinfo(endpoint.host.c_str(), port_str.c_str(), &hints, &res);
        if (gai != 0 || !res) {
            return std::unexpected(QmpError{QmpErrorCode::SocketError, gai, {},
                "Failed to resolve QMP TCP endpoint " + endpoint.host + ":" + port_str});
        }

        int last_err = 0;
        bool timed_out = false;
        for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
#if defined(_WIN32)
            SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (s == INVALID_SOCKET) {
                last_err = last_socket_error();
                continue;
            }
            set_nonblocking(s, true);
            int rc = ::connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
            if (rc != 0) {
                int err = last_socket_error();
                if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
                    last_err = err;
                    ::closesocket(s);
                    continue;
                }
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    timed_out = true;
                    ::closesocket(s);
                    break;
                }
                auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
                timeval tv{};
                tv.tv_sec = static_cast<long>(rem_us / 1000000);
                tv.tv_usec = static_cast<long>(rem_us % 1000000);
                fd_set wfds, efds;
                FD_ZERO(&wfds);
                FD_ZERO(&efds);
                FD_SET(s, &wfds);
                FD_SET(s, &efds);
                int sr = ::select(0, nullptr, &wfds, &efds, &tv);
                if (sr == 0) {
                    timed_out = true;
                    ::closesocket(s);
                    break;
                }
                if (sr < 0) {
                    last_err = last_socket_error();
                    ::closesocket(s);
                    continue;
                }
                int so_err = 0;
                int slen = static_cast<int>(sizeof(so_err));
                if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen) != 0 || so_err != 0) {
                    last_err = (so_err != 0) ? so_err : last_socket_error();
                    ::closesocket(s);
                    continue;
                }
            }
            sock_h = from_native_socket(s);
            break;
#else
            int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd < 0) {
                last_err = errno;
                continue;
            }
            set_nonblocking(fd, true);
            int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
            if (rc != 0) {
                if (errno != EINPROGRESS) {
                    last_err = errno;
                    ::close(fd);
                    continue;
                }
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    timed_out = true;
                    ::close(fd);
                    break;
                }
                auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                pollfd pfd{fd, POLLOUT, 0};
                int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
                if (pr == 0) {
                    timed_out = true;
                    ::close(fd);
                    break;
                }
                if (pr < 0) {
                    last_err = errno;
                    ::close(fd);
                    continue;
                }
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                    last_err = (so_err != 0) ? so_err : errno;
                    ::close(fd);
                    continue;
                }
            }
            sock_h = static_cast<intptr_t>(fd);
            break;
#endif
        }
        ::freeaddrinfo(res);

        if (sock_h == -1) {
            return std::unexpected(QmpError{
                timed_out ? QmpErrorCode::Timeout : QmpErrorCode::SocketError,
                last_err,
                {},
                timed_out ? "Timed out connecting to QMP TCP endpoint"
                          : "Failed to connect to QMP TCP endpoint " + endpoint.host + ":" + port_str});
        }
    }

    socket_handle_ = sock_h;
    rx_buffer_.clear();
    greeting_.reset();

    /* Step 1: Receive and validate initial QMP greeting {"QMP": {...}} */
    auto greet_json = read_json_object_line(deadline);
    if (!greet_json) {
        disconnect();
        return std::unexpected(greet_json.error());
    }

    const QmpJson* qmp_obj = greet_json->find("QMP");
    if (!qmp_obj || !qmp_obj->is_object()) {
        disconnect();
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "Initial QMP greeting missing required 'QMP' object"});
    }

    QmpGreeting parsed{};
    if (const QmpJson* ver = qmp_obj->find("version"); ver && ver->is_object()) {
        if (const QmpJson* qemu_ver = ver->find("qemu"); qemu_ver && qemu_ver->is_object()) {
            if (auto maj = qemu_ver->find("major"); maj && maj->as_int()) parsed.major = static_cast<int>(*maj->as_int());
            if (auto min = qemu_ver->find("minor"); min && min->as_int()) parsed.minor = static_cast<int>(*min->as_int());
            if (auto mic = qemu_ver->find("micro"); mic && mic->as_int()) parsed.micro = static_cast<int>(*mic->as_int());
        }
        if (const QmpJson* pkg = ver->find("package"); pkg && pkg->as_string()) {
            parsed.package = std::string(*pkg->as_string());
        }
    }
    if (const QmpJson* caps = qmp_obj->find("capabilities"); caps && caps->as_array()) {
        for (const auto& item : *caps->as_array()) {
            if (auto s = item.as_string()) {
                parsed.capabilities.emplace_back(*s);
            }
        }
    }

    /* Step 2: Negotiate capabilities with {"execute":"qmp_capabilities"} and verify {"return":{}} */
    auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (rem_ms.count() <= 0) rem_ms = std::chrono::milliseconds{1};

    auto cap_res = execute("qmp_capabilities", nullptr, rem_ms);
    if (!cap_res) {
        disconnect();
        return std::unexpected(cap_res.error());
    }
    if (!cap_res->is_object()) {
        disconnect();
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "qmp_capabilities returned non-object 'return' payload"});
    }

    greeting_ = parsed;
    return parsed;
}

void PlQemuOrchestrator::disconnect() noexcept {
    close_native_socket(socket_handle_);
    rx_buffer_.clear();
}

bool PlQemuOrchestrator::is_connected() const noexcept {
    return socket_handle_ != -1;
}

/* ---------- Low-Level Framed Socket I/O ---------- */

std::expected<void, QmpError> PlQemuOrchestrator::send_all(
    std::string_view payload,
    std::chrono::steady_clock::time_point deadline) {
    if (!is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::NotConnected, 0, {}, "QMP socket not connected"});
    }

    size_t sent = 0;
    while (sent < payload.size()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out writing to QMP socket"});
        }

#if defined(_WIN32)
        SOCKET s = to_native_socket(socket_handle_);
        auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        timeval tv{};
        tv.tv_sec = static_cast<long>(rem_us / 1000000);
        tv.tv_usec = static_cast<long>(rem_us % 1000000);
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(s, &wfds);
        int sr = ::select(0, nullptr, &wfds, nullptr, &tv);
        if (sr == 0) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out waiting for QMP socket writability"});
        }
        if (sr < 0) {
            return std::unexpected(QmpError{QmpErrorCode::SocketError, last_socket_error(), {}, "select() write failed"});
        }
        int chunk = static_cast<int>(std::min<size_t>(payload.size() - sent, 32768u));
        int n = ::send(s, payload.data() + sent, chunk, 0);
        if (n <= 0) {
            int err = last_socket_error();
            if (err == WSAEWOULDBLOCK) continue;
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QMP peer closed during send()"});
        }
        sent += static_cast<size_t>(n);
#else
        int fd = to_native_socket(socket_handle_);
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{fd, POLLOUT, 0};
        int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
        if (pr == 0) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out waiting for QMP socket writability"});
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(QmpError{QmpErrorCode::SocketError, errno, {}, "poll() write failed"});
        }
#  ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#  else
        constexpr int kFlags = 0;
#  endif
        ssize_t n = ::send(fd, payload.data() + sent, payload.size() - sent, kFlags);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            int err = (n < 0) ? errno : 0;
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QMP peer closed during send()"});
        }
        sent += static_cast<size_t>(n);
#endif
    }

    return {};
}

std::expected<std::string, QmpError> PlQemuOrchestrator::read_line(
    std::chrono::steady_clock::time_point deadline) {
    if (!is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::NotConnected, 0, {}, "QMP socket not connected"});
    }

    while (true) {
        size_t nl = rx_buffer_.find('\n');
        if (nl != std::string::npos) {
            std::string line = rx_buffer_.substr(0, nl);
            rx_buffer_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            return line;
        }

        if (rx_buffer_.size() > kMaxQmpLineBytes) {
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
                "QMP incoming line exceeded maximum bound without newline"});
        }

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QMP response"});
        }

        char buf[4096];
#if defined(_WIN32)
        SOCKET s = to_native_socket(socket_handle_);
        auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        timeval tv{};
        tv.tv_sec = static_cast<long>(rem_us / 1000000);
        tv.tv_usec = static_cast<long>(rem_us % 1000000);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        int sr = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (sr == 0) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QMP response"});
        }
        if (sr < 0) {
            int err = last_socket_error();
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {}, "select() read failed"});
        }
        int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
        if (n == 0) {
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, 0, {}, "QMP peer closed connection (EOF)"});
        }
        if (n < 0) {
            int err = last_socket_error();
            if (err == WSAEWOULDBLOCK) continue;
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QMP socket recv() error"});
        }
        rx_buffer_.append(buf, static_cast<size_t>(n));
#else
        int fd = to_native_socket(socket_handle_);
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
        if (pr == 0) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QMP response"});
        }
        if (pr < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {}, "poll() read failed"});
        }
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, 0, {}, "QMP peer closed connection (EOF)"});
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            int err = errno;
            disconnect();
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QMP socket recv() error"});
        }
        rx_buffer_.append(buf, static_cast<size_t>(n));
#endif
    }
}

std::expected<QmpJson, QmpError> PlQemuOrchestrator::read_json_object_line(
    std::chrono::steady_clock::time_point deadline) {
    auto line = read_line(deadline);
    if (!line) return std::unexpected(line.error());
    record_transcript("rx", *line);

    auto parsed = parse_qmp_json(*line);
    if (!parsed) return std::unexpected(parsed.error());
    if (!parsed->is_object()) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "QMP message must be a JSON object"});
    }
    return parsed;
}

void PlQemuOrchestrator::record_transcript(std::string_view direction, std::string_view line) {
    if (transcript_.size() >= kMaxTranscriptEntries) {
        transcript_.erase(transcript_.begin());
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    QmpJson::Object rec;
    rec.emplace("ts_ms", QmpJson(static_cast<int64_t>(ms)));
    rec.emplace("dir", QmpJson(std::string(direction)));
    rec.emplace("raw", QmpJson(std::string(line)));
    transcript_.push_back(serialize_qmp_json(QmpJson(std::move(rec))));
}

void PlQemuOrchestrator::record_event(const QmpJson& obj, std::string_view raw_line) {
    QmpEvent ev;
    if (const QmpJson* name = obj.find("event"); name && name->as_string()) {
        ev.name = std::string(*name->as_string());
    }
    if (const QmpJson* ts = obj.find("timestamp"); ts && ts->is_object()) {
        if (const QmpJson* s = ts->find("seconds"); s && s->as_int()) ev.timestamp_sec = *s->as_int();
        if (const QmpJson* u = ts->find("microseconds"); u && u->as_int()) ev.timestamp_usec = *u->as_int();
    }
    if (const QmpJson* data = obj.find("data")) {
        ev.data = *data;
    }
    ev.raw_json = std::string(raw_line);

    if (events_.size() >= kMaxBufferedEvents) {
        events_.erase(events_.begin());
    }
    events_.push_back(ev);
    if (event_callback_) {
        event_callback_(events_.back());
    }
}

/* ---------- QMP Command Execution ---------- */

std::expected<QmpJson, QmpError> PlQemuOrchestrator::execute(
    std::string_view command,
    const QmpJson* arguments,
    std::chrono::milliseconds timeout) {
    if (!is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::NotConnected, 0, {}, "Not connected to QMP"});
    }
    if (command.empty() || contains_control_chars(command)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid QMP command name"});
    }
    if (timeout.count() <= 0) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "QMP command timeout must be positive"});
    }

    QmpJson::Object req;
    req.emplace("execute", QmpJson(std::string(command)));
    if (arguments != nullptr) {
        if (!arguments->is_object()) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "QMP 'arguments' must be a JSON object"});
        }
        req.emplace("arguments", *arguments);
    }

    std::string wire = serialize_qmp_json(QmpJson(std::move(req)));
    record_transcript("tx", wire);
    wire.push_back('\n');

    auto deadline = std::chrono::steady_clock::now() + timeout;
    if (auto sr = send_all(wire, deadline); !sr) {
        return std::unexpected(sr.error());
    }

    /* Consume any interleaved asynchronous {"event": ...} lines until {"return":...} or {"error":...}. */
    constexpr int kMaxInterleavedEvents = 128;
    for (int i = 0; i < kMaxInterleavedEvents; ++i) {
        auto line = read_line(deadline);
        if (!line) return std::unexpected(line.error());
        record_transcript("rx", *line);

        auto parsed = parse_qmp_json(*line);
        if (!parsed) return std::unexpected(parsed.error());
        if (!parsed->is_object()) {
            return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
                "QMP response line is not a JSON object"});
        }

        if (parsed->find("event") != nullptr) {
            record_event(*parsed, *line);
            continue;
        }
        if (const QmpJson* ret = parsed->find("return")) {
            return *ret;
        }
        if (const QmpJson* err = parsed->find("error")) {
            std::string cls = "UnknownError";
            std::string desc = "QMP command failed";
            if (err->is_object()) {
                if (const QmpJson* c = err->find("class"); c && c->as_string()) cls = std::string(*c->as_string());
                if (const QmpJson* d = err->find("desc"); d && d->as_string()) desc = std::string(*d->as_string());
            }
            return std::unexpected(QmpError{QmpErrorCode::QmpCommandError, 0, std::move(cls), std::move(desc)});
        }

        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "QMP object lacked 'return', 'error', or 'event' key"});
    }

    return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
        "Exceeded maximum interleaved async QMP events before command reply"});
}

/* ---------- High-Level QMP Commands ---------- */

std::expected<QmpVmStatus, QmpError> PlQemuOrchestrator::query_status(std::chrono::milliseconds timeout) {
    auto res = execute("query-status", nullptr, timeout);
    if (!res) return std::unexpected(res.error());
    if (!res->is_object()) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "query-status did not return a JSON object"});
    }
    const QmpJson* running = res->find("running");
    const QmpJson* status = res->find("status");
    if (!running || !running->as_bool() || !status || !status->as_string()) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "query-status response missing 'running' or 'status' fields"});
    }

    QmpVmStatus out;
    out.running = *running->as_bool();
    out.status = std::string(*status->as_string());
    if (const QmpJson* ss = res->find("singlestep"); ss && ss->as_bool()) {
        out.singlestep = *ss->as_bool();
    }
    last_status_ = out;
    return out;
}

std::expected<QmpJson, QmpError> PlQemuOrchestrator::chardev_add_socket(
    std::string_view id,
    std::string_view host,
    uint16_t port,
    bool server,
    bool wait,
    std::chrono::milliseconds timeout) {
    if (auto ok = validate_chardev_spec(id, ChardevBackendKind::TcpSocket, host, port, {}); !ok) {
        return std::unexpected(ok.error());
    }

    QmpJson::Object inet_data;
    inet_data.emplace("host", QmpJson(std::string(host)));
    inet_data.emplace("port", QmpJson(std::to_string(port)));

    QmpJson::Object addr;
    addr.emplace("type", QmpJson("inet"));
    addr.emplace("data", QmpJson(std::move(inet_data)));

    QmpJson::Object sock_data;
    sock_data.emplace("addr", QmpJson(std::move(addr)));
    sock_data.emplace("server", QmpJson(server));
    sock_data.emplace("wait", QmpJson(wait));

    QmpJson::Object backend;
    backend.emplace("type", QmpJson("socket"));
    backend.emplace("data", QmpJson(std::move(sock_data)));

    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    args.emplace("backend", QmpJson(std::move(backend)));

    QmpJson args_json(std::move(args));
    return execute("chardev-add", &args_json, timeout);
}

std::expected<QmpJson, QmpError> PlQemuOrchestrator::chardev_add_unix(
    std::string_view id,
    std::string_view path,
    bool server,
    bool wait,
    std::chrono::milliseconds timeout) {
    if (auto ok = validate_chardev_spec(id, ChardevBackendKind::UnixSocket, {}, 0, path); !ok) {
        return std::unexpected(ok.error());
    }

    QmpJson::Object unix_data;
    unix_data.emplace("path", QmpJson(std::string(path)));

    QmpJson::Object addr;
    addr.emplace("type", QmpJson("unix"));
    addr.emplace("data", QmpJson(std::move(unix_data)));

    QmpJson::Object sock_data;
    sock_data.emplace("addr", QmpJson(std::move(addr)));
    sock_data.emplace("server", QmpJson(server));
    sock_data.emplace("wait", QmpJson(wait));

    QmpJson::Object backend;
    backend.emplace("type", QmpJson("socket"));
    backend.emplace("data", QmpJson(std::move(sock_data)));

    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    args.emplace("backend", QmpJson(std::move(backend)));

    QmpJson args_json(std::move(args));
    return execute("chardev-add", &args_json, timeout);
}

std::expected<QmpJson, QmpError> PlQemuOrchestrator::chardev_add_file(
    std::string_view id,
    std::string_view out_path,
    std::chrono::milliseconds timeout) {
    if (auto ok = validate_chardev_spec(id, ChardevBackendKind::File, {}, 0, out_path); !ok) {
        return std::unexpected(ok.error());
    }

    QmpJson::Object file_data;
    file_data.emplace("out", QmpJson(std::string(out_path)));

    QmpJson::Object backend;
    backend.emplace("type", QmpJson("file"));
    backend.emplace("data", QmpJson(std::move(file_data)));

    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    args.emplace("backend", QmpJson(std::move(backend)));

    QmpJson args_json(std::move(args));
    return execute("chardev-add", &args_json, timeout);
}

std::expected<void, QmpError> PlQemuOrchestrator::chardev_remove(
    std::string_view id,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid chardev id"});
    }
    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    QmpJson args_json(std::move(args));
    auto res = execute("chardev-remove", &args_json, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::netdev_add_user_isolated(
    std::string_view id,
    std::string_view subnet,
    std::string_view dhcp_start,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(id) || !is_safe_option_token(subnet) || !is_safe_option_token(dhcp_start)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Invalid netdev id, subnet, or dhcp_start"});
    }
    QmpJson::Object args;
    args.emplace("type", QmpJson("user"));
    args.emplace("id", QmpJson(std::string(id)));
    args.emplace("restrict", QmpJson(true));
    args.emplace("net", QmpJson(std::string(subnet)));
    args.emplace("dhcpstart", QmpJson(std::string(dhcp_start)));

    QmpJson args_json(std::move(args));
    auto res = execute("netdev_add", &args_json, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::netdev_del(
    std::string_view id,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid netdev id"});
    }
    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    QmpJson args_json(std::move(args));
    auto res = execute("netdev_del", &args_json, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::device_add(
    std::string_view driver,
    std::string_view id,
    const QmpJson::Object& extra_props,
    std::chrono::milliseconds timeout) {
    if (!is_safe_option_token(driver) || !is_valid_qemu_id(id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Invalid device driver or id"});
    }
    QmpJson::Object args = extra_props;
    args.insert_or_assign("driver", QmpJson(std::string(driver)));
    args.insert_or_assign("id", QmpJson(std::string(id)));

    QmpJson args_json(std::move(args));
    auto res = execute("device_add", &args_json, timeout);
    if (!res) return std::unexpected(res.error());

    if (std::find(attached_devices_.begin(), attached_devices_.end(), id) == attached_devices_.end()) {
        attached_devices_.emplace_back(id);
    }
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::device_del(
    std::string_view id,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid device id"});
    }
    QmpJson::Object args;
    args.emplace("id", QmpJson(std::string(id)));
    QmpJson args_json(std::move(args));
    auto res = execute("device_del", &args_json, timeout);
    if (!res) return std::unexpected(res.error());

    std::erase(attached_devices_, std::string(id));
    return {};
}

/* ---------- Typed Controller Attachment Helpers ---------- */

std::expected<void, QmpError> PlQemuOrchestrator::attach_serial_uart(
    const QemuSerialSpec& spec,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(spec.id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid serial device id"});
    }
    if (spec.backend == ChardevBackendKind::TcpSocket) {
        auto cr = chardev_add_socket(spec.chardev_id, spec.host, spec.port, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else if (spec.backend == ChardevBackendKind::UnixSocket) {
        auto cr = chardev_add_unix(spec.chardev_id, spec.path, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else {
        auto cr = chardev_add_file(spec.chardev_id, spec.path, timeout);
        if (!cr) return std::unexpected(cr.error());
    }

    QmpJson::Object props;
    props.emplace("chardev", QmpJson(spec.chardev_id));
    std::string_view driver;
    if (spec.bus_type == QemuSerialSpec::BusType::IsaSerial) {
        driver = "isa-serial";
        if (spec.iobase != 0) props.emplace("iobase", QmpJson(spec.iobase));
        if (spec.irq != 0) props.emplace("irq", QmpJson(spec.irq));
    } else if (spec.bus_type == QemuSerialSpec::BusType::VirtioSerialPort) {
        driver = "virtserialport";
        props.emplace("bus", QmpJson(spec.bus.empty() ? std::string("plvser0.0") : spec.bus));
        if (!spec.virtio_port_name.empty()) props.emplace("name", QmpJson(spec.virtio_port_name));
    } else {
        driver = "pci-serial";
        if (!spec.bus.empty()) props.emplace("bus", QmpJson(spec.bus));
    }
    auto dr = device_add(driver, spec.id, props, timeout);
    if (!dr) {
        (void)chardev_remove(spec.chardev_id, timeout);
        return dr;
    }
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::attach_parallel_port(
    const QemuParallelSpec& spec,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(spec.id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid parallel device id"});
    }
    if (spec.backend == ChardevBackendKind::TcpSocket) {
        auto cr = chardev_add_socket(spec.chardev_id, spec.host, spec.port, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else if (spec.backend == ChardevBackendKind::UnixSocket) {
        auto cr = chardev_add_unix(spec.chardev_id, spec.path, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else {
        auto cr = chardev_add_file(spec.chardev_id, spec.path, timeout);
        if (!cr) return std::unexpected(cr.error());
    }

    QmpJson::Object props;
    props.emplace("chardev", QmpJson(spec.chardev_id));
    std::string_view driver = (spec.bus_type == QemuParallelSpec::BusType::IsaParallel) ? "isa-parallel" : "pci-parallel";
    if (spec.bus_type == QemuParallelSpec::BusType::IsaParallel) {
        if (spec.iobase != 0) props.emplace("iobase", QmpJson(spec.iobase));
        if (spec.irq != 0) props.emplace("irq", QmpJson(spec.irq));
    }
    auto dr = device_add(driver, spec.id, props, timeout);
    if (!dr) {
        (void)chardev_remove(spec.chardev_id, timeout);
        return dr;
    }
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::attach_usb_redir(
    const QemuUsbRedirSpec& spec,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(spec.id) || !is_safe_option_token(spec.bus)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid usb-redir id or bus"});
    }
    if (spec.backend == ChardevBackendKind::TcpSocket) {
        auto cr = chardev_add_socket(spec.chardev_id, spec.host, spec.port, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else if (spec.backend == ChardevBackendKind::UnixSocket) {
        auto cr = chardev_add_unix(spec.chardev_id, spec.path, spec.server, spec.wait, timeout);
        if (!cr) return std::unexpected(cr.error());
    } else {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "usb-redir requires a socket chardev backend"});
    }

    QmpJson::Object props;
    props.emplace("chardev", QmpJson(spec.chardev_id));
    props.emplace("bus", QmpJson(spec.bus));
    if (spec.usb_port != 0) {
        props.emplace("port", QmpJson(std::to_string(spec.usb_port)));
    }
    auto dr = device_add("usb-redir", spec.id, props, timeout);
    if (!dr) {
        (void)chardev_remove(spec.chardev_id, timeout);
        return dr;
    }
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::attach_isolated_nic(
    const QemuNicSpec& spec,
    std::chrono::milliseconds timeout) {
    if (!is_valid_qemu_id(spec.id)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid NIC device id"});
    }
    if (!spec.isolated_user_net) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Refusing non-isolated NIC attachment; restrict=on user netdev is mandatory"});
    }
    if (!is_valid_laa_unicast_mac(spec.mac_address)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "NIC MAC address must be a valid Locally Administered Unicast address"});
    }
    if (auto nr = netdev_add_user_isolated(spec.netdev_id, spec.subnet, spec.dhcp_start, timeout); !nr) {
        return nr;
    }

    QmpJson::Object props;
    props.emplace("netdev", QmpJson(spec.netdev_id));
    props.emplace("mac", QmpJson(spec.mac_address));
    if (!spec.bus.empty()) {
        props.emplace("bus", QmpJson(spec.bus));
    }
    std::string_view driver = (spec.model == QemuNicSpec::Model::VirtioNetPci) ? "virtio-net-pci" : "e1000e";
    auto dr = device_add(driver, spec.id, props, timeout);
    if (!dr) {
        (void)netdev_del(spec.netdev_id, timeout);
        return dr;
    }
    return {};
}

/* ---------- Snapshots, Reset, Shutdown ---------- */

std::expected<std::string, QmpError> PlQemuOrchestrator::save_snapshot(
    std::string_view tag,
    std::chrono::milliseconds timeout) {
    if (!is_valid_snapshot_tag(tag)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Snapshot tag must be 1..64 characters in [A-Za-z0-9._-]"});
    }
    QmpJson::Object args;
    args.emplace("command-line", QmpJson("savevm " + std::string(tag)));
    QmpJson args_json(std::move(args));
    auto res = execute("human-monitor-command", &args_json, timeout);
    if (!res) return std::unexpected(res.error());
    auto str = res->as_string();
    if (!str) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "human-monitor-command savevm did not return a string"});
    }
    return std::string(*str);
}

std::expected<std::string, QmpError> PlQemuOrchestrator::load_snapshot(
    std::string_view tag,
    std::chrono::milliseconds timeout) {
    if (!is_valid_snapshot_tag(tag)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Snapshot tag must be 1..64 characters in [A-Za-z0-9._-]"});
    }
    QmpJson::Object args;
    args.emplace("command-line", QmpJson("loadvm " + std::string(tag)));
    QmpJson args_json(std::move(args));
    auto res = execute("human-monitor-command", &args_json, timeout);
    if (!res) return std::unexpected(res.error());
    auto str = res->as_string();
    if (!str) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "human-monitor-command loadvm did not return a string"});
    }
    return std::string(*str);
}

std::expected<void, QmpError> PlQemuOrchestrator::system_reset(std::chrono::milliseconds timeout) {
    auto res = execute("system_reset", nullptr, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::expected<void, QmpError> PlQemuOrchestrator::quit(std::chrono::milliseconds timeout) {
    auto res = execute("quit", nullptr, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

/* ---------- Diagnostics, Crash Bundle Collection & Cleanup ---------- */

std::expected<QemuDiagnosticBundle, QmpError> PlQemuOrchestrator::collect_diagnostics(
    const std::string& output_dir) noexcept {
    try {
        if (output_dir.empty()) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Diagnostic output directory cannot be empty"});
        }
        std::filesystem::path dir(output_dir);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return std::unexpected(QmpError{QmpErrorCode::IoError, ec.value(), {},
                "Failed to create diagnostic bundle directory: " + ec.message()});
        }

        QemuDiagnosticBundle bundle;
        bundle.output_dir = dir.string();
        bundle.transcript_path = (dir / "qmp_transcript.jsonl").string();
        bundle.summary_path = (dir / "qmp_summary.txt").string();
        bundle.event_count = events_.size();
        bundle.transcript_lines = transcript_.size();
        bundle.process_was_running = is_process_running();
        bundle.process_exit_code = poll_process_exit_code();

        {
            std::ofstream tf(bundle.transcript_path, std::ios::binary | std::ios::trunc);
            if (!tf) {
                return std::unexpected(QmpError{QmpErrorCode::IoError, 0, {},
                    "Failed to open qmp_transcript.jsonl for writing"});
            }
            for (const auto& line : transcript_) {
                tf << line << '\n';
            }
        }

        {
            std::ofstream sf(bundle.summary_path, std::ios::binary | std::ios::trunc);
            if (!sf) {
                return std::unexpected(QmpError{QmpErrorCode::IoError, 0, {},
                    "Failed to open qmp_summary.txt for writing"});
            }
            sf << "PeripheralLink-Virtualization QEMU QMP Diagnostic Bundle\n";
            sf << "Timing Notice: Guest OS scheduling and cross-VM timing are observed non-deterministic timing.\n";
            if (greeting_) {
                sf << "QEMU Version: " << greeting_->major << '.' << greeting_->minor << '.' << greeting_->micro
                   << " (" << greeting_->package << ")\n";
            } else {
                sf << "QEMU Version: (not connected)\n";
            }
            if (last_status_) {
                sf << "Last VM Status: " << last_status_->status
                   << " (running=" << (last_status_->running ? "true" : "false") << ")\n";
            }
            sf << "Tracked Attached Devices (" << attached_devices_.size() << "):";
            for (const auto& d : attached_devices_) {
                sf << ' ' << d;
            }
            sf << '\n';
            sf << "Async QMP Events Captured: " << events_.size() << '\n';
            sf << "Transcript Entries: " << transcript_.size() << '\n';
            sf << "Managed Child Process Running: " << (bundle.process_was_running ? "true" : "false") << '\n';
            if (bundle.process_exit_code.has_value()) {
                sf << "Managed Child Exit Code: " << *bundle.process_exit_code << '\n';
            }
        }

        auto copy_if_exists = [&](const std::string& src_path, const char* dst_name) {
            if (src_path.empty()) return;
            std::error_code cec;
            if (std::filesystem::exists(src_path, cec)) {
                auto dst = dir / dst_name;
                std::filesystem::copy_file(
                    src_path, dst, std::filesystem::copy_options::overwrite_existing, cec);
                if (!cec) {
                    bundle.copied_logs.push_back(dst.string());
                }
            }
        };
        copy_if_exists(stderr_log_path_, "qemu_stderr.log");
        copy_if_exists(console_log_path_, "guest_console.log");

        return bundle;
    } catch (const std::exception& ex) {
        return std::unexpected(QmpError{QmpErrorCode::IoError, 0, {}, ex.what()});
    } catch (...) {
        return std::unexpected(QmpError{QmpErrorCode::IoError, 0, {}, "Unknown error collecting diagnostics"});
    }
}

void PlQemuOrchestrator::cleanup() noexcept {
    if (is_connected() && is_process_running()) {
        (void)quit(std::chrono::milliseconds{500});
    }
    disconnect();
    terminate_process(std::chrono::milliseconds{1500});
    attached_devices_.clear();
}

int64_t PlQemuOrchestrator::detach_process() noexcept {
    int64_t pid = process_pid_;
#if defined(_WIN32)
    if (process_handle_ != 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(process_handle_));
        process_handle_ = 0;
    }
#else
    process_handle_ = 0;
#endif
    process_pid_ = -1;
    return pid;
}

std::expected<QmpEvent, QmpError> PlQemuOrchestrator::wait_for_event(
    std::string_view event_name,
    std::chrono::milliseconds timeout) {
    if (event_name.empty() || contains_control_chars(event_name)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid event_name"});
    }
    for (auto it = events_.begin(); it != events_.end(); ++it) {
        if (it->name == event_name) {
            QmpEvent ev = std::move(*it);
            events_.erase(it);
            return ev;
        }
    }
    if (!is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::NotConnected, 0, {}, "Not connected to QMP"});
    }
    auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds{1});
    constexpr int kMaxLines = 256;
    for (int i = 0; i < kMaxLines; ++i) {
        auto line = read_line(deadline);
        if (!line) return std::unexpected(line.error());
        record_transcript("rx", *line);

        auto parsed = parse_qmp_json(*line);
        if (!parsed) return std::unexpected(parsed.error());
        if (!parsed->is_object()) continue;

        if (parsed->find("event") != nullptr) {
            record_event(*parsed, *line);
            if (!events_.empty() && events_.back().name == event_name) {
                QmpEvent ev = std::move(events_.back());
                events_.pop_back();
                return ev;
            }
        }
    }
    return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {},
        "Exceeded maximum messages while waiting for QMP event"});
}

/* ---------- Base64 Helpers (RFC 4648, used by QGA) ---------- */

std::string base64_encode(std::string_view input) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2u) / 3u) * 4u);
    size_t i = 0;
    while (i + 3u <= input.size()) {
        uint32_t n = (static_cast<uint32_t>(static_cast<unsigned char>(input[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1u])) << 8) |
                     static_cast<uint32_t>(static_cast<unsigned char>(input[i + 2u]));
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back(kTable[(n >> 6) & 0x3Fu]);
        out.push_back(kTable[n & 0x3Fu]);
        i += 3u;
    }
    size_t rem = input.size() - i;
    if (rem == 1u) {
        uint32_t n = static_cast<uint32_t>(static_cast<unsigned char>(input[i])) << 16;
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        uint32_t n = (static_cast<uint32_t>(static_cast<unsigned char>(input[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1u])) << 8);
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back(kTable[(n >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

std::expected<std::string, QmpError> base64_decode(std::string_view input) {
    auto decode_char = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
        if (c >= '0' && c <= '9') return 52 + (c - '0');
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    std::string clean;
    clean.reserve(input.size());
    for (unsigned char c : input) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        clean.push_back(static_cast<char>(c));
    }
    if ((clean.size() % 4u) != 0u) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
            "Invalid base64 length"});
    }
    std::string out;
    out.reserve((clean.size() / 4u) * 3u);
    for (size_t i = 0; i < clean.size(); i += 4u) {
        bool pad2 = (clean[i + 2u] == '=');
        bool pad3 = (clean[i + 3u] == '=');
        if ((pad2 && !pad3) || ((pad2 || pad3) && (i + 4u != clean.size()))) {
            return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
                "Invalid base64 padding"});
        }
        int v0 = decode_char(static_cast<unsigned char>(clean[i]));
        int v1 = decode_char(static_cast<unsigned char>(clean[i + 1u]));
        int v2 = pad2 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 2u]));
        int v3 = pad3 ? 0 : decode_char(static_cast<unsigned char>(clean[i + 3u]));
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) {
            return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {},
                "Invalid base64 character"});
        }
        uint32_t n = (static_cast<uint32_t>(v0) << 18) |
                     (static_cast<uint32_t>(v1) << 12) |
                     (static_cast<uint32_t>(v2) << 6) |
                     static_cast<uint32_t>(v3);
        out.push_back(static_cast<char>((n >> 16) & 0xFFu));
        if (!pad2) out.push_back(static_cast<char>((n >> 8) & 0xFFu));
        if (!pad3) out.push_back(static_cast<char>(n & 0xFFu));
    }
    return out;
}

/* ---------- QEMU Guest Agent (QGA) Client ---------- */

namespace {

std::expected<intptr_t, QmpError> connect_raw_endpoint(
    const QmpEndpoint& endpoint,
    std::chrono::steady_clock::time_point deadline) {
#if defined(_WIN32)
    const auto& wsa = ensure_winsock();
    if (!wsa.initialized) {
        return std::unexpected(QmpError{QmpErrorCode::SocketError, wsa.last_error, {}, "WSAStartup failed"});
    }
#endif
    if (endpoint.transport == QmpTransport::UnixDomain) {
#if defined(_WIN32)
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "Unix domain QGA sockets are supported on POSIX hosts; use TcpLoopback on Windows"});
#else
        if (endpoint.unix_path.empty() || endpoint.unix_path.size() >= sizeof(sockaddr_un::sun_path)) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "Invalid or overly long QGA Unix domain socket path"});
        }
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            return std::unexpected(QmpError{QmpErrorCode::SocketError, errno, {}, "socket(AF_UNIX) failed"});
        }
        set_nonblocking(fd, true);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, endpoint.unix_path.data(), endpoint.unix_path.size() + 1);
        int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        if (rc != 0 && errno != EINPROGRESS) {
            int err = errno;
            ::close(fd);
            return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {}, "connect() to QGA Unix socket failed"});
        }
        if (rc != 0) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            pollfd pfd{fd, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem.count())));
            if (pr <= 0) {
                int err = (pr == 0) ? 0 : errno;
                ::close(fd);
                return std::unexpected(QmpError{
                    pr == 0 ? QmpErrorCode::Timeout : QmpErrorCode::SocketError,
                    err, {}, pr == 0 ? "Timed out connecting to QGA Unix socket" : "poll() failed"});
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                ::close(fd);
                return std::unexpected(QmpError{QmpErrorCode::SocketError, so_err, {}, "Async QGA connect failed"});
            }
        }
        return static_cast<intptr_t>(fd);
#endif
    }

    if (endpoint.host.empty() || endpoint.port == 0) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
            "QGA TCP endpoint requires non-empty host and non-zero port"});
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    std::string port_str = std::to_string(endpoint.port);
    addrinfo* res = nullptr;
    int gai = ::getaddrinfo(endpoint.host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        return std::unexpected(QmpError{QmpErrorCode::SocketError, gai, {}, "Failed to resolve QGA TCP endpoint"});
    }
    intptr_t sock_h = -1;
    int last_err = 0;
    bool timed_out = false;
    for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
#if defined(_WIN32)
        SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) { last_err = last_socket_error(); continue; }
        set_nonblocking(s, true);
        if (::connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) != 0) {
            int err = last_socket_error();
            if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
                last_err = err; ::closesocket(s); continue;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) { timed_out = true; ::closesocket(s); break; }
            auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
            timeval tv{static_cast<long>(rem_us / 1000000), static_cast<long>(rem_us % 1000000)};
            fd_set wfds, efds;
            FD_ZERO(&wfds); FD_ZERO(&efds);
            FD_SET(s, &wfds); FD_SET(s, &efds);
            int sr = ::select(0, nullptr, &wfds, &efds, &tv);
            if (sr <= 0) {
                timed_out = (sr == 0);
                if (sr < 0) last_err = last_socket_error();
                ::closesocket(s);
                if (timed_out) break;
                continue;
            }
            int so_err = 0;
            int slen = static_cast<int>(sizeof(so_err));
            if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen) != 0 || so_err != 0) {
                last_err = so_err ? so_err : last_socket_error();
                ::closesocket(s);
                continue;
            }
        }
        sock_h = from_native_socket(s);
        break;
#else
        int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) { last_err = errno; continue; }
        set_nonblocking(fd, true);
        if (::connect(fd, p->ai_addr, p->ai_addrlen) != 0) {
            if (errno != EINPROGRESS) { last_err = errno; ::close(fd); continue; }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) { timed_out = true; ::close(fd); break; }
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            pollfd pfd{fd, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
            if (pr <= 0) {
                timed_out = (pr == 0);
                if (pr < 0) last_err = errno;
                ::close(fd);
                if (timed_out) break;
                continue;
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
                last_err = so_err ? so_err : errno;
                ::close(fd);
                continue;
            }
        }
        sock_h = static_cast<intptr_t>(fd);
        break;
#endif
    }
    ::freeaddrinfo(res);
    if (sock_h == -1) {
        return std::unexpected(QmpError{
            timed_out ? QmpErrorCode::Timeout : QmpErrorCode::SocketError,
            last_err, {}, timed_out ? "Timed out connecting to QGA TCP endpoint" : "Failed to connect to QGA TCP endpoint"});
    }
    return sock_h;
}

std::expected<void, QmpError> send_all_raw(
    intptr_t& sock_h,
    std::string_view payload,
    std::chrono::steady_clock::time_point deadline) {
    size_t sent = 0;
    while (sent < payload.size()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out writing to QGA socket"});
        }
#if defined(_WIN32)
        SOCKET s = to_native_socket(sock_h);
        auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        timeval tv{static_cast<long>(rem_us / 1000000), static_cast<long>(rem_us % 1000000)};
        fd_set wfds; FD_ZERO(&wfds); FD_SET(s, &wfds);
        int sr = ::select(0, nullptr, &wfds, nullptr, &tv);
        if (sr == 0) return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out writing QGA"});
        if (sr < 0) { close_native_socket(sock_h); return std::unexpected(QmpError{QmpErrorCode::SocketError, last_socket_error(), {}, "select() write failed"}); }
        int chunk = static_cast<int>(std::min<size_t>(payload.size() - sent, 32768u));
        int n = ::send(s, payload.data() + sent, chunk, 0);
        if (n <= 0) {
            int err = last_socket_error();
            if (err == WSAEWOULDBLOCK) continue;
            close_native_socket(sock_h);
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QGA peer closed during send()"});
        }
        sent += static_cast<size_t>(n);
#else
        int fd = to_native_socket(sock_h);
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{fd, POLLOUT, 0};
        int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
        if (pr == 0) return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out writing QGA"});
        if (pr < 0) { if (errno == EINTR) continue; close_native_socket(sock_h); return std::unexpected(QmpError{QmpErrorCode::SocketError, errno, {}, "poll() write failed"}); }
#  ifdef MSG_NOSIGNAL
        constexpr int kFlags = MSG_NOSIGNAL;
#  else
        constexpr int kFlags = 0;
#  endif
        ssize_t n = ::send(fd, payload.data() + sent, payload.size() - sent, kFlags);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            int err = (n < 0) ? errno : 0;
            close_native_socket(sock_h);
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QGA peer closed during send()"});
        }
        sent += static_cast<size_t>(n);
#endif
    }
    return {};
}

std::expected<std::string, QmpError> read_line_raw(
    intptr_t& sock_h,
    std::string& rx_buf,
    std::chrono::steady_clock::time_point deadline) {
    constexpr size_t kMaxQgaLineBytes = 4u * 1024u * 1024u;
    while (true) {
        size_t nl = rx_buf.find('\n');
        if (nl != std::string::npos) {
            std::string line = rx_buf.substr(0, nl);
            rx_buf.erase(0, nl + 1u);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            return line;
        }
        if (rx_buf.size() > kMaxQgaLineBytes) {
            close_native_socket(sock_h);
            return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {}, "QGA response exceeded size limit"});
        }
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QGA response"});
        }
        char buf[4096];
#if defined(_WIN32)
        SOCKET s = to_native_socket(sock_h);
        auto rem_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        timeval tv{static_cast<long>(rem_us / 1000000), static_cast<long>(rem_us % 1000000)};
        fd_set rfds; FD_ZERO(&rfds); FD_SET(s, &rfds);
        int sr = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (sr == 0) return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QGA response"});
        if (sr < 0) { int err = last_socket_error(); close_native_socket(sock_h); return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {}, "select() read failed"}); }
        int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
        if (n <= 0) {
            if (n < 0 && last_socket_error() == WSAEWOULDBLOCK) continue;
            int err = (n < 0) ? last_socket_error() : 0;
            close_native_socket(sock_h);
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QGA peer closed connection"});
        }
        rx_buf.append(buf, static_cast<size_t>(n));
#else
        int fd = to_native_socket(sock_h);
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms)));
        if (pr == 0) return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out reading QGA response"});
        if (pr < 0) { if (errno == EINTR) continue; int err = errno; close_native_socket(sock_h); return std::unexpected(QmpError{QmpErrorCode::SocketError, err, {}, "poll() read failed"}); }
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            int err = (n < 0) ? errno : 0;
            close_native_socket(sock_h);
            return std::unexpected(QmpError{QmpErrorCode::Disconnected, err, {}, "QGA peer closed connection"});
        }
        rx_buf.append(buf, static_cast<size_t>(n));
#endif
    }
}

} // namespace

PlQemuGuestAgent::PlQemuGuestAgent() {
#if defined(_WIN32)
    (void)ensure_winsock();
#endif
}

PlQemuGuestAgent::~PlQemuGuestAgent() {
    disconnect();
}

std::expected<void, QmpError> PlQemuGuestAgent::connect(
    const QmpEndpoint& endpoint,
    std::chrono::milliseconds timeout) {
    if (is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::AlreadyConnected, 0, {}, "QGA already connected"});
    }
    if (timeout.count() <= 0) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "QGA timeout must be positive"});
    }
    auto deadline = std::chrono::steady_clock::now() + timeout;
    auto sock = connect_raw_endpoint(endpoint, deadline);
    if (!sock) return std::unexpected(sock.error());
    socket_handle_ = *sock;
    rx_buffer_.clear();
    return {};
}

void PlQemuGuestAgent::disconnect() noexcept {
    close_native_socket(socket_handle_);
    rx_buffer_.clear();
}

bool PlQemuGuestAgent::is_connected() const noexcept {
    return socket_handle_ != -1;
}

std::expected<QmpJson, QmpError> PlQemuGuestAgent::execute(
    std::string_view command,
    const QmpJson* arguments,
    std::chrono::milliseconds timeout) {
    if (!is_connected()) {
        return std::unexpected(QmpError{QmpErrorCode::NotConnected, 0, {}, "Not connected to QGA"});
    }
    if (command.empty() || contains_control_chars(command)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid QGA command name"});
    }
    QmpJson::Object req;
    req.emplace("execute", QmpJson(std::string(command)));
    if (arguments != nullptr) {
        if (!arguments->is_object()) {
            return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {},
                "QGA 'arguments' must be a JSON object"});
        }
        req.emplace("arguments", *arguments);
    }
    std::string wire = serialize_qmp_json(QmpJson(std::move(req)));
    wire.push_back('\n');

    auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds{1});
    if (auto sr = send_all_raw(socket_handle_, wire, deadline); !sr) {
        return std::unexpected(sr.error());
    }
    auto line = read_line_raw(socket_handle_, rx_buffer_, deadline);
    if (!line) return std::unexpected(line.error());

    auto parsed = parse_qmp_json(*line);
    if (!parsed) return std::unexpected(parsed.error());
    if (!parsed->is_object()) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {}, "QGA reply is not a JSON object"});
    }
    if (const QmpJson* ret = parsed->find("return")) {
        return *ret;
    }
    if (const QmpJson* err = parsed->find("error")) {
        std::string cls = "UnknownError";
        std::string desc = "QGA command failed";
        if (err->is_object()) {
            if (const QmpJson* c = err->find("class"); c && c->as_string()) cls = std::string(*c->as_string());
            if (const QmpJson* d = err->find("desc"); d && d->as_string()) desc = std::string(*d->as_string());
        }
        return std::unexpected(QmpError{QmpErrorCode::QmpCommandError, 0, std::move(cls), std::move(desc)});
    }
    return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {}, "QGA reply lacked 'return' or 'error'"});
}

std::expected<void, QmpError> PlQemuGuestAgent::ping(std::chrono::milliseconds timeout) {
    auto res = execute("guest-ping", nullptr, timeout);
    if (!res) return std::unexpected(res.error());
    return {};
}

std::expected<QgaExecResult, QmpError> PlQemuGuestAgent::exec(
    std::string_view path,
    std::span<const std::string> args,
    std::span<const std::string> env,
    std::string_view input_data,
    bool capture_output,
    std::chrono::milliseconds timeout) {
    if (path.empty() || contains_control_chars(path)) {
        return std::unexpected(QmpError{QmpErrorCode::InvalidArgument, 0, {}, "Invalid QGA exec path"});
    }
    auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds{1});

    QmpJson::Object exec_args;
    exec_args.emplace("path", QmpJson(std::string(path)));
    if (!args.empty()) {
        QmpJson::Array arr;
        arr.reserve(args.size());
        for (const auto& a : args) arr.emplace_back(a);
        exec_args.emplace("arg", QmpJson(std::move(arr)));
    }
    if (!env.empty()) {
        QmpJson::Array arr;
        arr.reserve(env.size());
        for (const auto& e : env) arr.emplace_back(e);
        exec_args.emplace("env", QmpJson(std::move(arr)));
    }
    if (!input_data.empty()) {
        exec_args.emplace("input-data", QmpJson(base64_encode(input_data)));
    }
    exec_args.emplace("capture-output", QmpJson(capture_output));

    QmpJson exec_json(std::move(exec_args));
    auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    auto started = execute("guest-exec", &exec_json, std::max(rem, std::chrono::milliseconds{1}));
    if (!started) return std::unexpected(started.error());
    const QmpJson* pid_j = started->find("pid");
    if (!pid_j || !pid_j->as_int()) {
        return std::unexpected(QmpError{QmpErrorCode::ProtocolError, 0, {}, "guest-exec response missing integer 'pid'"});
    }
    int64_t pid = *pid_j->as_int();

    QmpJson::Object st_args;
    st_args.emplace("pid", QmpJson(pid));
    QmpJson st_json(std::move(st_args));

    while (true) {
        rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (rem.count() <= 0) {
            return std::unexpected(QmpError{QmpErrorCode::Timeout, 0, {}, "Timed out waiting for guest-exec exit"});
        }
        auto st = execute("guest-exec-status", &st_json, rem);
        if (!st) return std::unexpected(st.error());
        const QmpJson* exited_j = st->find("exited");
        if (exited_j && exited_j->as_bool() && *exited_j->as_bool()) {
            QgaExecResult out;
            out.exited = true;
            if (const QmpJson* ec = st->find("exitcode"); ec && ec->as_int()) {
                out.exit_code = static_cast<int>(*ec->as_int());
            }
            if (const QmpJson* sig = st->find("signal"); sig && sig->as_int()) {
                out.signal = static_cast<int>(*sig->as_int());
            }
            if (const QmpJson* ot = st->find("out-truncated"); ot && ot->as_bool()) {
                out.out_truncated = *ot->as_bool();
            }
            if (const QmpJson* et = st->find("err-truncated"); et && et->as_bool()) {
                out.err_truncated = *et->as_bool();
            }
            if (const QmpJson* od = st->find("out-data"); od && od->as_string()) {
                auto dec = base64_decode(*od->as_string());
                if (!dec) return std::unexpected(dec.error());
                out.stdout_data = std::move(*dec);
            }
            if (const QmpJson* ed = st->find("err-data"); ed && ed->as_string()) {
                auto dec = base64_decode(*ed->as_string());
                if (!dec) return std::unexpected(dec.error());
                out.stderr_data = std::move(*dec);
            }
            return out;
        }
        auto sleep_for = std::min(rem, std::chrono::milliseconds{50});
        std::this_thread::sleep_for(sleep_for);
    }
}

} // namespace pl::virt::qemu
