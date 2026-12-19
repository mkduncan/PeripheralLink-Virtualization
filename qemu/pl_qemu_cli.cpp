/*
 * PeripheralLink-Virtualization — CLI driver for PlQemuOrchestrator & PlQemuGuestAgent.
 *
 * Subcommands:
 *   launch       Launch QEMU (detached) and wait for QMP handshake; prints JSON {"pid":..., "qemu":...}.
 *   qmp-status   Connect to QMP and print {"running":..., "status":...}.
 *   qga-wait     Poll QGA guest-ping until reachable or timeout.
 *   qga-exec     Run a command in the guest via QGA guest-exec and print JSON result.
 *   hotplug-test Attach/detach serial (virtserialport), USB (usb-mouse on xhci0.0),
 *                and isolated NIC (virtio-net-pci, restrict=on), optionally run
 *                savevm/loadvm and system_reset, collect diagnostics, and print JSON.
 *   quit         Send QMP quit command.
 */

#include "pl_qemu_orchestrator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

using namespace pl::virt::qemu;

void print_usage() {
    std::cerr <<
        "Usage: pl_qemu_cli <launch|qmp-status|qga-wait|qga-exec|hotplug-test|quit> [options]\n";
}

bool parse_u16(std::string_view s, uint16_t& out) {
    char* end = nullptr;
    unsigned long v = std::strtoul(std::string(s).c_str(), &end, 10);
    if (!end || *end != '\0' || v > 65535ul) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

bool parse_u32(std::string_view s, uint32_t& out) {
    char* end = nullptr;
    unsigned long v = std::strtoul(std::string(s).c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = static_cast<uint32_t>(v);
    return true;
}

std::expected<QmpGreeting, QmpError> connect_qmp_retry(
    PlQemuOrchestrator& orch,
    const QmpEndpoint& ep,
    std::chrono::milliseconds total_timeout) {
    auto deadline = std::chrono::steady_clock::now() + total_timeout;
    QmpError last_err{QmpErrorCode::Timeout, 0, {}, "Timed out connecting to QMP"};
    while (std::chrono::steady_clock::now() < deadline) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        auto attempt = std::min(rem, std::chrono::milliseconds{1000});
        auto res = orch.connect(ep, std::max(attempt, std::chrono::milliseconds{50}));
        if (res) return res;
        last_err = res.error();
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    return std::unexpected(last_err);
}

int cmd_launch(int argc, char** argv) {
    QemuLaunchConfig cfg;
    QemuNicSpec nic;
    bool add_nic = false;
    uint32_t timeout_ms = 20000;
    uint16_t ssh_host_port = 0;

    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        auto need = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << a << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--qemu") cfg.qemu_binary = std::string(need());
        else if (a == "--machine") cfg.machine = std::string(need());
        else if (a == "--cpu") cfg.cpu_model = std::string(need());
        else if (a == "--accel") {
            auto v = need();
            if (v == "kvm") { cfg.accelerator = QemuAccelerator::Kvm; cfg.enable_kvm = true; }
            else if (v == "whpx") cfg.accelerator = QemuAccelerator::Whpx;
            else if (v == "tcg") cfg.accelerator = QemuAccelerator::Tcg;
            else if (v == "auto") cfg.accelerator = QemuAccelerator::Auto;
            else { std::cerr << "Invalid --accel: " << v << "\n"; return 2; }
        }
        else if (a == "--memory") { if (!parse_u32(need(), cfg.memory_mb)) return 2; }
        else if (a == "--smp") { if (!parse_u32(need(), cfg.smp_cpus)) return 2; }
        else if (a == "--disk") cfg.disk_image_path = std::string(need());
        else if (a == "--cdrom") cfg.cdrom_iso_path = std::string(need());
        else if (a == "--kernel") cfg.kernel_path = std::string(need());
        else if (a == "--initrd") cfg.initrd_path = std::string(need());
        else if (a == "--append") cfg.kernel_append = std::string(need());
        else if (a == "--console-log") cfg.console_log_path = std::string(need());
        else if (a == "--run-dir") cfg.run_dir = std::string(need());
        else if (a == "--no-snapshot") cfg.snapshot_overlay = false;
        else if (a == "--no-xhci") cfg.enable_xhci = false;
        else if (a == "--qmp-unix") {
            cfg.qmp.transport = QmpTransport::UnixDomain;
            cfg.qmp.unix_path = std::string(need());
        }
        else if (a == "--qmp-tcp") {
            auto v = need();
            auto colon = v.rfind(':');
            if (colon == std::string_view::npos) return 2;
            cfg.qmp.transport = QmpTransport::TcpLoopback;
            cfg.qmp.host = std::string(v.substr(0, colon));
            if (!parse_u16(v.substr(colon + 1), cfg.qmp.port)) return 2;
        }
        else if (a == "--qga-unix") {
            cfg.enable_guest_agent = true;
            cfg.enable_virtio_serial = true;
            cfg.guest_agent.transport = QmpTransport::UnixDomain;
            cfg.guest_agent.unix_path = std::string(need());
        }
        else if (a == "--qga-tcp") {
            auto v = need();
            auto colon = v.rfind(':');
            if (colon == std::string_view::npos) return 2;
            cfg.enable_guest_agent = true;
            cfg.enable_virtio_serial = true;
            cfg.guest_agent.transport = QmpTransport::TcpLoopback;
            cfg.guest_agent.host = std::string(v.substr(0, colon));
            if (!parse_u16(v.substr(colon + 1), cfg.guest_agent.port)) return 2;
        }
        else if (a == "--nic") { add_nic = true; }
        else if (a == "--ssh-host-port") {
            add_nic = true;
            if (!parse_u16(need(), ssh_host_port)) return 2;
        }
        else if (a == "--slirp-outbound") {
            add_nic = true;
            nic.allow_slirp_outbound = true;
        }
        else if (a == "--subnet") {
            add_nic = true;
            nic.subnet = std::string(need());
        }
        else if (a == "--dhcp-start") {
            add_nic = true;
            nic.dhcp_start = std::string(need());
        }
        else if (a == "--timeout-ms") { if (!parse_u32(need(), timeout_ms)) return 2; }
        else { std::cerr << "Unknown option: " << a << "\n"; return 2; }
    }

    if (add_nic) {
        nic.id = "plnic0";
        nic.netdev_id = "plnet0";
        nic.isolated_user_net = true;
        nic.loopback_hostfwd_host_port = ssh_host_port;
        nic.loopback_hostfwd_guest_port = ssh_host_port ? 22u : 0u;
        cfg.nic_devices.push_back(nic);
    }

    PlQemuOrchestrator orch;
    if (auto lr = orch.launch_process(cfg); !lr) {
        std::cerr << "launch failed: " << lr.error().message << " (os_error=" << lr.error().os_error << ")\n";
        return 1;
    }

    auto greet = connect_qmp_retry(orch, cfg.qmp, std::chrono::milliseconds{timeout_ms});
    if (!greet) {
        std::cerr << "QMP handshake failed after launch: " << greet.error().message << "\n";
        orch.cleanup();
        return 1;
    }

    int64_t pid = orch.detach_process();
    orch.disconnect();

    QmpJson::Object out;
    out.emplace("pid", QmpJson(pid));
    out.emplace("qemu_version", QmpJson(
        std::to_string(greet->major) + "." + std::to_string(greet->minor) + "." + std::to_string(greet->micro)));
    out.emplace("package", QmpJson(greet->package));
    std::cout << serialize_qmp_json(QmpJson(std::move(out))) << "\n";
    return 0;
}

bool parse_qmp_or_qga_ep(std::string_view flag, std::string_view val, QmpEndpoint& ep) {
    if (flag.ends_with("-unix")) {
        ep.transport = QmpTransport::UnixDomain;
        ep.unix_path = std::string(val);
        return true;
    }
    auto colon = val.rfind(':');
    if (colon == std::string_view::npos) return false;
    ep.transport = QmpTransport::TcpLoopback;
    ep.host = std::string(val.substr(0, colon));
    return parse_u16(val.substr(colon + 1), ep.port);
}

int cmd_qmp_status(int argc, char** argv) {
    QmpEndpoint ep;
    uint32_t timeout_ms = 5000;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if ((a == "--qmp-unix" || a == "--qmp-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else if (a == "--timeout-ms" && i + 1 < argc) {
            if (!parse_u32(argv[++i], timeout_ms)) return 2;
        } else return 2;
    }
    PlQemuOrchestrator orch;
    if (auto g = orch.connect(ep, std::chrono::milliseconds{timeout_ms}); !g) {
        std::cerr << g.error().message << "\n";
        return 1;
    }
    auto st = orch.query_status(std::chrono::milliseconds{timeout_ms});
    if (!st) { std::cerr << st.error().message << "\n"; return 1; }
    QmpJson::Object out;
    out.emplace("running", QmpJson(st->running));
    out.emplace("status", QmpJson(st->status));
    std::cout << serialize_qmp_json(QmpJson(std::move(out))) << "\n";
    return 0;
}

int cmd_qga_wait(int argc, char** argv) {
    QmpEndpoint ep;
    uint32_t timeout_ms = 60000;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if ((a == "--qga-unix" || a == "--qga-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else if (a == "--timeout-ms" && i + 1 < argc) {
            if (!parse_u32(argv[++i], timeout_ms)) return 2;
        } else return 2;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms};
    std::string last_msg = "timeout";
    while (std::chrono::steady_clock::now() < deadline) {
        PlQemuGuestAgent qga;
        auto cr = qga.connect(ep, std::chrono::milliseconds{1000});
        if (cr) {
            auto pr = qga.ping(std::chrono::milliseconds{1500});
            if (pr) {
                std::cout << "{\"ok\":true}\n";
                return 0;
            }
            last_msg = pr.error().message;
        } else {
            last_msg = cr.error().message;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{500});
    }
    std::cerr << "qga-wait timed out: " << last_msg << "\n";
    return 1;
}

int cmd_qga_exec(int argc, char** argv) {
    QmpEndpoint ep;
    uint32_t timeout_ms = 60000;
    std::string path;
    std::vector<std::string> args;
    bool in_args = false;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if (in_args) {
            if (path.empty()) path = std::string(a);
            else args.emplace_back(a);
            continue;
        }
        if (a == "--") { in_args = true; continue; }
        if ((a == "--qga-unix" || a == "--qga-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else if (a == "--timeout-ms" && i + 1 < argc) {
            if (!parse_u32(argv[++i], timeout_ms)) return 2;
        } else if (path.empty()) {
            path = std::string(a);
        } else {
            args.emplace_back(a);
        }
    }
    if (path.empty()) { std::cerr << "qga-exec requires a command path\n"; return 2; }
    PlQemuGuestAgent qga;
    if (auto cr = qga.connect(ep, std::chrono::milliseconds{5000}); !cr) {
        std::cerr << "qga connect failed: " << cr.error().message << "\n";
        return 1;
    }
    auto res = qga.exec(path, args, {}, {}, true, std::chrono::milliseconds{timeout_ms});
    if (!res) {
        std::cerr << "qga exec failed: " << res.error().message << " (" << res.error().qmp_class << ")\n";
        return 1;
    }
    QmpJson::Object out;
    out.emplace("exited", QmpJson(res->exited));
    out.emplace("exit_code", QmpJson(res->exit_code));
    out.emplace("stdout", QmpJson(res->stdout_data));
    out.emplace("stderr", QmpJson(res->stderr_data));
    std::cout << serialize_qmp_json(QmpJson(std::move(out))) << "\n";
    return res->exit_code == 0 ? 0 : 1;
}

bool qmp_chardev_present(PlQemuOrchestrator& orch, std::string_view label) {
    auto r = orch.execute("query-chardev", nullptr, std::chrono::milliseconds{5000});
    if (!r || !r->is_array()) return false;
    for (const auto& item : *r->as_array()) {
        if (const auto* lbl = item.find("label")) {
            if (auto s = lbl->as_string(); s && *s == label) return true;
        }
    }
    return false;
}

bool qmp_peripheral_present(PlQemuOrchestrator& orch, std::string_view dev_id) {
    QmpJson::Object args;
    args.emplace("path", QmpJson("/machine/peripheral"));
    QmpJson aj(std::move(args));
    auto r = orch.execute("qom-list", &aj, std::chrono::milliseconds{5000});
    if (!r || !r->is_array()) return false;
    for (const auto& item : *r->as_array()) {
        if (const auto* nm = item.find("name")) {
            if (auto s = nm->as_string(); s && *s == dev_id) return true;
        }
    }
    return false;
}

bool pci_array_has_qdev(const QmpJson& arr, std::string_view qdev_id) {
    if (!arr.is_array()) return false;
    for (const auto& dev : *arr.as_array()) {
        if (const auto* qd = dev.find("qdev_id")) {
            if (auto s = qd->as_string(); s && *s == qdev_id) return true;
        }
        if (const auto* br = dev.find("pci_bridge")) {
            if (const auto* sub = br->find("devices")) {
                if (pci_array_has_qdev(*sub, qdev_id)) return true;
            }
        }
    }
    return false;
}

bool qmp_pci_present(PlQemuOrchestrator& orch, std::string_view qdev_id) {
    auto r = orch.execute("query-pci", nullptr, std::chrono::milliseconds{5000});
    if (!r || !r->is_array()) return false;
    for (const auto& bus : *r->as_array()) {
        if (const auto* devs = bus.find("devices")) {
            if (pci_array_has_qdev(*devs, qdev_id)) return true;
        }
    }
    return false;
}

bool wait_device_deleted(PlQemuOrchestrator& orch, std::string_view dev_id, std::chrono::milliseconds timeout) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        auto ev = orch.wait_for_event("DEVICE_DELETED", std::max(rem, std::chrono::milliseconds{50}));
        if (!ev) return false;
        if (const auto* d = ev->data.find("device")) {
            if (auto s = d->as_string(); s && *s == dev_id) return true;
        }
    }
    return false;
}

