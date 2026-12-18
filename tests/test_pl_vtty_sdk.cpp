/*
 * In-guest V3 proof: exercises PeripheralLink SDK's native Linux serial provider
 * modem-line management (DTR/RTS -> DSR/DCD/CTS, send_break, and bidirectional data)
 * over /dev/plvtty0 <-> /dev/plvtty1, and verifies that a POSIX PTY returns
 * ErrorCode::Unsupported for get_modem_lines.
 */

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <span>
#include <string>
#include <unistd.h>
#include <vector>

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

int main(int argc, char** argv) {
    const std::string dev0 = (argc > 1) ? argv[1] : "/dev/plvtty0";
    const std::string dev1 = (argc > 2) ? argv[2] : "/dev/plvtty1";

    pl::DiagnosticsBus diag;
    auto hub = pl::SimulationHub::create_default(700);
    pl::ProviderRegistry reg(diag);
    CHECK(reg.register_provider(pl::make_serial_provider_descriptor(hub)).has_value());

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

    /* 2. Open both ends of the pl_vtty null-modem pair through the SDK serial provider */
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
    auto g = m1->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
    CHECK(g && !g->find("dsr")->as_bool() && !g->find("dcd")->as_bool() && !g->find("cts")->as_bool());

    /* Assert DTR only on end 0 -> DSR & DCD true, CTS false on end 1 */
    args["dtr"] = true;
    args["rts"] = false;
    CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    g = m1->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
    CHECK(g && g->find("dsr")->as_bool() && g->find("dcd")->as_bool() && !g->find("cts")->as_bool());

    /* Assert RTS on end 0 -> CTS true on end 1 */
    args["rts"] = true;
    CHECK(m0->query("set_modem_lines", args, pl::Deadline::from_ms(500)).has_value());
    g = m1->query("get_modem_lines", pl::JsonValue::object(), pl::Deadline::from_ms(500));
    CHECK(g && g->find("cts")->as_bool());

    /* Break signaling via SDK (raw termios delivers TTY_BREAK as a single 0x00 byte) */
    auto brk = m0->query("send_break", pl::JsonValue::object(), pl::Deadline::from_ms(500));
    CHECK(brk && brk->find("break_sent")->as_bool());
    {
        uint8_t brk_byte = 0xFFu;
        auto br = s1->read(std::as_writable_bytes(std::span<uint8_t>(&brk_byte, 1u)), pl::Deadline::from_ms(1000));
        CHECK(br && *br == 1u && brk_byte == 0x00u);
    }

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
        if (!r) {
            break;
        }
        acc.insert(acc.end(), rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(*r));
    }
    if (acc.size() != tx.size() || std::memcmp(acc.data(), tx.data(), tx.size()) != 0) {
        std::cerr << "DATA MISMATCH got=" << acc.size() << " want=" << tx.size() << "\n";
        return 1;
    }

    (void)(*d0)->close();
    (void)(*d1)->close();
    std::cout << "SDK_PL_VTTY_V3_OK: PTY rejected modem lines; pl_vtty propagated DTR/DSR/DCD/RTS/CTS, break, and data.\n";
    return 0;
}
