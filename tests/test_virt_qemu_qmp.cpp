/*
 * PeripheralLink-Virtualization — QEMU QMP Orchestrator Integration Test (Mock QMP).
 *
 * Spins up an in-process, protocol-accurate loopback TCP Mock QMP Server and
 * exercises the full PlQemuOrchestrator lifecycle end-to-end:
 *   1. Launch CLI builder & security policy validation (16550A UART, IEEE 1284 parallel,
 *      qemu-xhci + usb-redir, isolated user netdev restrict=on, LAA MAC enforcement).
 *   2. Full QMP lifecycle: greeting -> qmp_capabilities -> query-status ->
 *      chardev-add + device_add (UART, parallel, usb-redir, isolated NIC) ->
 *      interleaved async QMP event + savevm / loadvm -> system_reset ->
 *      device_del + DeviceNotFound error -> collect_diagnostics -> quit.
 *   3. Fault/error coverage: malformed QMP greeting JSON, malformed QMP reply JSON,
 *      unexpected mid-session EOF disconnect, response timeout, and capabilities rejection.
 */

#include "pl_qemu_orchestrator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  if defined(_MSC_VER) || defined(__clang__)
#    pragma comment(lib, "ws2_32.lib")
#  endif
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

using namespace pl::virt::qemu;

int g_fail = 0;
#define CHECK(cond)                                                                        \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";        \
            ++g_fail;                                                                      \
        }                                                                                  \
    } while (0)

#if defined(_WIN32)
using NativeSock = SOCKET;
constexpr NativeSock kInvalidSock = INVALID_SOCKET;
void close_sock(NativeSock s) {
    if (s != INVALID_SOCKET) ::closesocket(s);
}
#else
using NativeSock = int;
constexpr NativeSock kInvalidSock = -1;
void close_sock(NativeSock s) {
    if (s >= 0) ::close(s);
}
#endif

bool send_text(NativeSock s, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
#if defined(_WIN32)
        int n = ::send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
        ssize_t n = ::send(s, data.data() + sent, data.size() - sent, 0);
#endif
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_line(NativeSock s, std::string& buf, std::string& out_line, int timeout_ms = 3000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        size_t nl = buf.find('\n');
        if (nl != std::string::npos) {
            out_line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
            return true;
        }
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
#if defined(_WIN32)
        timeval tv{};
        tv.tv_sec = static_cast<long>(rem_ms / 1000);
        tv.tv_usec = static_cast<long>((rem_ms % 1000) * 1000);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        if (::select(0, &rfds, nullptr, nullptr, &tv) <= 0) return false;
        char chunk[1024];
        int n = ::recv(s, chunk, static_cast<int>(sizeof(chunk)), 0);
        if (n <= 0) return false;
        buf.append(chunk, static_cast<size_t>(n));
#else
        pollfd pfd{s, POLLIN, 0};
        if (::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, rem_ms))) <= 0) return false;
        char chunk[1024];
        ssize_t n = ::recv(s, chunk, sizeof(chunk), 0);
        if (n <= 0) return false;
        buf.append(chunk, static_cast<size_t>(n));
#endif
    }
}

enum class MockQmpMode {
    NormalLifecycle,
    MalformedGreeting,
    MalformedReply,
    DisconnectOnCommand,
    SilentTimeoutOnCommand,
    RejectCapabilities,
    FailDeviceAdd
};

class MockQmpServer {
public:
    explicit MockQmpServer(MockQmpMode mode) : mode_(mode) {
#if defined(_WIN32)
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == kInvalidSock) return;

        int reuse = 1;
        ::setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR,
                     reinterpret_cast<const char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; /* Ephemeral OS-assigned port */

        if (::bind(listen_sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            close_sock(listen_sock_);
            listen_sock_ = kInvalidSock;
            return;
        }
        if (::listen(listen_sock_, 4) != 0) {
            close_sock(listen_sock_);
            listen_sock_ = kInvalidSock;
            return;
        }

        sockaddr_in bound{};
#if defined(_WIN32)
        int blen = static_cast<int>(sizeof(bound));
#else
        socklen_t blen = sizeof(bound);
#endif
        if (::getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
            port_ = ::ntohs(bound.sin_port);
        }

        worker_ = std::thread([this]() { serve(); });
    }