#if !defined(_WIN32)
void run_unix_echo_responder(const std::string& sock_path, std::atomic<bool>& connected_flag, std::atomic<bool>& stop_flag, std::atomic<bool>& echoed_flag, uint32_t timeout_sec = 8) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{timeout_sec};
    int fd = -1;
    while (!stop_flag.load() && std::chrono::steady_clock::now() < deadline) {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            continue;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (sock_path.size() >= sizeof(addr.sun_path)) {
            ::close(fd);
            return;
        }
        std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1u);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            connected_flag.store(true);
            break;
        }
        ::close(fd);
        fd = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    if (fd < 0) return;

    std::string buf;
    while (!stop_flag.load() && std::chrono::steady_clock::now() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        timeval tv{0, 100000};
        int rc = ::select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (rc <= 0) continue;
        char tmp[256];
        ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        buf.append(tmp, static_cast<size_t>(n));
        if (buf.find("PL-QEMU-SER-PING") != std::string::npos) {
            const char reply[] = "PL-QEMU-SER-PONG\n";
            size_t sent = 0;
            while (sent + 1u < sizeof(reply)) {
                ssize_t w = ::write(fd, reply + sent, sizeof(reply) - 1u - sent);
                if (w <= 0) break;
                sent += static_cast<size_t>(w);
            }
            if (sent + 1u == sizeof(reply)) {
                echoed_flag.store(true);
            }
            break;
        }
    }
    ::close(fd);
}
#endif

