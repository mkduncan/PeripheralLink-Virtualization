/*
 * PeripheralLink-Virtualization — Full-System Emulation QEMU QMP Orchestrator (V4).
 *
 * Portable C++23 QEMU Machine Protocol (QMP) client, launch command-line builder,
 * dynamic controller hot-plug/snapshot manager, and diagnostic bundle collector.
 *
 * Zero external dependencies: uses standard C++23 plus OS sockets (Winsock2 on
 * Windows, POSIX sockets on Linux/Unix). Never bridges virtual NICs onto physical
 * host networks (enforces `-netdev user,restrict=on` and Locally Administered MACs).
 *
 * Scope: QEMU QMP control-plane orchestration, device attach/detach, snapshots, and host safety.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pl::virt::qemu {

enum class QmpErrorCode {
    Ok = 0,
    InvalidArgument,
    NotConnected,
    AlreadyConnected,
    SocketError,
    Timeout,
    Disconnected,
    ProtocolError,
    QmpCommandError,
    ProcessError,
    IoError
};

struct QmpError {
    QmpErrorCode code{QmpErrorCode::Ok};
    int os_error{0};
    std::string qmp_class;
    std::string message;
};

/*
 * Bounded RFC 8259 JSON DOM used strictly for QMP framing (zero external deps).
 */
struct QmpJson {
    using Array = std::vector<QmpJson>;
    using Object = std::map<std::string, QmpJson>;
    using Storage = std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object>;

    Storage value{nullptr};