    ~MockQmpServer() {
        stop();
    }

    void stop() {
        stop_.store(true);
        if (listen_sock_ != kInvalidSock) {
            close_sock(listen_sock_);
            listen_sock_ = kInvalidSock;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] uint16_t port() const noexcept { return port_; }

    std::vector<std::string> recorded_commands() const {
        std::lock_guard<std::mutex> lk(mu_);
        return commands_;
    }

    std::set<std::string> recorded_snapshots() const {
        std::lock_guard<std::mutex> lk(mu_);
        return snapshots_;
    }

    std::map<std::string, std::string> active_devices() const {
        std::lock_guard<std::mutex> lk(mu_);
        return devices_;
    }

    std::set<std::string> active_chardevs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return chardevs_;
    }

    std::set<std::string> active_netdevs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return netdevs_;
    }

    bool saw_isolated_netdev() const {
        std::lock_guard<std::mutex> lk(mu_);
        return saw_isolated_netdev_;
    }

private:
    void serve() {
        if (listen_sock_ == kInvalidSock) return;
        sockaddr_in peer{};
#if defined(_WIN32)
        int plen = static_cast<int>(sizeof(peer));
#else
        socklen_t plen = sizeof(peer);
#endif
        NativeSock client = ::accept(listen_sock_, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (client == kInvalidSock) return;

        if (mode_ == MockQmpMode::MalformedGreeting) {
            (void)send_text(client, "{malformed_qmp_greeting_json\r\n");
            close_sock(client);
            return;
        }

        /* Standard QEMU QMP greeting */
        const std::string greeting =
            R"({"QMP":{"version":{"qemu":{"micro":2,"minor":1,"major":9},"package":"PeripheralLink-MockQMP"},"capabilities":["oob"]}})" "\r\n";
        if (!send_text(client, greeting)) {
            close_sock(client);
            return;
        }

        std::string rx_buf;
        std::string line;
        bool negotiated = false;

        while (!stop_.load() && recv_line(client, rx_buf, line, 4000)) {
            auto parsed = parse_qmp_json(line);
            if (!parsed || !parsed->is_object()) {
                (void)send_text(client, R"({"error":{"class":"GenericError","desc":"Invalid JSON request"}})" "\r\n");
                continue;
            }
            const QmpJson* exec_field = parsed->find("execute");
            if (!exec_field || !exec_field->as_string()) {
                (void)send_text(client, R"({"error":{"class":"GenericError","desc":"Missing execute field"}})" "\r\n");
                continue;
            }

            std::string cmd(*exec_field->as_string());
            const QmpJson* args = parsed->find("arguments");
            {
                std::lock_guard<std::mutex> lk(mu_);
                commands_.push_back(cmd);
            }

            if (cmd == "qmp_capabilities") {
                if (mode_ == MockQmpMode::RejectCapabilities) {
                    (void)send_text(client, R"({"error":{"class":"CommandNotFound","desc":"Capabilities rejected"}})" "\r\n");
                    break;
                }
                negotiated = true;
                (void)send_text(client, "{\"return\":{}}\r\n");
                continue;
            }

            if (!negotiated) {
                (void)send_text(client, R"({"error":{"class":"CommandNotFound","desc":"Expecting capabilities negotiation"}})" "\r\n");
                continue;
            }

            if (mode_ == MockQmpMode::MalformedReply) {
                (void)send_text(client, "{\"return\": [1, 2, broken}\r\n");
                break;
            }
            if (mode_ == MockQmpMode::DisconnectOnCommand) {
                break;
            }
            if (mode_ == MockQmpMode::SilentTimeoutOnCommand) {
                /* Wait until server stops or client disconnects without replying. */
                for (int i = 0; i < 40 && !stop_.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                }
                break;
            }

            if (cmd == "query-status") {
                (void)send_text(client, R"({"return":{"running":true,"singlestep":false,"status":"running"}})" "\r\n");
            } else if (cmd == "chardev-add") {
                if (args && args->find("id") && args->find("id")->as_string()) {
                    std::lock_guard<std::mutex> lk(mu_);
                    chardevs_.insert(std::string(*args->find("id")->as_string()));
                }
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "chardev-remove") {
                if (args && args->find("id") && args->find("id")->as_string()) {
                    std::lock_guard<std::mutex> lk(mu_);
                    chardevs_.erase(std::string(*args->find("id")->as_string()));
                }
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "netdev_add") {
                if (args && args->is_object()) {
                    if (auto* nid = args->find("id"); nid && nid->as_string()) {
                        std::lock_guard<std::mutex> lk(mu_);
                        netdevs_.insert(std::string(*nid->as_string()));
                    }
                    const QmpJson* type = args->find("type");
                    const QmpJson* restrict_flag = args->find("restrict");
                    if (type && type->as_string() == std::optional<std::string_view>("user") &&
                        restrict_flag && restrict_flag->as_bool() == std::optional<bool>(true)) {
                        std::lock_guard<std::mutex> lk(mu_);
                        saw_isolated_netdev_ = true;
                    }
                }
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "netdev_del") {
                if (args && args->find("id") && args->find("id")->as_string()) {
                    std::lock_guard<std::mutex> lk(mu_);
                    netdevs_.erase(std::string(*args->find("id")->as_string()));
                }
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "device_add") {
                if (mode_ == MockQmpMode::FailDeviceAdd) {
                    (void)send_text(client, R"({"error":{"class":"GenericError","desc":"Simulated device_add failure"}})" "\r\n");
                    continue;
                }
                std::string dev_id;
                std::string driver;
                if (args && args->is_object()) {
                    if (auto* i = args->find("id"); i && i->as_string()) dev_id = std::string(*i->as_string());
                    if (auto* d = args->find("driver"); d && d->as_string()) driver = std::string(*d->as_string());
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    devices_[dev_id] = driver;
                }
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "device_del") {
                std::string dev_id;
                if (args && args->find("id") && args->find("id")->as_string()) {
                    dev_id = std::string(*args->find("id")->as_string());
                }
                bool existed = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    existed = (devices_.erase(dev_id) > 0);
                }
                if (!existed) {
                    (void)send_text(client, R"({"error":{"class":"DeviceNotFound","desc":"Device not found"}})" "\r\n");
                } else {
                    std::string ev = R"({"event":"DEVICE_DELETED","data":{"device":")" + dev_id +
                                     R"("},"timestamp":{"seconds":1700000001,"microseconds":500}})" "\r\n";
                    (void)send_text(client, ev);
                    (void)send_text(client, "{\"return\":{}}\r\n");
                }
            } else if (cmd == "human-monitor-command") {
                std::string hmp;
                if (args && args->find("command-line") && args->find("command-line")->as_string()) {
                    hmp = std::string(*args->find("command-line")->as_string());
                }
                if (hmp.rfind("savevm ", 0) == 0) {
                    std::string tag = hmp.substr(7);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        snapshots_.insert(tag);
                    }
                    /* Interleave an async QMP event before command reply to verify event filtering. */
                    (void)send_text(client,
                        R"({"event":"RTC_CHANGE","data":{"offset":0},"timestamp":{"seconds":1700000002,"microseconds":100}})" "\r\n");
                    (void)send_text(client, "{\"return\":\"\"}\r\n");
                } else if (hmp.rfind("loadvm ", 0) == 0) {
                    std::string tag = hmp.substr(7);
                    bool found = false;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        found = snapshots_.contains(tag);
                    }
                    if (found) {
                        (void)send_text(client, "{\"return\":\"\"}\r\n");
                    } else {
                        (void)send_text(client, R"({"error":{"class":"GenericError","desc":"Snapshot not found"}})" "\r\n");
                    }
                } else {
                    (void)send_text(client, R"({"error":{"class":"GenericError","desc":"Unsupported HMP command"}})" "\r\n");
                }
            } else if (cmd == "system_reset") {
                (void)send_text(client,
                    R"({"event":"RESET","data":{"guest":false,"reason":"host-qmp-system-reset"},"timestamp":{"seconds":1700000003,"microseconds":200}})" "\r\n");
                (void)send_text(client, "{\"return\":{}}\r\n");
            } else if (cmd == "quit") {
                (void)send_text(client,
                    R"({"event":"SHUTDOWN","data":{"guest":false,"reason":"host-qmp-quit"},"timestamp":{"seconds":1700000004,"microseconds":300}})" "\r\n");
                (void)send_text(client, "{\"return\":{}}\r\n");
                break;
            } else {
                (void)send_text(client, R"({"error":{"class":"CommandNotFound","desc":"Unknown QMP command"}})" "\r\n");
            }
        }

        close_sock(client);
    }

    MockQmpMode mode_;
    NativeSock listen_sock_{kInvalidSock};
    uint16_t port_{0};
    std::atomic<bool> stop_{false};
    std::thread worker_;

    mutable std::mutex mu_;
    std::vector<std::string> commands_;
    std::set<std::string> chardevs_;
    std::set<std::string> netdevs_;
    std::set<std::string> snapshots_;
    std::map<std::string, std::string> devices_;
    bool saw_isolated_netdev_{false};
};

