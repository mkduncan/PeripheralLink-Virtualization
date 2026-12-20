/*
 * PeripheralLink Virtualization Lab - Live Non-pl_vusb WinUSB Label Test.
 *
 * Links against the pinned PeripheralLink SDK and runs automatic live SetupAPI
 * WinUSB discovery (`include_virtual=false`) inside a disposable Windows CI VM:
 *   - Default mode: asserts `validate_winusb_discovery_labels()` passes and
 *     `other_native_checked >= 1`, printing `LIVE_NON_VUSB_CLEAN_OK`.
 *   - `--plant-v4` mode: mutates the first discovered live non-pl_vusb device
 *     to `FidelityLevel::V4`, asserts `validate_winusb_discovery_labels()`
 *     rejects it, prints `LIVE_NON_VUSB_PLANTED_V4_REJECTED`, and exits 1.
 */
#include "pl/diagnostics.hpp"
#include "pl/providers.hpp"
#include "pl/registry.hpp"
#include "winusb_label_check.hpp"

#include <cstring>
#include <iostream>
#include <sstream>
#include <vector>

int main(int argc, char** argv) {
    bool plant_v4 = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--plant-v4") == 0) {
            plant_v4 = true;
        }
    }

    pl::DiagnosticsBus diag;
    auto hub = pl::SimulationHub::create_default(4041);
    pl::ProviderRegistry reg(diag);
    if (!reg.register_provider(pl::make_usb_provider_descriptor(hub))) {
        std::cerr << "ERROR: failed to register USB provider\n";
        return 2;
    }

    pl::JsonValue filter = pl::JsonValue::object();
    filter["include_virtual"] = false;
    auto devs = reg.discover_kind("usb", filter);
    if (!devs) {
        std::cerr << "ERROR: live USB discovery failed: " << devs.error().message << "\n";
        return 2;
    }

    if (!plant_v4) {
        auto s = pl::winusb_check::validate_winusb_discovery_labels("live_non_vusb_clean", *devs);
        if (!s.ok || s.other_native_checked < 1) {
            std::cerr << "LIVE_NON_VUSB_CLEAN_FAIL ok=" << (s.ok ? "true" : "false")
                      << " other_native_checked=" << s.other_native_checked
                      << " pl_vusb_seen=" << s.pl_vusb_seen
                      << " failures=" << s.failures << "\n";
            return 1;
        }
        std::cout << "LIVE_NON_VUSB_CLEAN_OK other_native_checked=" << s.other_native_checked
                  << " pl_vusb_seen=" << s.pl_vusb_seen << "\n" << std::flush;
        return 0;
    }

    std::vector<pl::DeviceIdentity> mutated = *devs;
    bool planted_one = false;
    for (auto& d : mutated) {
        if (d.is_virtual) continue;
        const bool is_pl_vusb = (d.usb_vid == 0x1209u && d.usb_pid == 0x0004u &&
                                 pl::winusb_check::has_winusb_binding(d));
        if (!is_pl_vusb) {
            d.fidelity = pl::FidelityLevel::V4;
            planted_one = true;
            break;
        }
    }
    if (!planted_one) {
        std::cerr << "ERROR: no live non-pl_vusb WinUSB device found for --plant-v4\n";
        return 2;
    }

    std::ostringstream sink;
    auto bad = pl::winusb_check::validate_winusb_discovery_labels(
        "live_non_vusb_planted_v4", mutated, nullptr, sink);
    if (!bad.ok && bad.failures >= 1) {
        std::cerr << "LIVE_NON_VUSB_PLANTED_V4_REJECTED other_native_checked="
                  << bad.other_native_checked << " failures=" << bad.failures << "\n";
        return 1;
    }
    std::cerr << "ERROR: planted V4 on live non-pl_vusb device was NOT rejected\n";
    return 0;
}