    QmpJson() = default;
    QmpJson(std::nullptr_t) : value(nullptr) {}
    QmpJson(bool b) : value(b) {}
    QmpJson(int64_t i) : value(i) {}
    QmpJson(int i) : value(static_cast<int64_t>(i)) {}
    QmpJson(uint32_t u) : value(static_cast<int64_t>(u)) {}
    QmpJson(double d) : value(d) {}
    QmpJson(std::string s) : value(std::move(s)) {}
    QmpJson(const char* s) : value(std::string(s ? s : "")) {}
    QmpJson(Array a) : value(std::move(a)) {}
    QmpJson(Object o) : value(std::move(o)) {}

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(value); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(value); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<int64_t>(value); }
    [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(value); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(value); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(value); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(value); }

    [[nodiscard]] const QmpJson* find(std::string_view key) const noexcept {
        const auto* obj = std::get_if<Object>(&value);
        if (!obj) return nullptr;
        auto it = obj->find(std::string(key));
        return (it == obj->end()) ? nullptr : &it->second;
    }

    [[nodiscard]] std::optional<bool> as_bool() const noexcept {
        if (const auto* p = std::get_if<bool>(&value)) return *p;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<int64_t> as_int() const noexcept {
        if (const auto* p = std::get_if<int64_t>(&value)) return *p;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string_view> as_string() const noexcept {
        if (const auto* p = std::get_if<std::string>(&value)) return std::string_view(*p);
        return std::nullopt;
    }

    [[nodiscard]] const Array* as_array() const noexcept { return std::get_if<Array>(&value); }
    [[nodiscard]] const Object* as_object() const noexcept { return std::get_if<Object>(&value); }
};

[[nodiscard]] std::expected<QmpJson, QmpError> parse_qmp_json(std::string_view text);
[[nodiscard]] std::string serialize_qmp_json(const QmpJson& json);

/* Validation helpers (reject control chars, HMP injection, non-LAA MACs, etc.) */
[[nodiscard]] bool is_valid_qemu_id(std::string_view id) noexcept;
[[nodiscard]] bool is_valid_snapshot_tag(std::string_view tag) noexcept;
[[nodiscard]] bool is_valid_laa_unicast_mac(std::string_view mac) noexcept;

enum class QmpTransport {
    TcpLoopback,
    UnixDomain
};

struct QmpEndpoint {
    QmpTransport transport{QmpTransport::TcpLoopback};
    std::string host{"127.0.0.1"};
    uint16_t port{4444};
    std::string unix_path;
};

struct QmpGreeting {
    int major{0};
    int minor{0};
    int micro{0};
    std::string package;
    std::vector<std::string> capabilities;
};

struct QmpVmStatus {
    bool running{false};
    bool singlestep{false};
    std::string status;
};

struct QmpEvent {
    std::string name;
    int64_t timestamp_sec{0};
    int64_t timestamp_usec{0};
    QmpJson data;
    std::string raw_json;
};

enum class ChardevBackendKind {
    TcpSocket,
    UnixSocket,
    File
};

struct QemuSerialSpec {
    enum class BusType { IsaSerial, PciSerial, VirtioSerialPort };

    std::string id{"plser0"};
    std::string chardev_id{"plser0_chr"};
    BusType bus_type{BusType::IsaSerial};
    std::string bus;
    std::string virtio_port_name;
    ChardevBackendKind backend{ChardevBackendKind::TcpSocket};
    std::string host{"127.0.0.1"};
    uint16_t port{19201};
    std::string path;
    bool server{false};
    bool wait{false};
    uint32_t iobase{0};
    uint32_t irq{0};
};

struct QemuParallelSpec {
    enum class BusType { IsaParallel, PciParallel };

    std::string id{"plpar0"};
    std::string chardev_id{"plpar0_chr"};
    BusType bus_type{BusType::IsaParallel};
    ChardevBackendKind backend{ChardevBackendKind::TcpSocket};
    std::string host{"127.0.0.1"};
    uint16_t port{19202};
    std::string path;
    bool server{false};
    bool wait{false};
    uint32_t iobase{0};
    uint32_t irq{0};
};

struct QemuUsbRedirSpec {
    std::string id{"plusb0"};
    std::string chardev_id{"plusb0_chr"};
    std::string bus{"xhci0.0"};
    ChardevBackendKind backend{ChardevBackendKind::TcpSocket};
    std::string host{"127.0.0.1"};
    uint16_t port{19203};
    std::string path;
    bool server{false};
    bool wait{false};
    uint32_t usb_port{0};
};

struct QemuNicSpec {
    enum class Model { VirtioNetPci, E1000e };

    std::string id{"plnic0"};
    std::string netdev_id{"plnet0"};
    Model model{Model::VirtioNetPci};
    std::string mac_address{"02:50:4c:51:00:01"};
    /* Must remain true: PeripheralLink NEVER bridges virtual NICs onto physical networks. */
    bool isolated_user_net{true};
    /* Explicit opt-in for user-mode SLIRP outbound NAT (e.g. ephemeral CI package installs); never bridged. */
    bool allow_slirp_outbound{false};
    std::string bus;
    std::string subnet{"192.0.2.0/24"};
    std::string dhcp_start{"192.0.2.15"};
    uint16_t loopback_hostfwd_host_port{0};
    uint16_t loopback_hostfwd_guest_port{0};
};

enum class QemuAccelerator {
    Auto,
    Kvm,
    Whpx,
    Tcg
};

struct QgaExecResult {
    bool exited{false};
    int exit_code{-1};
    std::optional<int> signal;
    std::string stdout_data;
    std::string stderr_data;
    bool out_truncated{false};
    bool err_truncated{false};
};

struct QemuLaunchConfig {
    std::string qemu_binary{"qemu-system-x86_64"};
    std::string machine{"q35"};
    std::string cpu_model;
    QemuAccelerator accelerator{QemuAccelerator::Auto};
    uint32_t memory_mb{512};
    uint32_t smp_cpus{2};
    bool enable_kvm{false};
    bool snapshot_overlay{true};
    bool nodefaults{true};
    bool nographic{true};

    std::string disk_image_path;
    std::string cdrom_iso_path;
    std::string kernel_path;
    std::string initrd_path;
    std::string kernel_append;
    std::string run_dir;
    std::string console_log_path;

    QmpEndpoint qmp;

    bool enable_virtio_serial{false};
    bool enable_guest_agent{false};
    QmpEndpoint guest_agent;

    bool enable_xhci{true};
    std::string xhci_id{"xhci0"};

    std::vector<QemuSerialSpec> serial_devices;
    std::vector<QemuParallelSpec> parallel_devices;
    std::vector<QemuUsbRedirSpec> usb_redir_devices;
    std::vector<QemuNicSpec> nic_devices;
};

struct QemuDiagnosticBundle {
    std::string output_dir;
    std::string transcript_path;
    std::string summary_path;
    std::vector<std::string> copied_logs;
    size_t event_count{0};
    size_t transcript_lines{0};
    bool process_was_running{false};
    std::optional<int> process_exit_code;
};

[[nodiscard]] std::expected<void, QmpError> validate_launch_config(const QemuLaunchConfig& cfg);
[[nodiscard]] std::expected<std::vector<std::string>, QmpError> build_qemu_argv(const QemuLaunchConfig& cfg);
[[nodiscard]] std::string format_qemu_command_line(std::span<const std::string> argv);

class PlQemuOrchestrator {
public:
    using EventCallback = std::function<void(const QmpEvent&)>;

    static constexpr size_t kMaxQmpLineBytes = 256u * 1024u;
    static constexpr size_t kMaxTranscriptEntries = 4096u;
    static constexpr size_t kMaxBufferedEvents = 1024u;

    PlQemuOrchestrator();
    ~PlQemuOrchestrator();

    PlQemuOrchestrator(const PlQemuOrchestrator&) = delete;
    PlQemuOrchestrator& operator=(const PlQemuOrchestrator&) = delete;
    PlQemuOrchestrator(PlQemuOrchestrator&& other) noexcept;
    PlQemuOrchestrator& operator=(PlQemuOrchestrator&& other) noexcept;

    /* Optional child-process lifecycle management */
    [[nodiscard]] std::expected<void, QmpError> launch_process(const QemuLaunchConfig& cfg);
    [[nodiscard]] bool is_process_running() const noexcept;
    [[nodiscard]] std::optional<int> poll_process_exit_code() noexcept;
    void terminate_process(std::chrono::milliseconds grace = std::chrono::milliseconds{2000}) noexcept;

    /* QMP connection & handshake (reads {"QMP":...}, sends qmp_capabilities, verifies {"return":{}}) */
    [[nodiscard]] std::expected<QmpGreeting, QmpError> connect(
        const QmpEndpoint& endpoint,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});
    void disconnect() noexcept;
    [[nodiscard]] bool is_connected() const noexcept;
    [[nodiscard]] const std::optional<QmpGreeting>& greeting() const noexcept { return greeting_; }

    /* Low-level QMP command execution */
    [[nodiscard]] std::expected<QmpJson, QmpError> execute(
        std::string_view command,
        const QmpJson* arguments = nullptr,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    /* Core dynamic QMP operations */
    [[nodiscard]] std::expected<QmpVmStatus, QmpError> query_status(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<QmpJson, QmpError> chardev_add_socket(
        std::string_view id,
        std::string_view host,
        uint16_t port,
        bool server = false,
        bool wait = false,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<QmpJson, QmpError> chardev_add_unix(
        std::string_view id,
        std::string_view path,
        bool server = false,
        bool wait = false,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<QmpJson, QmpError> chardev_add_file(
        std::string_view id,
        std::string_view out_path,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> chardev_remove(
        std::string_view id,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> netdev_add_user_isolated(
        std::string_view id,
        std::string_view subnet = "192.0.2.0/24",
        std::string_view dhcp_start = "192.0.2.15",
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> netdev_del(
        std::string_view id,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> device_add(
        std::string_view driver,
        std::string_view id,
        const QmpJson::Object& extra_props = {},
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> device_del(
        std::string_view id,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    /* Typed peripheral-controller hot-plug helpers */
    [[nodiscard]] std::expected<void, QmpError> attach_serial_uart(
        const QemuSerialSpec& spec,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> attach_parallel_port(
        const QemuParallelSpec& spec,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> attach_usb_redir(
        const QemuUsbRedirSpec& spec,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> attach_isolated_nic(
        const QemuNicSpec& spec,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    /* Snapshots, reset, shutdown */
    [[nodiscard]] std::expected<std::string, QmpError> save_snapshot(
        std::string_view tag,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{30000});

    [[nodiscard]] std::expected<std::string, QmpError> load_snapshot(
        std::string_view tag,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{30000});

    [[nodiscard]] std::expected<void, QmpError> system_reset(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> quit(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    /* Detach child process ownership so destructor leaves QEMU running (used by pl_qemu_cli launch). */
    [[nodiscard]] int64_t detach_process() noexcept;

    /* Wait for an asynchronous QMP event (e.g. DEVICE_DELETED), checking buffered events first. */
    [[nodiscard]] std::expected<QmpEvent, QmpError> wait_for_event(
        std::string_view event_name,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{10000});

    /* Observability, crash/log collection, and idempotent teardown */
    [[nodiscard]] std::expected<QemuDiagnosticBundle, QmpError> collect_diagnostics(
        const std::string& output_dir) noexcept;

    void cleanup() noexcept;

    void set_event_callback(EventCallback cb) { event_callback_ = std::move(cb); }
    [[nodiscard]] const std::vector<QmpEvent>& events() const noexcept { return events_; }
    [[nodiscard]] const std::vector<std::string>& transcript() const noexcept { return transcript_; }
    [[nodiscard]] const std::vector<std::string>& attached_devices() const noexcept { return attached_devices_; }

private:
    [[nodiscard]] std::expected<void, QmpError> send_all(
        std::string_view payload,
        std::chrono::steady_clock::time_point deadline);

    [[nodiscard]] std::expected<std::string, QmpError> read_line(
        std::chrono::steady_clock::time_point deadline);

    [[nodiscard]] std::expected<QmpJson, QmpError> read_json_object_line(
        std::chrono::steady_clock::time_point deadline);

    void record_transcript(std::string_view direction, std::string_view line);
    void record_event(const QmpJson& obj, std::string_view raw_line);

    intptr_t socket_handle_{-1};
    mutable intptr_t process_handle_{0};
    mutable int64_t process_pid_{-1};
    mutable std::optional<int> last_exit_code_;
    std::string rx_buffer_;
    std::optional<QmpGreeting> greeting_;
    std::optional<QmpVmStatus> last_status_;
    std::vector<QmpEvent> events_;
    std::vector<std::string> transcript_;
    std::vector<std::string> attached_devices_;
    std::string stderr_log_path_;
    std::string console_log_path_;
    EventCallback event_callback_;
};

/*
 * Zero-dependency QEMU Guest Agent (QGA) client over Unix domain socket or loopback TCP.
 * Uses the same newline-delimited JSON framing as QMP, without QMP's initial greeting or
 * qmp_capabilities handshake.
 */
class PlQemuGuestAgent {
public:
    PlQemuGuestAgent();
    ~PlQemuGuestAgent();

    PlQemuGuestAgent(const PlQemuGuestAgent&) = delete;
    PlQemuGuestAgent& operator=(const PlQemuGuestAgent&) = delete;

    [[nodiscard]] std::expected<void, QmpError> connect(
        const QmpEndpoint& endpoint,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});
    void disconnect() noexcept;
    [[nodiscard]] bool is_connected() const noexcept;

    [[nodiscard]] std::expected<QmpJson, QmpError> execute(
        std::string_view command,
        const QmpJson* arguments = nullptr,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

    [[nodiscard]] std::expected<void, QmpError> ping(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{3000});

    [[nodiscard]] std::expected<QgaExecResult, QmpError> exec(
        std::string_view path,
        std::span<const std::string> args = {},
        std::span<const std::string> env = {},
        std::string_view input_data = {},
        bool capture_output = true,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{60000});

private:
    intptr_t socket_handle_{-1};
    std::string rx_buffer_;
};

[[nodiscard]] std::string base64_encode(std::string_view input);
[[nodiscard]] std::expected<std::string, QmpError> base64_decode(std::string_view input);

} // namespace pl::virt::qemu