void test_launch_cli_builder_and_security_guards() {
    QemuLaunchConfig cfg;
    cfg.disk_image_path = "guest-overlay.qcow2";
    cfg.console_log_path = "guest_console.log";
    cfg.qmp = QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", 4444, {}};

    QemuSerialSpec ser;
    ser.id = "plser0";
    ser.chardev_id = "plser0_chr";
    ser.port = 19201;
    ser.iobase = 0x3f8;
    ser.irq = 4;
    cfg.serial_devices.push_back(ser);

    QemuParallelSpec par;
    par.id = "plpar0";
    par.chardev_id = "plpar0_chr";
    par.port = 19202;
    par.iobase = 0x378;
    par.irq = 7;
    cfg.parallel_devices.push_back(par);

    QemuUsbRedirSpec usb;
    usb.id = "plusb0";
    usb.chardev_id = "plusb0_chr";
    usb.bus = "xhci0.0";
    usb.port = 19203;
    cfg.usb_redir_devices.push_back(usb);

    QemuNicSpec nic;
    nic.id = "plnic0";
    nic.netdev_id = "plnet0";
    nic.model = QemuNicSpec::Model::E1000e;
    nic.mac_address = "02:50:4c:51:00:01";
    nic.isolated_user_net = true;
    cfg.nic_devices.push_back(nic);

    auto argv = build_qemu_argv(cfg);
    CHECK(argv.has_value());
    if (argv) {
        std::string joined = format_qemu_command_line(*argv);
        CHECK(joined.find("-nodefaults") != std::string::npos);
        CHECK(joined.find("-nographic") != std::string::npos);
        CHECK(joined.find("-snapshot") != std::string::npos);
        CHECK(joined.find("-qmp tcp:127.0.0.1:4444,server=on,wait=off") != std::string::npos);
        CHECK(joined.find("isa-serial,id=plser0,chardev=plser0_chr,iobase=0x3f8,irq=4") != std::string::npos);
        CHECK(joined.find("isa-parallel,id=plpar0,chardev=plpar0_chr,iobase=0x378,irq=7") != std::string::npos);
        CHECK(joined.find("qemu-xhci,id=xhci0") != std::string::npos);
        CHECK(joined.find("usb-redir,id=plusb0,chardev=plusb0_chr,bus=xhci0.0") != std::string::npos);
        CHECK(joined.find("user,id=plnet0,restrict=on,net=192.0.2.0/24,dhcpstart=192.0.2.15") != std::string::npos);
        CHECK(joined.find("e1000e,id=plnic0,netdev=plnet0,mac=02:50:4c:51:00:01") != std::string::npos);
    }

    /* Security guard 1: Refuse non-isolated NIC bridging */
    QemuLaunchConfig bad_net = cfg;
    bad_net.nic_devices[0].isolated_user_net = false;
    auto bad_net_res = build_qemu_argv(bad_net);
    CHECK(!bad_net_res.has_value() && bad_net_res.error().code == QmpErrorCode::InvalidArgument);

    /* Security guard 2: Refuse non-LAA or multicast MAC addresses */
    CHECK(is_valid_laa_unicast_mac("02:50:4c:51:00:01"));
    CHECK(!is_valid_laa_unicast_mac("00:00:5e:00:53:01")); /* Globally unique OUI (RFC 9542 doc MAC) rejected */
    CHECK(!is_valid_laa_unicast_mac("03:50:4c:51:00:01")); /* Multicast bit set rejected */

    QemuLaunchConfig bad_mac = cfg;
    bad_mac.nic_devices[0].mac_address = "00:00:5e:00:53:02";
    auto bad_mac_res = build_qemu_argv(bad_mac);
    CHECK(!bad_mac_res.has_value() && bad_mac_res.error().code == QmpErrorCode::InvalidArgument);

    /* Security guard 3: Reject non-loopback QMP TCP binding */
    QemuLaunchConfig bad_qmp = cfg;
    bad_qmp.qmp.host = "0.0.0.0";
    auto bad_qmp_res = build_qemu_argv(bad_qmp);
    CHECK(!bad_qmp_res.has_value() && bad_qmp_res.error().code == QmpErrorCode::InvalidArgument);

    /* Security guard 4: Reject HMP/CLI injection in snapshot tags and IDs */
    CHECK(is_valid_snapshot_tag("baseline-v1.0_ok"));
    CHECK(!is_valid_snapshot_tag("snap1; quit"));
    CHECK(!is_valid_snapshot_tag("snap\nquit"));
    CHECK(!is_valid_qemu_id("dev,evil=1"));
    CHECK(!is_valid_qemu_id("1starts_with_digit"));

    /* Security guard 5: Reject control characters in kernel_path / initrd_path / kernel_append */
    {
        QemuLaunchConfig ok_kern = cfg;
        ok_kern.kernel_path = "vmlinuz";
        ok_kern.initrd_path = "initrd.img";
        ok_kern.kernel_append = "console=ttyS0,115200 root=/dev/vda";
        CHECK(build_qemu_argv(ok_kern).has_value());

        QemuLaunchConfig bad_kp = ok_kern;
        bad_kp.kernel_path = "vmlinuz\n-evil";
        CHECK(!build_qemu_argv(bad_kp).has_value());

        QemuLaunchConfig bad_ip = ok_kern;
        bad_ip.initrd_path = "initrd\r.img";
        CHECK(!build_qemu_argv(bad_ip).has_value());

        QemuLaunchConfig bad_ka = ok_kern;
        bad_ka.kernel_append = "console=ttyS0\x1b[31m";
        CHECK(!build_qemu_argv(bad_ka).has_value());
    }
}

