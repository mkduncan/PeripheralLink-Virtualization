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

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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

int cmd_hotplug_test(int argc, char** argv) {
    QmpEndpoint ep;
    std::string serial_out_path = "/tmp/pl-hp-ser0.log";
    std::string diag_dir;
    bool do_snapshot = true;
    bool do_reset = true;
    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if ((a == "--qmp-unix" || a == "--qmp-tcp") && i + 1 < argc) {
            if (!parse_qmp_or_qga_ep(a, argv[++i], ep)) return 2;
        } else if (a == "--serial-file" && i + 1 < argc) {
            serial_out_path = argv[++i];
        } else if (a == "--diag-dir" && i + 1 < argc) {
            diag_dir = argv[++i];
        } else if (a == "--no-snapshot") {
            do_snapshot = false;
        } else if (a == "--no-reset") {
            do_reset = false;
        } else return 2;
    }

    PlQemuOrchestrator orch;
    auto g = orch.connect(ep, std::chrono::milliseconds{10000});
    if (!g) { std::cerr << "QMP connect failed: " << g.error().message << "\n"; return 1; }

    auto fail = [&](std::string_view step, const QmpError& err) -> int {
        std::cerr << "hotplug-test failed at " << step << ": " << err.message;
        if (!err.qmp_class.empty()) std::cerr << " [" << err.qmp_class << "]";
        std::cerr << "\n";
        if (!diag_dir.empty()) (void)orch.collect_diagnostics(diag_dir);
        return 1;
    };

    /* 1. Serial port hot-plug/unplug (virtserialport on plvser0.0) */
    QemuSerialSpec ser;
    ser.id = "hpser0";
    ser.chardev_id = "hpser0_chr";
    ser.bus_type = QemuSerialSpec::BusType::VirtioSerialPort;
    ser.bus = "plvser0.0";
    ser.virtio_port_name = "org.peripherallink.test.0";
    ser.backend = ChardevBackendKind::File;
    ser.path = serial_out_path;
    if (auto r = orch.attach_serial_uart(ser); !r) return fail("attach_serial", r.error());
    if (auto r = orch.device_del("hpser0"); !r) return fail("detach_serial", r.error());
    (void)orch.wait_for_event("DEVICE_DELETED", std::chrono::milliseconds{10000});
    if (auto r = orch.chardev_remove("hpser0_chr"); !r) return fail("remove_serial_chardev", r.error());

    /* 2. USB device hot-plug/unplug on qemu-xhci (usb-mouse on xhci0.0) */
    QmpJson::Object usb_props;
    usb_props.emplace("bus", QmpJson("xhci0.0"));
    if (auto r = orch.device_add("usb-mouse", "hpusb0", usb_props); !r) return fail("attach_usb", r.error());
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    if (auto r = orch.device_del("hpusb0"); !r) return fail("detach_usb", r.error());
    (void)orch.wait_for_event("DEVICE_DELETED", std::chrono::milliseconds{10000});

    /* 3. Isolated NIC hot-plug/unplug (virtio-net-pci, restrict=on, LAA MAC) */
    QemuNicSpec nic;
    nic.id = "hpnic0";
    nic.netdev_id = "hpnet0";
    nic.model = QemuNicSpec::Model::VirtioNetPci;
    nic.mac_address = "02:50:4c:51:00:99";
    nic.isolated_user_net = true;
    nic.subnet = "198.51.100.0/24";
    nic.dhcp_start = "198.51.100.15";
    if (auto r = orch.attach_isolated_nic(nic); !r) return fail("attach_nic", r.error());
    std::this_thread::sleep_for(std::chrono::milliseconds{500});
    if (auto r = orch.device_del("hpnic0"); !r) return fail("detach_nic", r.error());
    if (auto ev = orch.wait_for_event("DEVICE_DELETED", std::chrono::milliseconds{15000}); !ev) {
        return fail("wait_nic_deleted", ev.error());
    }
    if (auto r = orch.netdev_del("hpnet0"); !r) return fail("remove_nic_netdev", r.error());

    /* 4. Internal VM snapshot save & restore (savevm / loadvm) */
    std::string save_msg;
    std::string load_msg;
    if (do_snapshot) {
        auto sr = orch.save_snapshot("pl-ci-snap", std::chrono::milliseconds{60000});
        if (!sr) return fail("save_snapshot", sr.error());
        save_msg = *sr;
        if (save_msg.find("Error") != std::string::npos || save_msg.find("error") != std::string::npos) {
            return fail("save_snapshot_hmp", QmpError{QmpErrorCode::QmpCommandError, 0, "HMPError", save_msg});
        }
        auto lr = orch.load_snapshot("pl-ci-snap", std::chrono::milliseconds{60000});
        if (!lr) return fail("load_snapshot", lr.error());
        load_msg = *lr;
        if (load_msg.find("Error") != std::string::npos || load_msg.find("error") != std::string::npos) {
            return fail("load_snapshot_hmp", QmpError{QmpErrorCode::QmpCommandError, 0, "HMPError", load_msg});
        }
    }

    /* 5. System reset */
    if (do_reset) {
        if (auto rr = orch.system_reset(); !rr) return fail("system_reset", rr.error());
        (void)orch.wait_for_event("RESET", std::chrono::milliseconds{10000});
    }

    if (!diag_dir.empty()) (void)orch.collect_diagnostics(diag_dir);

    QmpJson::Object out;
    out.emplace("ok", QmpJson(true));
    out.emplace("qemu_version", QmpJson(
        std::to_string(g->major) + "." + std::to_string(g->minor) + "." + std::to_string(g->micro)));
    out.emplace("serial_hotplug", QmpJson(true));
    out.emplace("usb_hotplug", QmpJson(true));
    out.emplace("nic_hotplug", QmpJson(true));
    out.emplace("snapshot", QmpJson(do_snapshot));
    out.emplace("reset", QmpJson(do_reset));
    out.emplace("save_msg", QmpJson(save_msg));
    out.emplace("load_msg", QmpJson(load_msg));
    std::cout << serialize_qmp_json(QmpJson(std::move(out))) << "\n";
    return 0;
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
