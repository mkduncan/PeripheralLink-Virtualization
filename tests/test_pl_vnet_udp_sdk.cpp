/*
 * In-guest & hosted V3 proof: exercises PeripheralLink SDK's native ethernet/UDP
 * provider across PeripheralLink-Virtualization's pl_vnet NetAdapterCx adapter
 * (paired with `hosted_driver_load.exe --vnet-bridge` on 192.0.2.2 <-> 192.0.2.1:19101).
 *
 * Verifies:
 *   1. Four distinct datagrams (ASCII, 0x00..0xFF, 512 B, 1024 B) round-trip byte-for-byte.
 *   2. Default peer filtering rejects send_to() to a non-peer address with ErrorCode::InvalidArg.
 *   3. Windows adapter statistics (GetIfEntry2) advance: OutUcastPkts >= 4, InUcastPkts >= 4,
 *      OutOctets > 0, InOctets > 0.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
int main() {
    std::cerr << "test_pl_vnet_udp_sdk is Windows-only\n";
    return 2;
}
#else
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <iphlpapi.h>
  #include <netioapi.h>

  #include "pl/diagnostics.hpp"
  #include "pl/providers.hpp"
  #include "pl/registry.hpp"
  #include "pl/simulator.hpp"

#define CHECK(c) do { \
    if (!(c)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #c "\n"; \
        return 1; \
    } \
} while (0)

int main(int argc, char** argv) {
    ULONG ifIndex = 0;
    std::string guestIp = "192.0.2.2";
    std::string peerIp = "192.0.2.1";
    int peerPort = 19101;

    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--ifindex" && i + 1 < argc) {
            ifIndex = static_cast<ULONG>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--guest-ip" && i + 1 < argc) {
            guestIp = argv[++i];
        } else if (arg == "--peer-ip" && i + 1 < argc) {
            peerIp = argv[++i];
        } else if (arg == "--peer-port" && i + 1 < argc) {
            peerPort = std::atoi(argv[++i]);
        } else {
            std::cerr << "Usage: test_pl_vnet_udp_sdk --ifindex <N> [--guest-ip 192.0.2.2] [--peer-ip 192.0.2.1] [--peer-port 19101]\n";
            return 2;
        }
    }
    if (ifIndex == 0 || peerPort < 1 || peerPort > 65535) {
        std::cerr << "Invalid --ifindex or --peer-port\n";
        return 2;
    }

    MIB_IF_ROW2 before{};
    before.InterfaceIndex = ifIndex;
    DWORD stBefore = GetIfEntry2(&before);
    if (stBefore != NO_ERROR) {
        std::cerr << "FAIL: GetIfEntry2(before) failed err=" << stBefore << " ifIndex=" << ifIndex << "\n";
        return 1;
    }

    pl::DiagnosticsBus diag(512);
    auto hub = pl::SimulationHub::create_default();
    pl::ProviderRegistry reg(diag);
    CHECK(reg.register_provider(pl::make_ethernet_provider_descriptor(hub)).has_value());

    const std::string expectedPeer = peerIp + ":" + std::to_string(peerPort);
    const std::string uri = "udp:" + expectedPeer + "?local_bind=" + guestIp;
    auto devRes = reg.create_from_uri(uri);
    if (!devRes) {
        std::cerr << "FAIL: create_from_uri(" << uri << ") error: " << devRes.error().message << "\n";
        return 1;
    }
    auto dev = std::move(*devRes);
    auto openRes = dev->open(pl::Deadline::from_ms(3000));
    if (!openRes) {
        std::cerr << "FAIL: open(" << uri << ") error: " << openRes.error().message << "\n";
        return 1;
    }
    auto* dg = dev->as_datagram();
    CHECK(dg != nullptr);

    std::vector<std::vector<uint8_t>> payloads;
    {
        const char* ascii = "PL-VNET-SDK-UDP-ASCII-01";
        const size_t n = std::strlen(ascii);
        payloads.emplace_back(reinterpret_cast<const uint8_t*>(ascii),
                              reinterpret_cast<const uint8_t*>(ascii) + n);
    }
    {
        std::vector<uint8_t> p(256u);
        for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<uint8_t>(i & 0xFFu);
        payloads.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p(512u);
        for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
        payloads.push_back(std::move(p));
    }
    {
        std::vector<uint8_t> p(1024u);
        for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<uint8_t>((i * 73u + 5u) & 0xFFu);
        payloads.push_back(std::move(p));
    }

    size_t totalBytes = 0;
    std::vector<std::byte> rxBuf(2048u);
    for (size_t i = 0; i < payloads.size(); ++i) {
        const auto& tx = payloads[i];
        std::span<const std::byte> txSpan(reinterpret_cast<const std::byte*>(tx.data()), tx.size());
        auto sr = dg->send_to(txSpan, "", pl::Deadline::from_ms(3000));
        if (!sr || *sr != tx.size()) {
            std::cerr << "FAIL: send_to packet " << i << " failed: "
                      << (sr ? std::string("short send") : sr.error().message) << "\n";
            (void)dev->close();
            return 1;
        }
        auto rr = dg->recv_from(rxBuf, pl::Deadline::from_ms(3000));
        if (!rr) {
            std::cerr << "FAIL: recv_from packet " << i << " failed: " << rr.error().message << "\n";
            (void)dev->close();
            return 1;
        }
        if (rr->first != tx.size()) {
            std::cerr << "FAIL: packet " << i << " length mismatch got=" << rr->first
                      << " expected=" << tx.size() << "\n";
            (void)dev->close();
            return 1;
        }
        if (std::memcmp(rxBuf.data(), tx.data(), tx.size()) != 0) {
            std::cerr << "FAIL: packet " << i << " byte mismatch\n";
            (void)dev->close();
            return 1;
        }
        if (rr->second != expectedPeer) {
            std::cerr << "FAIL: packet " << i << " peer mismatch got=" << rr->second
                      << " expected=" << expectedPeer << "\n";
            (void)dev->close();
            return 1;
        }
        totalBytes += tx.size();
    }

    /* Default peer filtering: non-peer send_to must fail with InvalidArg */
    {
        const auto& tx0 = payloads[0];
        std::span<const std::byte> txSpan(reinterpret_cast<const std::byte*>(tx0.data()), tx0.size());
        auto badSend = dg->send_to(txSpan, "192.0.2.99:19101", pl::Deadline::from_ms(1000));
        if (badSend || badSend.error().code != pl::ErrorCode::InvalidArg) {
            std::cerr << "FAIL: expected InvalidArg on non-peer send_to\n";
            (void)dev->close();
            return 1;
        }
    }

    (void)dev->close();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    MIB_IF_ROW2 after{};
    after.InterfaceIndex = ifIndex;
    DWORD stAfter = GetIfEntry2(&after);
    if (stAfter != NO_ERROR) {
        std::cerr << "FAIL: GetIfEntry2(after) failed err=" << stAfter << " ifIndex=" << ifIndex << "\n";
        return 1;
    }

    const uint64_t outPktsDelta = (after.OutUcastPkts >= before.OutUcastPkts)
        ? (after.OutUcastPkts - before.OutUcastPkts) : 0u;
    const uint64_t inPktsDelta = (after.InUcastPkts >= before.InUcastPkts)
        ? (after.InUcastPkts - before.InUcastPkts) : 0u;
    const uint64_t outOctetsDelta = (after.OutOctets >= before.OutOctets)
        ? (after.OutOctets - before.OutOctets) : 0u;
    const uint64_t inOctetsDelta = (after.InOctets >= before.InOctets)
        ? (after.InOctets - before.InOctets) : 0u;

    std::cout << "VNET_GETIFENTRY2_DELTAS out_pkts=" << outPktsDelta
              << " in_pkts=" << inPktsDelta
              << " out_octets=" << outOctetsDelta
              << " in_octets=" << inOctetsDelta << "\n";

    if (outPktsDelta < payloads.size() || inPktsDelta < payloads.size() ||
        outOctetsDelta == 0u || inOctetsDelta == 0u) {
        std::cerr << "FAIL: expected rising GetIfEntry2 counters (out_pkts>=" << payloads.size()
                  << ", in_pkts>=" << payloads.size() << ", octets>0)\n";
        return 1;
    }

    std::cout << "SDK_PL_VNET_UDP_V3_OK packets=" << payloads.size()
              << " bytes=" << totalBytes
              << " out_pkts_delta=" << outPktsDelta
              << " in_pkts_delta=" << inPktsDelta
              << " out_octets_delta=" << outOctetsDelta
              << " in_octets_delta=" << inOctetsDelta << "\n";
    return 0;
}
#endif