std::expected<QgaExecResult, QmpError> qga_bash(PlQemuGuestAgent& qga, const std::string& script,
                                                std::chrono::milliseconds timeout = std::chrono::milliseconds{30000}) {
    std::vector<std::string> args = {"-lc", script};
    return qga.exec("/bin/bash", args, {}, {}, true, timeout);
}

int cmd_hotplug_test(int argc, char** argv) {
    QmpEndpoint ep;
    QmpEndpoint qga_ep;
    bool has_qga = false;
    std::string serial_sock_path = "/tmp/pl-hp-ser0.sock";
    std::string diag_dir;
    std::string planted_fault = "none";
    bool do_snapshot = true;
    bool do_reset = true;
    uint32_t timeout_scale = 1;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if ((a == "--qmp-unix" || a == "--qmp-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else if ((a == "--qga-unix" || a == "--qga-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], qga_ep)) return 2;
            has_qga = true;
        } else if (a == "--serial-sock" && i + 1 < argc) {
            serial_sock_path = argv[++i];
        } else if (a == "--serial-file" && i + 1 < argc) {
            serial_sock_path = argv[++i];
        } else if (a == "--diag-dir" && i + 1 < argc) {
            diag_dir = argv[++i];
        } else if (a == "--timeout-scale" && i + 1 < argc) {
            if (!parse_u32(argv[++i], timeout_scale) || timeout_scale < 1 || timeout_scale > 10) {
                std::cerr << "Invalid --timeout-scale (expected 1..10)\n";
                return 2;
            }
        } else if (a == "--planted-fault" && i + 1 < argc) {
            planted_fault = argv[++i];
            if (planted_fault != "none" && planted_fault != "serial" &&
                planted_fault != "usb" && planted_fault != "nic") {
                std::cerr << "Invalid --planted-fault value: " << planted_fault << "\n";
                return 2;
            }
        } else if (a == "--no-snapshot") {
            do_snapshot = false;
        } else if (a == "--no-reset") {
            do_reset = false;
        } else return 2;
    }

    const auto bash_timeout = std::chrono::milliseconds{30000u * timeout_scale};
    const auto del_timeout = std::chrono::milliseconds{10000u * timeout_scale};
    const auto nic_del_timeout = std::chrono::milliseconds{15000u * timeout_scale};
    const auto snap_timeout = std::chrono::milliseconds{std::min<uint32_t>(60000u * timeout_scale, 300000u)};
    const auto echo_timeout_sec = 8u * timeout_scale;
    const auto poll_30 = std::to_string(30u * timeout_scale);
    const auto poll_40 = std::to_string(40u * timeout_scale);
    const auto poll_60 = std::to_string(60u * timeout_scale);
    const auto py_deadline_sec = std::to_string(5u * timeout_scale);

    if (!has_qga) {
        std::cerr << "hotplug-test requires --qga-unix or --qga-tcp for guest-side verification\n";
        return 2;
    }

    PlQemuOrchestrator orch;
    auto g = orch.connect(ep, std::chrono::milliseconds{10000});
    if (!g) { std::cerr << "QMP connect failed: " << g.error().message << "\n"; return 1; }

    PlQemuGuestAgent qga;
    if (auto qc = qga.connect(qga_ep, std::chrono::milliseconds{10000}); !qc) {
        std::cerr << "QGA connect failed: " << qc.error().message << "\n";
        return 1;
    }
    if (auto qp = qga.ping(std::chrono::milliseconds{5000}); !qp) {
        std::cerr << "QGA ping failed: " << qp.error().message << "\n";
        return 1;
    }

    /* Every result defaults to false and is derived strictly from QMP query/event + QGA replies. */
    bool serial_qmp_added = false;
    bool serial_guest_present = false;
    bool serial_echo_ok = false;
    bool serial_deleted_event = false;
    bool serial_qmp_removed = false;
    bool serial_guest_gone = false;

    bool usb_qmp_added = false;
    bool usb_guest_present = false;
    bool usb_desc_ok = false;
    bool usb_deleted_event = false;
    bool usb_qmp_removed = false;
    bool usb_guest_gone = false;
    std::string usb_desc_detail;

    bool nic_qmp_added = false;
    bool nic_guest_present = false;
    bool nic_ping_ok = false;
    bool nic_deleted_event = false;
    bool nic_qmp_removed = false;
    bool nic_guest_gone = false;
    std::string nic_ping_detail;

    bool snapshot_ok = false;
    bool reset_ok = false;
    std::string save_msg;
    std::string load_msg;
    std::string errors;

    auto note_err = [&](const std::string& msg) {
        if (!errors.empty()) errors += "; ";
        errors += msg;
        std::cerr << "hotplug-test: " << msg << "\n";
    };

    /* 1. Serial port hot-plug/unplug + bidirectional echo via virtserialport */
    {
        (void)std::remove(serial_sock_path.c_str());
        bool attached = false;
        if (planted_fault != "serial") {
            QemuSerialSpec ser;
            ser.id = "hpser0";
            ser.chardev_id = "hpser0_chr";
            ser.bus_type = QemuSerialSpec::BusType::VirtioSerialPort;
            ser.bus = "plvser0.0";
            ser.virtio_port_name = "org.peripherallink.test.0";
            ser.backend = ChardevBackendKind::UnixSocket;
            ser.path = serial_sock_path;
            ser.server = true;
            ser.wait = false;
            if (auto r = orch.attach_serial_uart(ser); r) {
                attached = true;
            } else {
                note_err("attach_serial: " + r.error().message);
            }
        } else {
            note_err("planted_fault=serial: skipped attach_serial");
        }
        serial_qmp_added = qmp_chardev_present(orch, "hpser0_chr") && qmp_peripheral_present(orch, "hpser0");

#if !defined(_WIN32)
        std::atomic<bool> echo_connected{false};
        std::atomic<bool> stop_echo{false};
        std::atomic<bool> host_echoed{false};
        std::thread echo_thr;
        if (serial_qmp_added) {
            echo_thr = std::thread(run_unix_echo_responder, serial_sock_path, std::ref(echo_connected), std::ref(stop_echo), std::ref(host_echoed), echo_timeout_sec);
            auto c_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3u * timeout_scale};
            while (!echo_connected.load() && std::chrono::steady_clock::now() < c_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds{25});
            }
        }
        auto gr = qga_bash(qga,
            "set -e\n"
            "DEV=\"\"\n"
            "for i in $(seq 1 " + poll_40 + "); do\n"
            "  if [ -e /dev/virtio-ports/org.peripherallink.test.0 ]; then\n"
            "    DEV=/dev/virtio-ports/org.peripherallink.test.0\n"
            "    break\n"
            "  fi\n"
            "  for nf in /sys/class/virtio-ports/*/name; do\n"
            "    if [ -r \"$nf\" ] && [ \"$(cat \"$nf\")\" = \"org.peripherallink.test.0\" ]; then\n"
            "      DEV=\"/dev/$(basename \"$(dirname \"$nf\")\")\"\n"
            "      break\n"
            "    fi\n"
            "  done\n"
            "  [ -n \"$DEV\" ] && break\n"
            "  sleep 0.1\n"
            "done\n"
            "[ -n \"$DEV\" ] || { echo \"SERIAL_MISSING\"; exit 3; }\n"
            "echo \"SERIAL_PRESENT:$DEV\"\n"
            "python3 - \"$DEV\" <<'PY'\n"
            "import os, select, sys, time\n"
            "dev = sys.argv[1]\n"
            "fd = os.open(dev, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)\n"
            "try:\n"
            "    deadline = time.monotonic() + " + py_deadline_sec + ".0\n"
            "    while time.monotonic() < deadline:\n"
            "        try:\n"
            "            os.write(fd, b\"PL-QEMU-SER-PING\\n\")\n"
            "            break\n"
            "        except OSError:\n"
            "            time.sleep(0.1)\n"
            "    buf = b\"\"\n"
            "    while time.monotonic() < deadline and b\"PL-QEMU-SER-PONG\" not in buf:\n"
            "        r, _, _ = select.select([fd], [], [], 0.2)\n"
            "        if r:\n"
            "            try:\n"
            "                chunk = os.read(fd, 256)\n"
            "                if chunk:\n"
            "                    buf += chunk\n"
            "            except OSError:\n"
            "                time.sleep(0.05)\n"
            "    assert b\"PL-QEMU-SER-PONG\" in buf, f\"bad echo: {buf!r}\"\n"
            "    print(\"SERIAL_ECHO_OK\")\n"
            "finally:\n"
            "    os.close(fd)\n"
            "PY\n", bash_timeout);
        stop_echo.store(true);
        if (echo_thr.joinable()) echo_thr.join();
        if (gr && gr->exited) {
            if (gr->stdout_data.find("SERIAL_PRESENT:") != std::string::npos) serial_guest_present = true;
            if (gr->exit_code == 0 && gr->stdout_data.find("SERIAL_ECHO_OK") != std::string::npos && host_echoed.load()) {
                serial_echo_ok = true;
            } else if (planted_fault != "serial") {
                note_err("serial_guest_check: rc=" + std::to_string(gr->exit_code) + " out=" + gr->stdout_data + " err=" + gr->stderr_data);
            }
        } else {
            note_err("serial_qga_exec_failed");
        }
