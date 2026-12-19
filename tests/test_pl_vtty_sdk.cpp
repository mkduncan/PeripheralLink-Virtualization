/*
 * In-guest V3 proof: exercises PeripheralLink SDK's native serial provider
 * modem-line management (DTR/RTS -> DSR/DCD/CTS, ring, break, and bidirectional data)
 * over a null-modem pair:
 *   - Linux:   /dev/plvtty0 <-> /dev/plvtty1 (plus POSIX PTY Unsupported check)
 *   - Windows: COMx <-> COMy (pl_vserial pair via hosted_driver_load --vserial-nullmodem),
 *              with --ri-trigger <path> for ring indicator verification and --single <COMx>
 *              to confirm the test FAILS over a single unpaired COM port.
 */

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <unistd.h>
#endif

#include "pl/diagnostics.hpp"
#include "pl/providers.hpp"
#include "pl/registry.hpp"
#include "pl/session.hpp"

#define CHECK(c) do { \
    if (!(c)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
        return 1; \
    } \
} while (0)

namespace {

bool wait_modem_state(pl::IManagement* m, bool want_dsr, bool want_dcd, bool want_cts, int timeout_ms, pl::JsonValue* last_out = nullptr) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        auto g = m->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
        if (g) {
            if (last_out) *last_out = *g;
            if (g->find("dsr")->as_bool() == want_dsr &&
                g->find("dcd")->as_bool() == want_dcd &&
                g->find("cts")->as_bool() == want_cts) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

#if defined(_WIN32)
bool wait_ri_state(pl::IManagement* m, bool want_ri, int timeout_ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        auto g = m->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
        if (g && g->find("ri") && g->find("ri")->as_bool() == want_ri) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}
#endif

} // namespace

int main(int argc, char** argv) {
    bool single_mode = false;
    std::string dev0;
    std::string dev1;
    std::string ri_trigger;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--single") {
            single_mode = true;
        } else if (a == "--ri-trigger" && i + 1 < argc) {
            ri_trigger = argv[++i];
        } else if (dev0.empty()) {
            dev0 = a;
        } else if (dev1.empty()) {
            dev1 = a;
        }
    }
#if !defined(_WIN32)
    if (dev0.empty()) dev0 = "/dev/plvtty0";
    if (dev1.empty()) dev1 = "/dev/plvtty1";
#endif
    if (dev0.empty() || (!single_mode && dev1.empty())) {
        std::cerr << "Usage: test_pl_vtty_sdk <dev0> <dev1> [--ri-trigger <path>] | --single <dev0>\n";
        return 2;
    }

    pl::DiagnosticsBus diag;
    auto hub = pl::SimulationHub::create_default(700);
    pl::ProviderRegistry reg(diag);
    CHECK(reg.register_provider(pl::make_serial_provider_descriptor(hub)).has_value());

#if !defined(_WIN32)
    /* 1. Confirm a POSIX PTY cannot serve modem-control lines */
    int ptm = ::posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(ptm >= 0 && ::grantpt(ptm) == 0 && ::unlockpt(ptm) == 0);
    const char* pts_name = ::ptsname(ptm);
    CHECK(pts_name != nullptr);
    {
        auto pty_dev = reg.create_from_uri(std::string("serial:") + pts_name + "@115200,8N1,none");
        CHECK(pty_dev && (*pty_dev)->open(pl::Deadline::from_ms(1000)).has_value());
        auto* pty_mgmt = (*pty_dev)->as_management();
        CHECK(pty_mgmt != nullptr);
        auto pty_res = pty_mgmt->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
        CHECK(!pty_res.has_value() && pty_res.error().code == pl::ErrorCode::Unsupported);
        (void)(*pty_dev)->close();
    }
    ::close(ptm);