void test_full_qmp_lifecycle_end_to_end() {
    MockQmpServer server(MockQmpMode::NormalLifecycle);
    CHECK(server.port() != 0);

    PlQemuOrchestrator orch;
    std::vector<std::string> callback_events;
    orch.set_event_callback([&](const QmpEvent& ev) {
        callback_events.push_back(ev.name);
    });

    /* 1. Connect + QMP greeting + qmp_capabilities handshake */
    QmpEndpoint ep{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}};
    auto greet = orch.connect(ep, std::chrono::milliseconds{3000});
    CHECK(greet.has_value());
    if (!greet) return;
    CHECK(greet->major == 9 && greet->minor == 1 && greet->micro == 2);
    CHECK(greet->package == "PeripheralLink-MockQMP");
    CHECK(greet->capabilities.size() == 1u && greet->capabilities[0] == "oob");
    CHECK(orch.is_connected());

    /* 2. query-status */
    auto st = orch.query_status();
    CHECK(st.has_value() && st->running && st->status == "running");

    /* 3. Attach 16550A UART, IEEE 1284 Parallel, USB-redir, and isolated NIC dynamically */
    QemuSerialSpec ser;
    ser.id = "plser0";
    ser.chardev_id = "plser0_chr";
    ser.port = 19201;
    CHECK(orch.attach_serial_uart(ser).has_value());

    QemuParallelSpec par;
    par.id = "plpar0";
    par.chardev_id = "plpar0_chr";
    par.port = 19202;
    CHECK(orch.attach_parallel_port(par).has_value());

    QemuUsbRedirSpec usb;
    usb.id = "plusb0";
    usb.chardev_id = "plusb0_chr";
    usb.bus = "xhci0.0";
    usb.port = 19203;
    CHECK(orch.attach_usb_redir(usb).has_value());

    QemuNicSpec nic;
    nic.id = "plnic0";
    nic.netdev_id = "plnet0";
    nic.model = QemuNicSpec::Model::VirtioNetPci;
    nic.mac_address = "02:50:4c:51:00:02";
    nic.isolated_user_net = true;
    CHECK(orch.attach_isolated_nic(nic).has_value());
    CHECK(orch.attached_devices().size() == 4u);
    CHECK(server.saw_isolated_netdev());

    auto devs = server.active_devices();
    CHECK(devs["plser0"] == "isa-serial");
    CHECK(devs["plpar0"] == "isa-parallel");
    CHECK(devs["plusb0"] == "usb-redir");
    CHECK(devs["plnic0"] == "virtio-net-pci");

    /* 4. Reject HMP injection before touching wire */
    auto bad_snap = orch.save_snapshot("snap; quit");
    CHECK(!bad_snap.has_value() && bad_snap.error().code == QmpErrorCode::InvalidArgument);

    /* 5. Snapshot save & restore (server emits interleaved RTC_CHANGE async event on savevm) */
    auto saved = orch.save_snapshot("baseline-v1");
    CHECK(saved.has_value());
    CHECK(server.recorded_snapshots().contains("baseline-v1"));
    CHECK(std::find(callback_events.begin(), callback_events.end(), "RTC_CHANGE") != callback_events.end());

    auto loaded = orch.load_snapshot("baseline-v1");
    CHECK(loaded.has_value());

    /* 6. System reset (server emits RESET event) */
    CHECK(orch.system_reset().has_value());
    CHECK(std::find(callback_events.begin(), callback_events.end(), "RESET") != callback_events.end());

    /* 7. Dynamic device removal + DeviceNotFound QMP error check */
    CHECK(orch.device_del("plusb0").has_value());
    CHECK(orch.device_del("plser0").has_value());
    CHECK(orch.device_del("plpar0").has_value());
    CHECK(orch.device_del("plnic0").has_value());
    CHECK(orch.attached_devices().empty());
    CHECK(std::find(callback_events.begin(), callback_events.end(), "DEVICE_DELETED") != callback_events.end());

    auto del_missing = orch.device_del("nonexistent0");
    CHECK(!del_missing.has_value());
    if (!del_missing) {
        CHECK(del_missing.error().code == QmpErrorCode::QmpCommandError);
        CHECK(del_missing.error().qmp_class == "DeviceNotFound");
    }

    /* 8. Diagnostic / crash artifact collection */
    auto tmp_dir = std::filesystem::temp_directory_path() / "pl_virt_qemu_diag_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    auto bundle = orch.collect_diagnostics(tmp_dir.string());
    CHECK(bundle.has_value());
    if (bundle) {
        CHECK(std::filesystem::exists(bundle->transcript_path));
        CHECK(std::filesystem::exists(bundle->summary_path));
        CHECK(bundle->transcript_lines >= 10u);
        CHECK(bundle->event_count >= 3u);
        std::ifstream sf(bundle->summary_path);
        std::string summary((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
        CHECK(summary.find("non-deterministic") != std::string::npos);
        CHECK(summary.find("9.1.2") != std::string::npos);
    }
    std::filesystem::remove_all(tmp_dir, ec);

    /* 9. Graceful quit + cleanup */
    CHECK(orch.quit().has_value());
    CHECK(std::find(callback_events.begin(), callback_events.end(), "SHUTDOWN") != callback_events.end());
    orch.cleanup();
    CHECK(!orch.is_connected());
}

void test_qmp_error_and_fault_handling() {
    /* 1. Malformed QMP greeting JSON */
    {
        MockQmpServer server(MockQmpMode::MalformedGreeting);
        PlQemuOrchestrator orch;
        auto res = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(!res.has_value() && res.error().code == QmpErrorCode::ProtocolError);
        CHECK(!orch.is_connected());
    }

    /* 2. qmp_capabilities rejection */
    {
        MockQmpServer server(MockQmpMode::RejectCapabilities);
        PlQemuOrchestrator orch;
        auto res = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(!res.has_value() && res.error().code == QmpErrorCode::QmpCommandError);
        CHECK(!orch.is_connected());
    }

    /* 3. Malformed QMP command reply JSON */
    {
        MockQmpServer server(MockQmpMode::MalformedReply);
        PlQemuOrchestrator orch;
        auto greet = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(greet.has_value());
        auto st = orch.query_status();
        CHECK(!st.has_value() && st.error().code == QmpErrorCode::ProtocolError);
    }

    /* 4. Unexpected peer disconnect (EOF) mid-session */
    {
        MockQmpServer server(MockQmpMode::DisconnectOnCommand);
        PlQemuOrchestrator orch;
        auto greet = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(greet.has_value());
        auto st = orch.query_status();
        CHECK(!st.has_value() && st.error().code == QmpErrorCode::Disconnected);
        CHECK(!orch.is_connected());
    }

    /* 5. Bounded response timeout */
    {
        MockQmpServer server(MockQmpMode::SilentTimeoutOnCommand);
        PlQemuOrchestrator orch;
        auto greet = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(greet.has_value());
        auto t0 = std::chrono::steady_clock::now();
        auto st = orch.query_status(std::chrono::milliseconds{150});
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0);
        CHECK(!st.has_value() && st.error().code == QmpErrorCode::Timeout);
        CHECK(elapsed.count() >= 100 && elapsed.count() < 2000);
        server.stop();
    }

    /* 6. JSON parser boundary / malformed inputs & non-finite double serialization */
    CHECK(!parse_qmp_json("").has_value());
    CHECK(!parse_qmp_json("{\"a\": 1} trailing").has_value());
    CHECK(!parse_qmp_json("{\"a\": \"unterminated}").has_value());
    CHECK(!parse_qmp_json(std::string(40, '[') + std::string(40, ']')).has_value());
    {
        std::string s_nan = serialize_qmp_json(QmpJson(std::numeric_limits<double>::quiet_NaN()));
        std::string s_inf = serialize_qmp_json(QmpJson(std::numeric_limits<double>::infinity()));
        std::string s_ninf = serialize_qmp_json(QmpJson(-std::numeric_limits<double>::infinity()));
        CHECK(s_nan == "null");
        CHECK(s_inf == "null");
        CHECK(s_ninf == "null");
        auto parsed_nan = parse_qmp_json(s_nan);
        CHECK(parsed_nan.has_value() && parsed_nan->is_null());
    }

    /* 7. attach_* rollback (chardev-remove / netdev_del) on device_add failure */
    {
        MockQmpServer server(MockQmpMode::FailDeviceAdd);
        PlQemuOrchestrator orch;
        auto greet = orch.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", server.port(), {}});
        CHECK(greet.has_value());

        QemuSerialSpec ser;
        CHECK(!orch.attach_serial_uart(ser).has_value());
        QemuParallelSpec par;
        CHECK(!orch.attach_parallel_port(par).has_value());
        QemuUsbRedirSpec usb;
        CHECK(!orch.attach_usb_redir(usb).has_value());
        QemuNicSpec nic;
        CHECK(!orch.attach_isolated_nic(nic).has_value());

        CHECK(server.active_chardevs().empty());
        CHECK(server.active_netdevs().empty());
        CHECK(orch.attached_devices().empty());
        auto cmds = server.recorded_commands();
        CHECK(std::count(cmds.begin(), cmds.end(), "chardev-remove") == 3);
        CHECK(std::count(cmds.begin(), cmds.end(), "netdev_del") == 1);
    }
}