#else
        note_err("serial_unix_echo_unsupported_on_windows_host");
#endif
        if (attached) {
            if (auto r = orch.device_del("hpser0"); !r) note_err("detach_serial: " + r.error().message);
            serial_deleted_event = wait_device_deleted(orch, "hpser0", del_timeout);
            if (auto r = orch.chardev_remove("hpser0_chr"); !r) note_err("remove_serial_chardev: " + r.error().message);
            serial_qmp_removed = !qmp_chardev_present(orch, "hpser0_chr") && !qmp_peripheral_present(orch, "hpser0");
            auto gg = qga_bash(qga,
                "for i in $(seq 1 " + poll_30 + "); do\n"
                "  if [ ! -e /dev/virtio-ports/org.peripherallink.test.0 ] && ! grep -qx 'org.peripherallink.test.0' /sys/class/virtio-ports/*/name 2>/dev/null; then\n"
                "    echo \"SERIAL_GONE\"\n"
                "    exit 0\n"
                "  fi\n"
                "  sleep 0.1\n"
                "done\n"
                "echo \"SERIAL_STILL_PRESENT\"\n"
                "exit 1\n", bash_timeout);
            serial_guest_gone = gg && gg->exited && gg->exit_code == 0 &&
                                gg->stdout_data.find("SERIAL_GONE") != std::string::npos;
        }
        (void)std::remove(serial_sock_path.c_str());
    }

    /* 2. USB device hot-plug/unplug on xhci0.0 + binary device descriptor read in guest */
    {
        auto before = qga_bash(qga, "ls -1 /sys/bus/usb/devices 2>/dev/null | grep -Ev '(:|^usb)' | sort > /tmp/pl_usb_before.txt && echo OK", bash_timeout);
        (void)before;
        bool attached = false;
        if (planted_fault != "usb") {
            QmpJson::Object usb_props;
            usb_props.emplace("bus", QmpJson("xhci0.0"));
            if (auto r = orch.device_add("usb-mouse", "hpusb0", usb_props); r) {
                attached = true;
            } else {
                note_err("attach_usb: " + r.error().message);
            }
        } else {
            note_err("planted_fault=usb: skipped attach_usb");
        }
        usb_qmp_added = qmp_peripheral_present(orch, "hpusb0");

        auto gu = qga_bash(qga,
            "set -e\n"
            "NEW=\"\"\n"
            "for i in $(seq 1 " + poll_60 + "); do\n"
            "  ls -1 /sys/bus/usb/devices 2>/dev/null | grep -Ev '(:|^usb)' | sort > /tmp/pl_usb_after.txt\n"
            "  NEW=\"$(comm -13 /tmp/pl_usb_before.txt /tmp/pl_usb_after.txt | head -n1 || true)\"\n"
            "  if [ -n \"$NEW\" ] && [ -r \"/sys/bus/usb/devices/$NEW/descriptors\" ]; then\n"
            "    break\n"
            "  fi\n"
            "  sleep 0.1\n"
            "done\n"
            "[ -n \"$NEW\" ] || { echo \"USB_MISSING\"; exit 3; }\n"
            "echo \"$NEW\" > /tmp/pl_usb_new.txt\n"
            "echo \"USB_PRESENT:$NEW\"\n"
            "python3 - \"/sys/bus/usb/devices/$NEW/descriptors\" <<'PY'\n"
            "import sys\n"
            "data = open(sys.argv[1], \"rb\").read()\n"
            "assert len(data) >= 18, f\"short descriptor {len(data)}\"\n"
            "bLength, bDescType = data[0], data[1]\n"
            "bcdUSB = data[2] | (data[3] << 8)\n"
            "bDevClass = data[4]\n"
            "assert bLength == 18 and bDescType == 1, f\"bad dev desc hdr {bLength}/{bDescType}\"\n"
            "print(f\"USB_DESC_OK bytes={len(data)} bcdUSB=0x{bcdUSB:04x} bDeviceClass=0x{bDevClass:02x}\")\n"
            "PY\n", bash_timeout);
        if (gu && gu->exited) {
            if (gu->stdout_data.find("USB_PRESENT:") != std::string::npos) usb_guest_present = true;
            if (gu->exit_code == 0 && gu->stdout_data.find("USB_DESC_OK") != std::string::npos) {
                usb_desc_ok = true;
                usb_desc_detail = gu->stdout_data;
            } else if (planted_fault != "usb") {
                note_err("usb_guest_check: rc=" + std::to_string(gu->exit_code) + " out=" + gu->stdout_data + " err=" + gu->stderr_data);
            }
        } else {
            note_err("usb_qga_exec_failed");
        }
        if (attached) {
            if (auto r = orch.device_del("hpusb0"); !r) note_err("detach_usb: " + r.error().message);
            usb_deleted_event = wait_device_deleted(orch, "hpusb0", del_timeout);
            usb_qmp_removed = !qmp_peripheral_present(orch, "hpusb0");
            auto gg = qga_bash(qga,
                "NEW=\"$(cat /tmp/pl_usb_new.txt 2>/dev/null || true)\"\n"
                "[ -n \"$NEW\" ] || exit 1\n"
                "for i in $(seq 1 " + poll_40 + "); do\n"
                "  if [ ! -e \"/sys/bus/usb/devices/$NEW\" ]; then\n"
                "    echo \"USB_GONE\"\n"
                "    rm -f /tmp/pl_usb_before.txt /tmp/pl_usb_after.txt /tmp/pl_usb_new.txt\n"
                "    exit 0\n"
                "  fi\n"
                "  sleep 0.1\n"
                "done\n"
                "echo \"USB_STILL_PRESENT\"\n"
                "exit 1\n", bash_timeout);
            usb_guest_gone = gg && gg->exited && gg->exit_code == 0 &&
                             gg->stdout_data.find("USB_GONE") != std::string::npos;
        }
    }

    /* 3. Isolated NIC hot-plug/unplug (virtio-net-pci, restrict=on, LAA MAC) + ping across SLIRP gateway */
    {
        bool attached = false;
        if (planted_fault != "nic") {
            QemuNicSpec nic;
            nic.id = "hpnic0";
            nic.netdev_id = "hpnet0";
            nic.model = QemuNicSpec::Model::VirtioNetPci;
            nic.mac_address = "02:50:4c:51:00:99";
            nic.isolated_user_net = true;
            nic.subnet = "198.51.100.0/24";
            nic.dhcp_start = "198.51.100.15";
            if (auto r = orch.attach_isolated_nic(nic); r) {
                attached = true;
            } else {
                note_err("attach_nic: " + r.error().message);
            }
        } else {
            note_err("planted_fault=nic: skipped attach_nic");
        }
        nic_qmp_added = qmp_pci_present(orch, "hpnic0");

        auto gn = qga_bash(qga,
            "set -e\n"
            "IF=\"\"\n"
            "for i in $(seq 1 " + poll_60 + "); do\n"
            "  for af in /sys/class/net/*/address; do\n"
            "    if [ -r \"$af\" ] && [ \"$(cat \"$af\" | tr 'A-F' 'a-f')\" = \"02:50:4c:51:00:99\" ]; then\n"
            "      IF=\"$(basename \"$(dirname \"$af\")\")\"\n"
            "      break\n"
            "    fi\n"
            "  done\n"
            "  [ -n \"$IF\" ] && break\n"
            "  sleep 0.1\n"
            "done\n"
            "[ -n \"$IF\" ] || { echo \"NIC_MISSING\"; exit 3; }\n"
            "echo \"NIC_PRESENT:$IF\"\n"
            "ip addr flush dev \"$IF\"\n"
            "ip addr add 198.51.100.15/24 dev \"$IF\"\n"
            "ip link set \"$IF\" up\n"
            "sleep 0.5\n"
            "if ping -c 2 -W 2 -I \"$IF\" 198.51.100.2; then\n"
            "  echo \"NIC_PING_OK\"\n"
            "else\n"
            "  echo \"NIC_PING_FAIL\"\n"
            "  exit 4\n"
            "fi\n"
            "ip link set \"$IF\" down || true\n", bash_timeout);
        if (gn && gn->exited) {
            if (gn->stdout_data.find("NIC_PRESENT:") != std::string::npos) nic_guest_present = true;
            if (gn->exit_code == 0 && gn->stdout_data.find("NIC_PING_OK") != std::string::npos) {
                nic_ping_ok = true;
                nic_ping_detail = "198.51.100.15->198.51.100.2";
            } else if (planted_fault != "nic") {
                note_err("nic_guest_check: rc=" + std::to_string(gn->exit_code) + " out=" + gn->stdout_data + " err=" + gn->stderr_data);
            }
        } else {
            note_err("nic_qga_exec_failed");
        }
        if (attached) {
            if (auto r = orch.device_del("hpnic0"); !r) note_err("detach_nic: " + r.error().message);
            nic_deleted_event = wait_device_deleted(orch, "hpnic0", nic_del_timeout);
            if (auto r = orch.netdev_del("hpnet0"); !r) note_err("remove_nic_netdev: " + r.error().message);
            nic_qmp_removed = !qmp_pci_present(orch, "hpnic0");
            auto gg = qga_bash(qga,
                "for i in $(seq 1 " + poll_40 + "); do\n"
                "  if ! grep -iq '^02:50:4c:51:00:99$' /sys/class/net/*/address 2>/dev/null; then\n"
                "    echo \"NIC_GONE\"\n"
                "    exit 0\n"
                "  fi\n"
                "  sleep 0.1\n"
                "done\n"
                "echo \"NIC_STILL_PRESENT\"\n"
                "exit 1\n", bash_timeout);
            nic_guest_gone = gg && gg->exited && gg->exit_code == 0 &&
                             gg->stdout_data.find("NIC_GONE") != std::string::npos;
        }
    }

    const bool serial_hotplug = serial_qmp_added && serial_guest_present && serial_echo_ok &&
                                serial_deleted_event && serial_qmp_removed && serial_guest_gone;
    const bool usb_hotplug = usb_qmp_added && usb_guest_present && usb_desc_ok &&
                             usb_deleted_event && usb_qmp_removed && usb_guest_gone;
    const bool nic_hotplug = nic_qmp_added && nic_guest_present && nic_ping_ok &&
                             nic_deleted_event && nic_qmp_removed && nic_guest_gone;

    /* 4. Internal VM snapshot save & restore (savevm / loadvm) */
    if (do_snapshot && serial_hotplug && usb_hotplug && nic_hotplug) {
        auto sr = orch.save_snapshot("pl-ci-snap", snap_timeout);
        bool save_ok = sr.has_value() &&
                       sr->find("Error") == std::string::npos &&
                       sr->find("error") == std::string::npos;
        if (sr) save_msg = *sr;
        else note_err("save_snapshot: " + sr.error().message);

        bool load_ok = false;
        if (save_ok) {
            auto lr = orch.load_snapshot("pl-ci-snap", snap_timeout);
            load_ok = lr.has_value() &&
                      lr->find("Error") == std::string::npos &&
                      lr->find("error") == std::string::npos;
            if (lr) load_msg = *lr;
            else note_err("load_snapshot: " + lr.error().message);
        }
        snapshot_ok = save_ok && load_ok;
    }

    /* 5. System reset (must observe QMP RESET event) */
    if (do_reset && serial_hotplug && usb_hotplug && nic_hotplug && (!do_snapshot || snapshot_ok)) {
        if (auto rr = orch.system_reset(); rr) {
            auto ev = orch.wait_for_event("RESET", std::chrono::milliseconds{15000});
            reset_ok = ev.has_value();
            if (!ev) note_err("wait_reset_event: " + ev.error().message);
        } else {
            note_err("system_reset: " + rr.error().message);
        }
    }

    const bool ok = serial_hotplug && usb_hotplug && nic_hotplug &&
                    (!do_snapshot || snapshot_ok) && (!do_reset || reset_ok);

    if (!diag_dir.empty()) (void)orch.collect_diagnostics(diag_dir);

    QmpJson::Object out;
    out.emplace("ok", QmpJson(ok));
    out.emplace("planted_fault", QmpJson(planted_fault));
    out.emplace("timeout_scale", QmpJson(timeout_scale));
    out.emplace("qemu_version", QmpJson(
        std::to_string(g->major) + "." + std::to_string(g->minor) + "." + std::to_string(g->micro)));
    out.emplace("serial_hotplug", QmpJson(serial_hotplug));
    out.emplace("serial_qmp_added", QmpJson(serial_qmp_added));
    out.emplace("serial_guest_present", QmpJson(serial_guest_present));
    out.emplace("serial_echo_ok", QmpJson(serial_echo_ok));
    out.emplace("serial_deleted_event", QmpJson(serial_deleted_event));
    out.emplace("serial_qmp_removed", QmpJson(serial_qmp_removed));
    out.emplace("serial_guest_gone", QmpJson(serial_guest_gone));
    out.emplace("usb_hotplug", QmpJson(usb_hotplug));
    out.emplace("usb_qmp_added", QmpJson(usb_qmp_added));
    out.emplace("usb_guest_present", QmpJson(usb_guest_present));
    out.emplace("usb_desc_ok", QmpJson(usb_desc_ok));
    out.emplace("usb_deleted_event", QmpJson(usb_deleted_event));
    out.emplace("usb_qmp_removed", QmpJson(usb_qmp_removed));
    out.emplace("usb_guest_gone", QmpJson(usb_guest_gone));
    out.emplace("usb_desc_detail", QmpJson(usb_desc_detail));
    out.emplace("nic_hotplug", QmpJson(nic_hotplug));
    out.emplace("nic_qmp_added", QmpJson(nic_qmp_added));
    out.emplace("nic_guest_present", QmpJson(nic_guest_present));
    out.emplace("nic_ping_ok", QmpJson(nic_ping_ok));
    out.emplace("nic_deleted_event", QmpJson(nic_deleted_event));
    out.emplace("nic_qmp_removed", QmpJson(nic_qmp_removed));
    out.emplace("nic_guest_gone", QmpJson(nic_guest_gone));
    out.emplace("nic_ping_detail", QmpJson(nic_ping_detail));
    out.emplace("snapshot", QmpJson(snapshot_ok));
    out.emplace("reset", QmpJson(reset_ok));
    out.emplace("save_msg", QmpJson(save_msg));
    out.emplace("load_msg", QmpJson(load_msg));
    out.emplace("errors", QmpJson(errors));
    std::cout << serialize_qmp_json(QmpJson(std::move(out))) << "\n";
    return ok ? 0 : 1;
}

int cmd_quit(int argc, char** argv) {
    QmpEndpoint ep;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if ((a == "--qmp-unix" || a == "--qmp-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else return 2;
    }
    PlQemuOrchestrator orch;
    if (auto g = orch.connect(ep, std::chrono::milliseconds{5000}); !g) {
        std::cerr << g.error().message << "\n";
        return 1;
    }
    if (auto r = orch.quit(); !r) {
        std::cerr << r.error().message << "\n";
        return 1;
    }
    std::cout << "{\"ok\":true}\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { print_usage(); return 2; }
    std::string_view cmd = argv[1];
    if (cmd == "launch") return cmd_launch(argc, argv);
    if (cmd == "qmp-status") return cmd_qmp_status(argc, argv);
    if (cmd == "qga-wait") return cmd_qga_wait(argc, argv);
    if (cmd == "qga-exec") return cmd_qga_exec(argc, argv);
    if (cmd == "hotplug-test") return cmd_hotplug_test(argc, argv);
    if (cmd == "quit") return cmd_quit(argc, argv);
    print_usage();
    return 2;
}