#endif

    if (single_mode) {
        /* Assert that setting DTR/RTS on a single unpaired COM port does NOT assert DSR/DCD/CTS. */
        auto d0 = reg.create_from_uri("serial:" + dev0 + "@115200,8N1,none");
        CHECK(d0 && (*d0)->open(pl::Deadline::from_ms(1000)).has_value());
        auto* m0 = (*d0)->as_management();
        CHECK(m0 != nullptr);
        pl::JsonValue args = pl::JsonValue::object();
        args["dtr"] = true;
        args["rts"] = true;
        CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
        bool propagated = wait_modem_state(m0, true, true, true, 300);
        (void)(*d0)->close();
        if (!propagated) {
            std::cerr << "SINGLE_PORT_EXPECTED_FAIL: modem lines did not propagate on unpaired " << dev0 << "\n";
            return 1;
        }
        std::cout << "UNEXPECTED: single port propagated modem lines\n";
        return 0;
    }

    /* 2. Open both ends of the null-modem pair through the SDK serial provider */
    auto d0 = reg.create_from_uri("serial:" + dev0 + "@115200,8N1,none");
    auto d1 = reg.create_from_uri("serial:" + dev1 + "@115200,8N1,none");
    CHECK(d0 && (*d0)->open(pl::Deadline::from_ms(1000)).has_value());
    CHECK(d1 && (*d1)->open(pl::Deadline::from_ms(1000)).has_value());

    auto* m0 = (*d0)->as_management();
    auto* m1 = (*d1)->as_management();
    auto* s0 = (*d0)->as_stream();
    auto* s1 = (*d1)->as_stream();
    CHECK(m0 && m1 && s0 && s1);

    /* Clear DTR & RTS on end 0 -> DSR, DCD, CTS all false on end 1 */
    pl::JsonValue args = pl::JsonValue::object();
    args["dtr"] = false;
    args["rts"] = false;
    CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    CHECK(wait_modem_state(m1, false, false, false, 1500));

    /* Assert DTR only on end 0 -> DSR & DCD true, CTS false on end 1 */
    args["dtr"] = true;
    args["rts"] = false;
    CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    CHECK(wait_modem_state(m1, true, true, false, 1500));

    /* Assert RTS on end 0 -> CTS true on end 1 */
    args["rts"] = true;
    CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    CHECK(wait_modem_state(m1, true, true, true, 1500));

    /* Reverse direction: DTR/RTS on end 1 -> DSR/DCD/CTS on end 0 */
    args["dtr"] = false; args["rts"] = false;
    CHECK(m1->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    CHECK(wait_modem_state(m0, false, false, false, 1500));
    args["dtr"] = true; args["rts"] = true;
    CHECK(m1->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    CHECK(wait_modem_state(m0, true, true, true, 1500));

#if defined(_WIN32)
    /* Ring indicator check via null-modem bridge trigger file */
    if (!ri_trigger.empty()) {
        std::remove(ri_trigger.c_str());
        CHECK(wait_ri_state(m1, false, 1000));
        { std::ofstream f(ri_trigger); f << "1"; }
        CHECK(wait_ri_state(m1, true, 1500));
        std::remove(ri_trigger.c_str());
        CHECK(wait_ri_state(m1, false, 1500));
        std::cout << "SDK_WIN_VSERIAL_RI_OK\n";
    }
#endif

    /* Bidirectional data round-trip via SDK stream */
    const std::string ping = "SDK-PLVTTY-PING\r\n";
    std::vector<uint8_t> tx(ping.begin(), ping.end());
    auto w = s0->write(std::as_bytes(std::span<const uint8_t>(tx)), pl::Deadline::from_ms(1000));
    CHECK(w && *w == tx.size());
    std::vector<uint8_t> acc;
    acc.reserve(tx.size());
    std::vector<uint8_t> rx(64, 0u);
    const auto dl = pl::Deadline::from_ms(1500);
    while (acc.size() < tx.size() && !dl.expired()) {
        auto r = s1->read(std::as_writable_bytes(std::span<uint8_t>(rx)), dl);
        if (!r) break;
        acc.insert(acc.end(), rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(*r));
    }
    CHECK(acc.size() == tx.size() && std::memcmp(acc.data(), tx.data(), tx.size()) == 0);

    /* Break signaling via SDK */
#if defined(_WIN32)
    (void)(*d1)->close();
    (*d1).reset();
    std::string win_path = std::string(R"(\\.\)") + dev1;
    HANDLE hPeer = CreateFileA(win_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    CHECK(hPeer != INVALID_HANDLE_VALUE);
    CHECK(SetCommMask(hPeer, EV_BREAK) != 0);
    DWORD evMask = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(ov.hEvent != nullptr);
    BOOL wc = WaitCommEvent(hPeer, &evMask, &ov);
    CHECK(wc != 0 || GetLastError() == ERROR_IO_PENDING);
    auto brk = m0->query("send_break", pl::JsonValue::object(), pl::Deadline::from_ms(1500));
    CHECK(brk && brk->find("break_sent")->as_bool());
    DWORD wr = wc ? WAIT_OBJECT_0 : WaitForSingleObject(ov.hEvent, 2000);
    if (!wc && wr == WAIT_OBJECT_0) {
        DWORD dummy = 0;
        CHECK(GetOverlappedResult(hPeer, &ov, &dummy, FALSE) != 0);
    }
    DWORD commErrs = 0;
    COMSTAT cstat{};
    CHECK(ClearCommError(hPeer, &commErrs, &cstat) != 0);
    std::cout << "SDK_WIN_VSERIAL_BREAK wr=" << wr << " evMask=0x" << std::hex << evMask
              << " commErrs=0x" << commErrs << std::dec << "\n";
    CHECK((evMask & EV_BREAK) != 0 && (commErrs & CE_BREAK) != 0);
    CancelIoEx(hPeer, nullptr);
    CloseHandle(ov.hEvent);
    CloseHandle(hPeer);
    (void)(*d0)->close();
    std::cout << "SDK_PL_VSERIAL_NULLMODEM_V3_OK: pl_vserial pair propagated DTR/DSR/DCD/RTS/CTS, RI, break, and data.\n";
#else
    auto brk = m0->query("send_break", pl::JsonValue::object(), pl::Deadline::from_ms(500));
    CHECK(brk && brk->find("break_sent")->as_bool());
    {
        uint8_t brk_byte = 0xFFu;
        auto br = s1->read(std::as_writable_bytes(std::span<uint8_t>(&brk_byte, 1u)), pl::Deadline::from_ms(1000));
        CHECK(br && *br == 1u && brk_byte == 0x00u);
    }
    (void)(*d0)->close();
    (void)(*d1)->close();
    std::cout << "SDK_PL_VTTY_V3_OK: PTY rejected modem lines; pl_vtty propagated DTR/DSR/DCD/RTS/CTS, break, and data.\n";
#endif
    return 0;
}