void test_accelerator_base64_and_mock_qga() {
    /* 1. Accelerator selection in build_qemu_argv (KVM, WHPX, TCG, Auto) */
    {
        QemuLaunchConfig cfg;
        cfg.machine = "q35";
        cfg.accelerator = QemuAccelerator::Kvm;
        auto a_kvm = build_qemu_argv(cfg);
        CHECK(a_kvm.has_value());
        CHECK(std::find(a_kvm->begin(), a_kvm->end(), "q35,accel=kvm") != a_kvm->end());

        cfg.accelerator = QemuAccelerator::Whpx;
        auto a_whpx = build_qemu_argv(cfg);
        CHECK(a_whpx.has_value());
        CHECK(std::find(a_whpx->begin(), a_whpx->end(), "q35,accel=whpx") != a_whpx->end());

        cfg.accelerator = QemuAccelerator::Tcg;
        auto a_tcg = build_qemu_argv(cfg);
        CHECK(a_tcg.has_value());
        CHECK(std::find(a_tcg->begin(), a_tcg->end(), "q35,accel=tcg") != a_tcg->end());

        cfg.accelerator = QemuAccelerator::Auto;
        cfg.enable_kvm = false;
        auto a_auto = build_qemu_argv(cfg);
        CHECK(a_auto.has_value());
        CHECK(std::find(a_auto->begin(), a_auto->end(), "q35") != a_auto->end());

        cfg.enable_guest_agent = true;
        cfg.guest_agent = QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", 4449, {}};
        auto a_qga = build_qemu_argv(cfg);
        CHECK(a_qga.has_value());
        CHECK(std::find(a_qga->begin(), a_qga->end(), "virtio-serial-pci,id=plvser0") != a_qga->end());
        CHECK(std::find(a_qga->begin(), a_qga->end(),
            "virtserialport,bus=plvser0.0,chardev=plqga0,name=org.qemu.guest_agent.0") != a_qga->end());
    }

    /* 2. Base64 RFC 4648 encode/decode + invalid padding/length */
    CHECK(base64_encode("") == "");
    CHECK(base64_encode("f") == "Zg==");
    CHECK(base64_encode("fo") == "Zm8=");
    CHECK(base64_encode("foo") == "Zm9v");
    CHECK(base64_encode("hello-qga\n") == "aGVsbG8tcWdhCg==");
    auto d1 = base64_decode("aGVsbG8tcWdhCg==");
    CHECK(d1.has_value() && *d1 == "hello-qga\n");
    CHECK(!base64_decode("abc").has_value());
    CHECK(!base64_decode("a=bc").has_value());
    CHECK(!base64_decode("!!!!").has_value());

    /* 3. PlQemuGuestAgent ping + exec over mock loopback TCP */
    {
        PlQemuGuestAgent ensure_wsa;
        NativeSock listen_s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(listen_s != kInvalidSock);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(listen_s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(listen_s, 1) == 0);
#if defined(_WIN32)
        int alen = static_cast<int>(sizeof(addr));
#else
        socklen_t alen = sizeof(addr);
#endif
        CHECK(::getsockname(listen_s, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        uint16_t port = ntohs(addr.sin_port);

        std::thread srv([listen_s]() {
            NativeSock c = ::accept(listen_s, nullptr, nullptr);
            close_sock(listen_s);
            if (c == kInvalidSock) return;
            std::string buf, line;
            int status_polls = 0;
            while (recv_line(c, buf, line, 3000)) {
                auto parsed = parse_qmp_json(line);
                if (!parsed || !parsed->find("execute") || !parsed->find("execute")->as_string()) break;
                auto cmd = *parsed->find("execute")->as_string();
                if (cmd == "guest-ping") {
                    send_text(c, "{\"return\":{}}\n");
                } else if (cmd == "guest-exec") {
                    send_text(c, "{\"return\":{\"pid\":4242}}\n");
                } else if (cmd == "guest-exec-status") {
                    if (++status_polls == 1) {
                        send_text(c, "{\"return\":{\"exited\":false}}\n");
                    } else {
                        send_text(c, "{\"return\":{\"exited\":true,\"exitcode\":0,\"out-data\":\"aGVsbG8tcWdhCg==\"}}\n");
                    }
                } else {
                    send_text(c, "{\"error\":{\"class\":\"CommandNotFound\",\"desc\":\"nope\"}}\n");
                }
            }
            close_sock(c);
        });

        PlQemuGuestAgent qga;
        CHECK(qga.connect(QmpEndpoint{QmpTransport::TcpLoopback, "127.0.0.1", port, {}}).has_value());
        CHECK(qga.ping().has_value());
        std::vector<std::string> args = {"hello-qga"};
        auto er = qga.exec("/bin/echo", args);
        CHECK(er.has_value());
        if (er) {
            CHECK(er->exited && er->exit_code == 0);
            CHECK(er->stdout_data == "hello-qga\n");
        }
        qga.disconnect();
        srv.join();
    }
}

} // namespace

int main() {
    test_launch_cli_builder_and_security_guards();
    test_full_qmp_lifecycle_end_to_end();
    test_qmp_error_and_fault_handling();
    test_accelerator_base64_and_mock_qga();

    if (g_fail > 0) {
        std::cerr << "Virtualization QEMU QMP Orchestrator tests FAILED (" << g_fail << ")\n";
        return 1;
    }
    std::cout << "Virtualization QEMU QMP Orchestrator tests PASSED (Mock QMP lifecycle, controller attach/detach, snapshots, diagnostics & fault handling).\n";
    return 0;
}
