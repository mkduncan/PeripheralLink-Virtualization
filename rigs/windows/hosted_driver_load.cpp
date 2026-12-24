#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <winioctl.h>
#pragma warning(push)
#pragma warning(disable: 4005) /* winioctl.h and ntddser.h both define SERIAL_LSRMST_* / SERIAL_IOC_* */
#include <ntddser.h>
#pragma warning(pop)
#include <hidsdi.h>
#include <hidpi.h>
#include <initguid.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"
#include "pl_vhid.h"
#include "pl_vusb.h"

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E02}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VSERIAL_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x02u);

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E03}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VUSB_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x03u);

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E05}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VHID_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x05u);

// {86E0D1E0-8089-11D0-9CE4-08003E301F73}
DEFINE_GUID(PL_GUID_DEVINTERFACE_COMPORT,
            0x86E0D1E0u, 0x8089u, 0x11D0u,
            0x9Cu, 0xE4u, 0x08u, 0x00u, 0x3Eu, 0x30u, 0x1Fu, 0x73u);

// {4D1E55B2-F16F-11CF-88CB-001111000030} GUID_DEVINTERFACE_HID
DEFINE_GUID(PL_GUID_DEVINTERFACE_HID,
            0x4D1E55B2u, 0xF16Fu, 0x11CFu,
            0x88u, 0xCBu, 0x00u, 0x11u, 0x11u, 0x00u, 0x00u, 0x30u);

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E24} — MS OS 2.0 WinUSB interface GUID for pl_vusb 0x1209:0x0004
DEFINE_GUID(GUID_PL_VUSB_WINUSB_IFACE,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x24u);

// {CAC88484-7515-4C03-82E6-71A87ABAC361} GUID_DEVINTERFACE_NET
DEFINE_GUID(PL_GUID_DEVINTERFACE_NET,
            0xCAC88484u, 0x7515u, 0x4C03u,
            0x82u, 0xE6u, 0x71u, 0xA8u, 0x7Au, 0xBAu, 0xC3u, 0x61u);

struct DriverSpec {
    const char*    name;
    const wchar_t* wname;
    const GUID*    classGuid;
    const wchar_t* hwId;
    const wchar_t* desc;
    const GUID*    ctlIfaceGuid;
    const wchar_t* ctlRefSuffix;
    const wchar_t* ctlSymlink;
    uint32_t       expectedFidelity;
};

static const DriverSpec kDriverSpecs[] = {
    {
        "pl_vserial",
        L"pl_vserial",
        &GUID_DEVCLASS_PORTS,
        L"ROOT\\PeripheralLink_VSerial",
        L"PeripheralLink Virtual Serial Port (UMDF 2)",
        &GUID_DEVINTERFACE_PL_VSERIAL_CTL,
        L"\\Control",
        nullptr,
        3u
    },
    {
        "pl_vhid",
        L"pl_vhid",
        &GUID_DEVCLASS_HIDCLASS,
        L"ROOT\\PeripheralLink_VHid",
        L"PeripheralLink Virtual HID Device (KMDF VHF)",
        &GUID_DEVINTERFACE_PL_VHID_CTL,
        nullptr,
        nullptr,
        3u
    },
    {
        "pl_vnet",
        L"pl_vnet",
        &GUID_DEVCLASS_NET,
        L"ROOT\\PeripheralLink_VNet",
        L"PeripheralLink Virtual Network Adapter (NetAdapterCx)",
        nullptr,
        nullptr,
        L"\\\\.\\PeripheralLinkNetCtl",
        3u
    },
    {
        "pl_vusb",
        L"pl_vusb",
        &GUID_DEVCLASS_USB,
        L"ROOT\\PeripheralLink_VUsbController",
        L"PeripheralLink Virtual USB Host Controller (KMDF UdeCx)",
        &GUID_DEVINTERFACE_PL_VUSB_CTL,
        nullptr,
        nullptr,
        4u
    }
};

static const wchar_t* g_traceFilePath = nullptr;
static ULONGLONG g_traceStartTick = 0u;
static const wchar_t* g_winUsbTestExe = nullptr;
static const wchar_t* g_winUsbJsonOut = nullptr;
static const wchar_t* g_winUsbRunId = nullptr;
static const wchar_t* g_winUsbLabCommit = nullptr;
static const wchar_t* g_winUsbSdkCommit = nullptr;
static const wchar_t* g_winUsbRig = nullptr;

static void trace_log(const std::string& msg) {
    if (!g_traceFilePath || !*g_traceFilePath) return;
    HANDLE hf = CreateFileW(
        g_traceFilePath,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    ULONGLONG elapsed = GetTickCount64() - g_traceStartTick;
    std::string line = "[+" + std::to_string(elapsed) + "ms] " + msg + "\r\n";
    DWORD bw = 0;
    WriteFile(hf, line.data(), static_cast<DWORD>(line.size()), &bw, nullptr);
    FlushFileBuffers(hf);
    CloseHandle(hf);
}

static std::string utf8_from_wide(const wchar_t* w) {
    if (!w || !*w) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) out += ' ';
        else out += static_cast<char>(c);
    }
    return out;
}

static bool iequals_w(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (towlower(*a) != towlower(*b)) return false;
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

static bool icontains_w(const std::wstring& hay, const wchar_t* needle) {
    if (!needle || !*needle) return true;
    size_t nlen = std::wcslen(needle);
    if (hay.size() < nlen) return false;
    for (size_t i = 0; i <= hay.size() - nlen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (towlower(hay[i + j]) != towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static bool ends_with_ci(const std::wstring& s, const wchar_t* suffix) {
    if (!suffix || !*suffix) return true;
    size_t slen = std::wcslen(suffix);
    if (s.size() < slen) return false;
    size_t off = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        if (towlower(s[off + i]) != towlower(suffix[i])) return false;
    }
    return true;
}

static const DriverSpec* find_spec(const wchar_t* name) {
    for (const auto& s : kDriverSpecs) {
        if (iequals_w(name, s.wname)) return &s;
    }
    return nullptr;
}

static bool find_existing_devnode(const wchar_t* hwId, HDEVINFO* outDevInfo, SP_DEVINFO_DATA* outDevData, std::wstring* outInstId) {
    HDEVINFO hInfo = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hInfo == INVALID_HANDLE_VALUE) return false;

    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(hInfo, idx, &did); ++idx) {
        wchar_t buf[512]{};
        DWORD regType = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(
                hInfo, &did, SPDRP_HARDWAREID, &regType,
                reinterpret_cast<BYTE*>(buf), static_cast<DWORD>(sizeof(buf) - sizeof(wchar_t)), nullptr)) {
            continue;
        }
        const wchar_t* p = buf;
        while (*p) {
            if (iequals_w(p, hwId)) {
                wchar_t instIdW[MAX_DEVICE_ID_LEN]{};
                CM_Get_Device_IDW(did.DevInst, instIdW, MAX_DEVICE_ID_LEN, 0);
                *outDevInfo = hInfo;
                *outDevData = did;
                if (outInstId) *outInstId = instIdW;
                return true;
            }
            p += std::wcslen(p) + 1;
        }
    }
    SetupDiDestroyDeviceInfoList(hInfo);
    return false;
}

static std::wstring find_interface_for_instance(const GUID& ifaceGuid, const wchar_t* instanceId) {
    if (!instanceId || !*instanceId) return {};
    ULONG listLen = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &listLen,
        const_cast<LPGUID>(&ifaceGuid),
        const_cast<DEVINSTID_W>(instanceId),
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || listLen <= 1) return {};

    std::vector<wchar_t> buf(listLen, L'\0');
    cr = CM_Get_Device_Interface_ListW(
        const_cast<LPGUID>(&ifaceGuid),
        const_cast<DEVINSTID_W>(instanceId),
        buf.data(),
        listLen,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || buf[0] == L'\0') return {};
    return std::wstring(buf.data());
}

static std::vector<std::wstring> find_all_present_interfaces_matching(const GUID& ifaceGuid, const wchar_t* filterSubstr) {
    std::vector<std::wstring> matches;
    ULONG listLen = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &listLen,
        const_cast<LPGUID>(&ifaceGuid),
        nullptr,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || listLen <= 1) return matches;

    std::vector<wchar_t> buf(listLen, L'\0');
    cr = CM_Get_Device_Interface_ListW(
        const_cast<LPGUID>(&ifaceGuid),
        nullptr,
        buf.data(),
        listLen,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) return matches;

    const wchar_t* p = buf.data();
    while (*p) {
        std::wstring entry(p);
        if (!filterSubstr || icontains_w(entry, filterSubstr)) {
            matches.push_back(entry);
        }
        p += entry.size() + 1;
    }
    return matches;
}

struct OvIoctlState {
    OVERLAPPED           ov{};
    std::vector<uint8_t> inCopy;
    std::vector<uint8_t> outCopy;
};

static bool send_ioctl_sync_ov(HANDLE h,
                               DWORD ioctlCode,
                               const void* inBuf,
                               DWORD inSize,
                               void* outBuf,
                               DWORD outSize,
                               DWORD* outBytes,
                               DWORD* outErr,
                               DWORD timeoutMs = 10000u) {
    *outBytes = 0;
    *outErr = 0;
    auto* st = new OvIoctlState();
    st->ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!st->ov.hEvent) {
        *outErr = GetLastError();
        delete st;
        return false;
    }
    if (inSize > 0u && inBuf) {
        const auto* p = static_cast<const uint8_t*>(inBuf);
        st->inCopy.assign(p, p + inSize);
    }
    st->outCopy.assign(outSize, 0u);
    void* inPtr = st->inCopy.empty() ? nullptr : st->inCopy.data();
    void* outPtr = st->outCopy.empty() ? nullptr : st->outCopy.data();

    DWORD localBytes = 0;
    BOOL ok = DeviceIoControl(
        h, ioctlCode, inPtr, inSize, outPtr, outSize, &localBytes, &st->ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            *outErr = err;
            CloseHandle(st->ov.hEvent);
            delete st;
            return false;
        }
        DWORD w = WaitForSingleObject(st->ov.hEvent, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            CancelIoEx(h, &st->ov);
            DWORD cw = WaitForSingleObject(st->ov.hEvent, 2000u);
            if (cw == WAIT_OBJECT_0) {
                DWORD tmpBytes = 0;
                if (GetOverlappedResult(h, &st->ov, &tmpBytes, FALSE)) {
                    if (tmpBytes > 0u && outBuf && tmpBytes <= outSize) {
                        std::memcpy(outBuf, st->outCopy.data(), tmpBytes);
                    }
                    *outBytes = tmpBytes;
                    *outErr = 0;
                    CloseHandle(st->ov.hEvent);
                    delete st;
                    return true;
                }
                DWORD ge = GetLastError();
                CloseHandle(st->ov.hEvent);
                delete st;
                *outErr = (w == WAIT_TIMEOUT) ? ERROR_TIMEOUT : ge;
            } else {
                /* Leave heap OVERLAPPED state alive so kernel never touches freed memory */
                *outErr = ERROR_IO_INCOMPLETE;
            }
            return false;
        }
        if (!GetOverlappedResult(h, &st->ov, &localBytes, FALSE)) {
            *outErr = GetLastError();
            CloseHandle(st->ov.hEvent);
            delete st;
            return false;
        }
    } else if (localBytes == 0u) {
        (void)GetOverlappedResult(h, &st->ov, &localBytes, FALSE);
    }
    if (localBytes > 0u && outBuf && localBytes <= outSize) {
        std::memcpy(outBuf, st->outCopy.data(), localBytes);
    }
    *outBytes = localBytes;
    CloseHandle(st->ov.hEvent);
    delete st;
    return true;
}

struct SyncWriteState {
    HANDLE               hFile{INVALID_HANDLE_VALUE};
    std::vector<uint8_t> buf;
    DWORD                written{0};
    DWORD                err{0};
    BOOL                 ok{FALSE};
};

static DWORD WINAPI sync_write_thread_proc(LPVOID param) {
    auto* st = static_cast<SyncWriteState*>(param);
    st->ok = WriteFile(st->hFile, st->buf.data(), static_cast<DWORD>(st->buf.size()), &st->written, nullptr);
    st->err = st->ok ? ERROR_SUCCESS : GetLastError();
    return 0u;
}

static bool sync_write_with_timeout(HANDLE hFile,
                                    const uint8_t* data,
                                    DWORD size,
                                    DWORD* outWritten,
                                    DWORD* outErr,
                                    DWORD timeoutMs = 5000u) {
    *outWritten = 0;
    *outErr = 0;
    auto* st = new SyncWriteState();
    st->hFile = hFile;
    if (size > 0u && data) {
        st->buf.assign(data, data + size);
    }
    HANDLE hThr = CreateThread(nullptr, 0u, sync_write_thread_proc, st, 0u, nullptr);
    if (!hThr) {
        *outErr = GetLastError();
        delete st;
        return false;
    }
    DWORD w = WaitForSingleObject(hThr, timeoutMs);
    if (w != WAIT_OBJECT_0) {
        CancelSynchronousIo(hThr);
        DWORD cw = WaitForSingleObject(hThr, 2000u);
        CloseHandle(hThr);
        if (cw == WAIT_OBJECT_0) {
            delete st;
            *outErr = ERROR_TIMEOUT;
        } else {
            *outErr = ERROR_IO_INCOMPLETE;
        }
        return false;
    }
    BOOL ok = st->ok;
    *outWritten = st->written;
    *outErr = st->err;
    CloseHandle(hThr);
    delete st;
    return ok != FALSE;
}

struct PendPollState {
    OVERLAPPED ov{};
    uint8_t    inBuf[PL_CONTRACT_HEADER_SIZE]{};
    uint8_t    outBuf[256]{};
};

static PendPollState* pend_poll_start(HANDLE targetH, uint64_t sess, uint64_t rId) {
    auto* st = new PendPollState();
    st->ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!st->ov.hEvent) {
        delete st;
        return nullptr;
    }
    size_t rfLen = 0;
    PlContractHeader hReq{};
    pl_contract_header_init(&hReq, PL_FAMILY_CONTROL, PL_OP_QUERY_CAPS, rId, sess, 1u);
    pl_contract_encode_frame(&hReq, nullptr, 0u, st->inBuf, sizeof(st->inBuf), &rfLen);
    DWORD br = 0;
    BOOL ok = DeviceIoControl(
        targetH, IOCTL_PL_POLL_EVENT, st->inBuf, static_cast<DWORD>(rfLen),
        st->outBuf, sizeof(st->outBuf), &br, &st->ov);
    if (ok || GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(st->ov.hEvent);
        delete st;
        return nullptr;
    }
    return st;
}

static bool pend_poll_wait_and_free(HANDLE targetH,
                                    PendPollState* st,
                                    DWORD timeoutMs,
                                    BOOL* outGok,
                                    DWORD* outBr,
                                    DWORD* outErr,
                                    std::vector<uint8_t>* outCopy = nullptr) {
    *outGok = FALSE;
    *outBr = 0;
    *outErr = 0;
    if (outCopy) outCopy->clear();
    DWORD w = WaitForSingleObject(st->ov.hEvent, timeoutMs);
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(targetH, &st->ov);
        DWORD cw = WaitForSingleObject(st->ov.hEvent, 2000u);
        if (cw == WAIT_OBJECT_0) {
            DWORD dummyBr = 0;
            GetOverlappedResult(targetH, &st->ov, &dummyBr, FALSE);
            CloseHandle(st->ov.hEvent);
            delete st;
            *outErr = ERROR_TIMEOUT;
        } else {
            *outErr = ERROR_IO_INCOMPLETE;
        }
        return false;
    }
    *outGok = GetOverlappedResult(targetH, &st->ov, outBr, FALSE);
    *outErr = *outGok ? ERROR_SUCCESS : GetLastError();
    if (*outGok && outCopy && *outBr > 0u && *outBr <= sizeof(st->outBuf)) {
        outCopy->assign(st->outBuf, st->outBuf + *outBr);
    }
    CloseHandle(st->ov.hEvent);
    delete st;
    return true;
}

static bool send_contract_frame_ex(HANDLE h,
                                   bool overlappedHandle,
                                   uint64_t sessionId,
                                   uint16_t familyId,
                                   uint16_t opCode,
                                   uint64_t reqId,
                                   const uint8_t* payload,
                                   size_t payloadLen,
                                   PlContractHeader* outRespHdr,
                                   std::vector<uint8_t>* outPayload,
                                   DWORD* outErr) {
    *outErr = 0;
    if (outPayload) outPayload->clear();

    uint8_t reqBuf[512]{};
    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, familyId, opCode, reqId, sessionId, 1u);
    size_t reqWritten = 0;
    if (pl_contract_encode_frame(&hdr, payload, payloadLen, reqBuf, sizeof(reqBuf), &reqWritten) != PL_CSTATUS_OK) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }

    uint8_t respBuf[512]{};
    DWORD bytesReturned = 0;
    BOOL ioOk = FALSE;
    if (overlappedHandle) {
        ioOk = send_ioctl_sync_ov(
            h, IOCTL_PL_TRANSACT, reqBuf, static_cast<DWORD>(reqWritten),
            respBuf, sizeof(respBuf), &bytesReturned, outErr) ? TRUE : FALSE;
        if (!ioOk) {
            return false;
        }
    } else {
        ioOk = DeviceIoControl(
            h,
            IOCTL_PL_TRANSACT,
            reqBuf,
            static_cast<DWORD>(reqWritten),
            respBuf,
            sizeof(respBuf),
            &bytesReturned,
            nullptr);
        if (!ioOk) {
            *outErr = GetLastError();
            return false;
        }
    }
    if (bytesReturned < PL_CONTRACT_HEADER_SIZE) {
        *outErr = ERROR_INVALID_DATA;
        return false;
    }

    const uint8_t* respPayload = nullptr;
    size_t respPayloadLen = 0;
    PlContractStatus vst = pl_contract_validate_frame(
        respBuf, bytesReturned, outRespHdr, &respPayload, &respPayloadLen);
    if (vst != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(vst);
        return false;
    }
    if (outRespHdr->status != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(outRespHdr->status);
        return false;
    }
    if (outPayload && respPayloadLen > 0u) {
        outPayload->assign(respPayload, respPayload + respPayloadLen);
    }
    return true;
}

static std::wstring find_hid_interface_for_ids(uint16_t vid, uint16_t pid, int timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    do {
        auto ifaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, nullptr);
        for (const auto& path : ifaces) {
            HANDLE hq = CreateFileW(
                path.c_str(),
                0,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (hq != INVALID_HANDLE_VALUE) {
                HIDD_ATTRIBUTES attrs{};
                attrs.Size = sizeof(attrs);
                BOOL ok = HidD_GetAttributes(hq, &attrs);
                CloseHandle(hq);
                if (ok && attrs.VendorID == vid && attrs.ProductID == pid) {
                    return path;
                }
            }
        }
        Sleep(150);
    } while (GetTickCount64() < deadline);
    return {};
}

static bool has_any_synthetic_hid_interface() {
    auto ifaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, nullptr);
    for (const auto& path : ifaces) {
        HANDLE hq = CreateFileW(
            path.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hq != INVALID_HANDLE_VALUE) {
            HIDD_ATTRIBUTES attrs{};
            attrs.Size = sizeof(attrs);
            BOOL ok = HidD_GetAttributes(hq, &attrs);
            CloseHandle(hq);
            if (ok && attrs.VendorID == PL_VHID_VID_SYNTHETIC) {
                return true;
            }
        }
    }
    return false;
}

static bool restart_devnode_if_needed(const wchar_t* hwId, int timeoutMs) {
    trace_log("restart_devnode_enter");
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    bool toggledDisable = false;
    int attempt = 0;
    while (GetTickCount64() < deadline) {
        HDEVINFO hInfo = INVALID_HANDLE_VALUE;
        SP_DEVINFO_DATA did{};
        std::wstring inst;
        if (find_existing_devnode(hwId, &hInfo, &did, &inst)) {
            ULONG dnStatus = 0, dnProblem = 0;
            CONFIGRET cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
            if (cr == CR_SUCCESS && (dnStatus & 0x0Au) == 0x0Au && dnProblem == 0u) {
                trace_log("restart_devnode_started_attempt=" + std::to_string(attempt));
                SetupDiDestroyDeviceInfoList(hInfo);
                return true;
            }
            if (!toggledDisable && (dnProblem != 0u || (attempt >= 6 && (dnStatus & 0x08u) == 0u))) {
                trace_log("restart_devnode_disable_attempt=" + std::to_string(attempt) + " prob=" + std::to_string(dnProblem) + " st=" + std::to_string(dnStatus));
                SP_PROPCHANGE_PARAMS pcp{};
                pcp.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
                pcp.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
                pcp.StateChange = DICS_DISABLE;
                pcp.Scope = DICS_FLAG_GLOBAL;
                if (SetupDiSetClassInstallParamsW(hInfo, &did, &pcp.ClassInstallHeader, sizeof(pcp))) {
                    SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, hInfo, &did);
                }
                Sleep(250);
                trace_log("restart_devnode_enable");
                pcp.StateChange = DICS_ENABLE;
                if (SetupDiSetClassInstallParamsW(hInfo, &did, &pcp.ClassInstallHeader, sizeof(pcp))) {
                    SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, hInfo, &did);
                }
                toggledDisable = true;
            }
            SetupDiDestroyDeviceInfoList(hInfo);
        }
        attempt++;
        Sleep(250);
    }
    trace_log("restart_devnode_timeout");
    return false;
}

static bool run_vhid_complete_suite(const DriverSpec& spec,
                                    const std::wstring& instIdW,
                                    HANDLE* ioHandle,
                                    std::wstring* ctlPath,
                                    std::wstring* classIfacePath,
                                    std::string* outDetail) {
    HANDLE hCtl = *ioHandle;
    uint64_t nextReq = 10u;
    std::string trail;
    auto mark = [&](const std::string& step) {
        if (!trail.empty()) trail += ">";
        trail += step;
        trace_log("vhid:" + step);
    };
    auto fail_with = [&](const std::string& reason) -> bool {
        trace_log("vhid:FAIL:" + reason);
        *outDetail = reason + ";trail=" + trail;
        return false;
    };

    /* 1. PING round-trip */
    mark("ping");
    {
        const uint8_t pingMsg[] = "pl-vhid-v3";
        DWORD pingErr = 0;
        PlContractHeader pingResp{};
        std::vector<uint8_t> pingPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++,
                pingMsg, sizeof(pingMsg) - 1u, &pingResp, &pingPay, &pingErr) ||
            pingPay.size() != sizeof(pingMsg) - 1u ||
            std::memcmp(pingPay.data(), pingMsg, sizeof(pingMsg) - 1u) != 0) {
            return fail_with("vhid_ping_failed_err=" + std::to_string(pingErr));
        }
    }

    /* 2. Round-trip Input, Output, and Feature reports through hidclass.sys for all 3 personalities */
    struct PersonalitySpec {
        uint8_t     id;
        uint16_t    pid;
        uint8_t     reportId;
        USHORT      inBytes;
        USHORT      outBytes;
        USHORT      featBytes;
        const char* label;
    };
    const PersonalitySpec personalities[3] = {
        { static_cast<uint8_t>(PL_VHID_PERSONALITY_VENDOR_8B),  PL_VHID_PID_VENDOR_8B,  1u, 9u,  9u,  9u,  "vendor8b" },
        { static_cast<uint8_t>(PL_VHID_PERSONALITY_VENDOR_32B), PL_VHID_PID_VENDOR_32B, 2u, 33u, 33u, 33u, "vendor32b" },
        { static_cast<uint8_t>(PL_VHID_PERSONALITY_GAMEPAD),    PL_VHID_PID_GAMEPAD,    3u, 9u,  5u,  5u,  "gamepad" }
    };

    for (const auto& ps : personalities) {
        mark(std::string(ps.label) + ":set");
        DWORD opErr = 0;
        PlContractHeader pResp{};
        std::vector<uint8_t> pPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_PERSONALITY, nextReq++,
                &ps.id, 1u, &pResp, &pPay, &opErr) ||
            pPay.size() != 6u || pl_le16_read(pPay.data() + 3u) != ps.pid) {
            return fail_with(std::string("set_personality_failed_") + ps.label + "_err=" + std::to_string(opErr));
        }

        std::vector<uint8_t> descPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
                nullptr, 0u, &pResp, &descPay, &opErr) || descPay.size() < 6u) {
            return fail_with(std::string("get_desc_failed_") + ps.label);
        }

        mark(std::string(ps.label) + ":find");
        std::wstring hidPath = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, ps.pid, 10000);
        if (hidPath.empty()) {
            return fail_with(std::string("hid_interface_missing_") + ps.label);
        }
        if (classIfacePath->empty()) {
            *classIfacePath = hidPath;
        }

        HANDLE hHidAsync = CreateFileW(
            hidPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        HANDLE hHidSync = CreateFileW(
            hidPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hHidAsync == INVALID_HANDLE_VALUE || hHidSync == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            if (hHidAsync != INVALID_HANDLE_VALUE) CloseHandle(hHidAsync);
            if (hHidSync != INVALID_HANDLE_VALUE) CloseHandle(hHidSync);
            return fail_with(std::string("open_hidclass_failed_") + ps.label + "_err=" + std::to_string(e));
        }

        PHIDP_PREPARSED_DATA ppd = nullptr;
        HIDP_CAPS caps{};
        bool capsOk = HidD_GetPreparsedData(hHidSync, &ppd) &&
                      (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS);
        if (ppd) HidD_FreePreparsedData(ppd);
        if (!capsOk ||
            caps.InputReportByteLength != ps.inBytes ||
            caps.OutputReportByteLength != ps.outBytes ||
            caps.FeatureReportByteLength != ps.featBytes) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(
                std::string("hid_caps_mismatch_") + ps.label +
                "_got=" + std::to_string(caps.InputReportByteLength) + "/" +
                std::to_string(caps.OutputReportByteLength) + "/" +
                std::to_string(caps.FeatureReportByteLength));
        }
        HidD_FlushQueue(hHidSync);

        /* 2a. Input report round-trip: OVERLAPPED ReadFile + PL_VHID_OP_SUBMIT_INPUT + HidD_GetInputReport */
        mark(std::string(ps.label) + ":in");
        std::vector<uint8_t> inExpected(ps.inBytes, 0u);
        inExpected[0] = ps.reportId;
        for (size_t i = 1; i < inExpected.size(); ++i) {
            inExpected[i] = static_cast<uint8_t>(0xA0u + ps.id * 16u + i);
        }
        std::vector<uint8_t> inGot(ps.inBytes, 0u);
        OVERLAPPED ovIn{};
        ovIn.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD inBytesRead = 0;
        BOOL rfOk = ReadFile(hHidAsync, inGot.data(), static_cast<DWORD>(inGot.size()), &inBytesRead, &ovIn);
        DWORD rfErr = rfOk ? ERROR_SUCCESS : GetLastError();
        if (!rfOk && rfErr != ERROR_IO_PENDING) {
            CloseHandle(ovIn.hEvent);
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hid_readfile_start_failed_") + ps.label + "_err=" + std::to_string(rfErr));
        }
        Sleep(40);
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SUBMIT_INPUT, nextReq++,
                inExpected.data(), inExpected.size(), &pResp, nullptr, &opErr)) {
            CancelIoEx(hHidAsync, &ovIn);
            WaitForSingleObject(ovIn.hEvent, 1000);
            CloseHandle(ovIn.hEvent);
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("submit_input_failed_") + ps.label + "_err=" + std::to_string(opErr));
        }
        DWORD waitIn = WaitForSingleObject(ovIn.hEvent, 5000);
        BOOL resIn = (waitIn == WAIT_OBJECT_0) && GetOverlappedResult(hHidAsync, &ovIn, &inBytesRead, FALSE);
        CloseHandle(ovIn.hEvent);
        if (!resIn || inBytesRead != ps.inBytes || inGot != inExpected) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hid_input_roundtrip_mismatch_") + ps.label);
        }

        std::vector<uint8_t> getInBuf(ps.inBytes, 0u);
        getInBuf[0] = ps.reportId;
        trace_log(std::string(ps.label) + ":hidd_get_in_enter");
        BOOL getInOk = HidD_GetInputReport(hHidSync, getInBuf.data(), static_cast<ULONG>(getInBuf.size()));
        DWORD getInErr = getInOk ? ERROR_SUCCESS : GetLastError();
        trace_log(std::string(ps.label) + ":hidd_get_in_exit ok=" + std::to_string(getInOk ? 1 : 0) + " err=" + std::to_string(getInErr));
        if (!getInOk || getInBuf != inExpected) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hidd_get_input_failed_") + ps.label + "_err=" + std::to_string(getInErr));
        }

        /* 2b. Output report round-trip: OVERLAPPED IOCTL_PL_POLL_EVENT + OVERLAPPED WriteFile + synchronous WriteFile + READ_OUTPUT */
        mark(std::string(ps.label) + ":out1");
        uint64_t pollReqId = nextReq++;
        auto* pollSt = pend_poll_start(hCtl, 1u, pollReqId);
        if (!pollSt) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("poll_start_output_failed_") + ps.label);
        }
        Sleep(40);

        std::vector<uint8_t> outExpected1(ps.outBytes, 0u);
        outExpected1[0] = ps.reportId;
        for (size_t i = 1; i < outExpected1.size(); ++i) {
            outExpected1[i] = static_cast<uint8_t>(0x30u + ps.id * 11u + i);
        }
        OVERLAPPED ovOut{};
        ovOut.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD outWritten = 0;
        BOOL wfOk = WriteFile(hHidAsync, outExpected1.data(), static_cast<DWORD>(outExpected1.size()), &outWritten, &ovOut);
        if (!wfOk && GetLastError() == ERROR_IO_PENDING) {
            wfOk = (WaitForSingleObject(ovOut.hEvent, 5000) == WAIT_OBJECT_0) &&
                   GetOverlappedResult(hHidAsync, &ovOut, &outWritten, FALSE);
        }
        CloseHandle(ovOut.hEvent);
        if (!wfOk || outWritten != ps.outBytes) {
            BOOL dummyGok = FALSE;
            DWORD dummyBr = 0, dummyErr = 0;
            CancelIoEx(hCtl, &pollSt->ov);
            pend_poll_wait_and_free(hCtl, pollSt, 1000u, &dummyGok, &dummyBr, &dummyErr);
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hid_writefile_failed_") + ps.label);
        }

        BOOL resPollOut = FALSE;
        DWORD pollBytes = 0, pollWaitErr = 0;
        std::vector<uint8_t> pollOutCopy;
        bool waitedPollOk = pend_poll_wait_and_free(
            hCtl, pollSt, 5000u, &resPollOut, &pollBytes, &pollWaitErr, &pollOutCopy);
        PlContractHeader evHdr{};
        const uint8_t* evPay = nullptr;
        size_t evPayLen = 0;
        if (!waitedPollOk || !resPollOut ||
            pl_contract_validate_frame(pollOutCopy.data(), pollOutCopy.size(), &evHdr, &evPay, &evPayLen) != PL_CSTATUS_OK ||
            (evHdr.flags & PL_CFLAG_EVENT) == 0u ||
            evHdr.family_id != PL_VHID_FAMILY_ID ||
            evHdr.op_code != PL_VHID_OP_WRITE_OUTPUT ||
            evPayLen != outExpected1.size() ||
            std::memcmp(evPay, outExpected1.data(), outExpected1.size()) != 0) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("poll_output_event_mismatch_") + ps.label + "_werr=" + std::to_string(pollWaitErr));
        }

        std::vector<uint8_t> readOutPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_OUTPUT, nextReq++,
                nullptr, 0u, &pResp, &readOutPay, &opErr) ||
            readOutPay != outExpected1) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("read_output_mismatch_1_") + ps.label);
        }

        mark(std::string(ps.label) + ":out2_sync");
        std::vector<uint8_t> outExpected2(ps.outBytes, 0u);
        outExpected2[0] = ps.reportId;
        for (size_t i = 1; i < outExpected2.size(); ++i) {
            outExpected2[i] = static_cast<uint8_t>(0x55u ^ static_cast<uint8_t>(i + ps.id));
        }
        DWORD outWritten2 = 0, wf2Err = 0;
        BOOL wf2Ok = sync_write_with_timeout(
            hHidSync, outExpected2.data(), static_cast<DWORD>(outExpected2.size()), &outWritten2, &wf2Err, 5000u);
        if (!wf2Ok || outWritten2 != ps.outBytes) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hid_sync_writefile_failed_") + ps.label + "_err=" + std::to_string(wf2Err));
        }
        /* Pop event generated by synchronous WriteFile */
        uint8_t pollOutFrame[256]{};
        DWORD ev2Bytes = 0, ev2Err = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0u, pollOutFrame, sizeof(pollOutFrame), &ev2Bytes, &ev2Err) ||
            pl_contract_validate_frame(pollOutFrame, ev2Bytes, &evHdr, &evPay, &evPayLen) != PL_CSTATUS_OK ||
            (evHdr.flags & PL_CFLAG_EVENT) == 0u ||
            evHdr.family_id != PL_VHID_FAMILY_ID ||
            evHdr.op_code != PL_VHID_OP_WRITE_OUTPUT ||
            evPayLen != outExpected2.size() ||
            std::memcmp(evPay, outExpected2.data(), outExpected2.size()) != 0) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("poll_sync_output_event_failed_") + ps.label + "_err=" + std::to_string(ev2Err));
        }
        readOutPay.clear();
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_OUTPUT, nextReq++,
                nullptr, 0u, &pResp, &readOutPay, &opErr) ||
            readOutPay != outExpected2) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("read_output_mismatch_2_") + ps.label);
        }

        /* 2c. Feature report round-trip (both directions) */
        mark(std::string(ps.label) + ":feat");
        std::vector<uint8_t> featExpected1(ps.featBytes, 0u);
        featExpected1[0] = ps.reportId;
        for (size_t i = 1; i < featExpected1.size(); ++i) {
            featExpected1[i] = static_cast<uint8_t>(0x70u + ps.id * 9u + i);
        }
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_FEATURE, nextReq++,
                featExpected1.data(), featExpected1.size(), &pResp, nullptr, &opErr)) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("ctl_set_feature_failed_") + ps.label);
        }
        std::vector<uint8_t> featGot(ps.featBytes, 0u);
        featGot[0] = ps.reportId;
        trace_log(std::string(ps.label) + ":hidd_get_feat_enter");
        BOOL getFeatOk = HidD_GetFeature(hHidSync, featGot.data(), static_cast<ULONG>(featGot.size()));
        DWORD getFeatErr = getFeatOk ? ERROR_SUCCESS : GetLastError();
        trace_log(std::string(ps.label) + ":hidd_get_feat_exit ok=" + std::to_string(getFeatOk ? 1 : 0) + " err=" + std::to_string(getFeatErr));
        if (!getFeatOk || featGot != featExpected1) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hidd_get_feature_mismatch_") + ps.label);
        }

        std::vector<uint8_t> featExpected2(ps.featBytes, 0u);
        featExpected2[0] = ps.reportId;
        for (size_t i = 1; i < featExpected2.size(); ++i) {
            featExpected2[i] = static_cast<uint8_t>(0x91u ^ static_cast<uint8_t>(i * 3u));
        }
        trace_log(std::string(ps.label) + ":hidd_set_feat_enter");
        BOOL setFeatOk = HidD_SetFeature(hHidSync, featExpected2.data(), static_cast<ULONG>(featExpected2.size()));
        DWORD setFeatErr = setFeatOk ? ERROR_SUCCESS : GetLastError();
        trace_log(std::string(ps.label) + ":hidd_set_feat_exit ok=" + std::to_string(setFeatOk ? 1 : 0) + " err=" + std::to_string(setFeatErr));
        if (!setFeatOk) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("hidd_set_feature_failed_") + ps.label);
        }
        DWORD featEvBytes = 0, featEvErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0u, pollOutFrame, sizeof(pollOutFrame), &featEvBytes, &featEvErr) ||
            pl_contract_validate_frame(pollOutFrame, featEvBytes, &evHdr, &evPay, &evPayLen) != PL_CSTATUS_OK ||
            evHdr.op_code != PL_VHID_OP_SET_FEATURE ||
            evPayLen != featExpected2.size() ||
            std::memcmp(evPay, featExpected2.data(), featExpected2.size()) != 0) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("poll_set_feature_mismatch_") + ps.label);
        }
        std::vector<uint8_t> featGetPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_FEATURE, nextReq++,
                &ps.reportId, 1u, &pResp, &featGetPay, &opErr) ||
            featGetPay != featExpected2) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            return fail_with(std::string("ctl_get_feature_mismatch_") + ps.label);
        }

        mark(std::string(ps.label) + ":close");
        trace_log(std::string(ps.label) + ":close_async_enter");
        CloseHandle(hHidAsync);
        trace_log(std::string(ps.label) + ":close_async_exit");
        trace_log(std::string(ps.label) + ":close_sync_enter");
        CloseHandle(hHidSync);
        trace_log(std::string(ps.label) + ":close_sync_exit");
    }

    /* Restore default personality 1 (0x1209:0x0006) */
    mark("restore_p1");
    {
        uint8_t defId = static_cast<uint8_t>(PL_VHID_PERSONALITY_VENDOR_8B);
        PlContractHeader pResp{};
        DWORD opErr = 0;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_PERSONALITY, nextReq++,
                &defId, 1u, &pResp, nullptr, &opErr)) {
            return fail_with("restore_p1_failed_err=" + std::to_string(opErr));
        }
        std::wstring defHid = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, PL_VHID_PID_VENDOR_8B, 5000);
        if (!defHid.empty()) {
            *classIfacePath = defHid;
        }
    }

    /* 3. Fault injection one-shot check */
    mark("fault");
    {
        PlFaultInjectPayload fi{1u, 1000000u, 0u, 0u, 1u, 1u};
        uint8_t fiRaw[PL_FAULT_INJECT_SIZE]{};
        pl_fault_inject_encode(&fi, fiRaw, sizeof(fiRaw));
        PlContractHeader pResp{};
        DWORD opErr = 0;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, nextReq++,
                fiRaw, sizeof(fiRaw), &pResp, nullptr, &opErr)) {
            return fail_with("fault_inject_set_failed");
        }
        std::vector<uint8_t> dummy;
        bool injOk = !send_contract_frame_ex(
            hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
            nullptr, 0u, &pResp, &dummy, &opErr) && (pResp.status == PL_CSTATUS_IO_ERROR);
        if (!injOk || !send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
                nullptr, 0u, &pResp, &dummy, &opErr)) {
            return fail_with("fault_inject_verify_failed");
        }
    }

    /* 4. Cancellation tests: CancelIoEx, IOCTL_PL_CANCEL_ALL, PL_OP_CANCEL, and EvtFileCleanup */
    /* 4a. CancelIoEx */
    mark("4a_cancelioex");
    {
        auto* pSt = pend_poll_start(hCtl, 1u, 5001u);
        if (!pSt) {
            return fail_with("cancelioex_pend_failed");
        }
        Sleep(50);
        CancelIoEx(hCtl, &pSt->ov);
        DWORD br = 0, gerr = 0;
        BOOL gok = FALSE;
        bool waited = pend_poll_wait_and_free(hCtl, pSt, 5000u, &gok, &br, &gerr);
        if (!waited || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("cancelioex_unexpected_status=" + std::to_string(gerr));
        }
    }

    /* 4b. IOCTL_PL_CANCEL_ALL */
    mark("4b_cancelall");
    {
        auto* pSt = pend_poll_start(hCtl, 1u, 5002u);
        if (!pSt) {
            return fail_with("cancel_all_pend_failed");
        }
        Sleep(50);
        uint8_t caIn[PL_CONTRACT_HEADER_SIZE]{}, caOut[256]{};
        size_t caInLen = 0;
        PlContractHeader caHdr{};
        pl_contract_header_init(&caHdr, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, 1u, 1u);
        pl_contract_encode_frame(&caHdr, nullptr, 0u, caIn, sizeof(caIn), &caInLen);
        DWORD caOutBytes = 0, caErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_CANCEL_ALL, caIn, static_cast<DWORD>(caInLen), caOut, sizeof(caOut), &caOutBytes, &caErr)) {
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &dg, &dbr, &de);
            return fail_with("cancel_all_ioctl_failed_err=" + std::to_string(caErr));
        }
        PlContractHeader caResp{};
        const uint8_t* caPay = nullptr;
        size_t caPayLen = 0;
        if (pl_contract_validate_frame(caOut, caOutBytes, &caResp, &caPay, &caPayLen) != PL_CSTATUS_OK ||
            caPayLen != 4u || pl_le32_read(caPay) < 1u) {
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &dg, &dbr, &de);
            return fail_with("cancel_all_count_mismatch");
        }
        DWORD br = 0, gerr = 0;
        BOOL gok = FALSE;
        bool waited = pend_poll_wait_and_free(hCtl, pSt, 5000u, &gok, &br, &gerr);
        if (!waited || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("cancel_all_poll_unexpected_status=" + std::to_string(gerr));
        }
    }

    /* 4c. PL_OP_CANCEL targeted request_id */
    mark("4c_plopcancel");
    {
        auto* pSt = pend_poll_start(hCtl, 1u, 5003u);
        if (!pSt) {
            return fail_with("pl_op_cancel_pend_failed");
        }
        Sleep(50);
        PlCancelPayload cp{5003u};
        uint8_t cpRaw[PL_CANCEL_PAYLOAD_SIZE]{};
        pl_cancel_encode(&cp, cpRaw, sizeof(cpRaw));
        PlContractHeader cResp{};
        DWORD cErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, cpRaw, sizeof(cpRaw), &cResp, nullptr, &cErr)) {
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &dg, &dbr, &de);
            return fail_with("pl_op_cancel_failed_err=" + std::to_string(cErr));
        }
        DWORD br = 0, gerr = 0;
        BOOL gok = FALSE;
        bool waited = pend_poll_wait_and_free(hCtl, pSt, 5000u, &gok, &br, &gerr);
        if (!waited || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("pl_op_cancel_poll_unexpected=" + std::to_string(gerr));
        }
    }

    /* 4d. EvtFileCleanup session purge on secondary handle close */
    mark("4d_cleanup");
    {
        HANDLE hCtl2 = CreateFileW(
            ctlPath->c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hCtl2 == INVALID_HANDLE_VALUE) {
            return fail_with("open_ctl2_failed_err=" + std::to_string(GetLastError()));
        }
        auto* pSt2 = pend_poll_start(hCtl2, 2u, 5004u);
        if (pSt2) {
            Sleep(50);
        }
        trace_log("4d_close_ctl2_enter");
        CloseHandle(hCtl2);
        trace_log("4d_close_ctl2_exit");
        if (pSt2) {
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            pend_poll_wait_and_free(hCtl2, pSt2, 3000u, &dg, &dbr, &de);
        }

        PlContractHeader pingResp{};
        DWORD pErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++, nullptr, 0u, &pingResp, nullptr, &pErr)) {
            return fail_with("post_cleanup_ping_failed_err=" + std::to_string(pErr));
        }
    }

    /* 5. Real PnP surprise removal via PL_OP_DEVICE_REMOVE (PL_DEVICE_REMOVE_FLAG_SURPRISE) + clean recovery */
    mark("5_surprise");
    {
        auto* pStRem = pend_poll_start(hCtl, 1u, 5005u);
        if (!pStRem) {
            return fail_with("surprise_poll_pend_failed");
        }
        Sleep(50);

        PlDeviceRemoveReq remReq{1u, PL_DEVICE_REMOVE_FLAG_SURPRISE, 0u};
        uint8_t remRaw[PL_DEVICE_REMOVE_SIZE]{};
        pl_device_remove_encode(&remReq, remRaw, sizeof(remRaw));
        PlContractHeader remResp{};
        DWORD remErr = 0;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, nextReq++,
                remRaw, sizeof(remRaw), &remResp, nullptr, &remErr)) {
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            CancelIoEx(hCtl, &pStRem->ov);
            pend_poll_wait_and_free(hCtl, pStRem, 1000u, &dg, &dbr, &de);
            return fail_with("device_remove_ioctl_failed_err=" + std::to_string(remErr));
        }
        BOOL remPollGok = FALSE;
        DWORD remPollBr = 0, remPollErr = 0;
        bool waitedRem = pend_poll_wait_and_free(
            hCtl, pStRem, 5000u, &remPollGok, &remPollBr, &remPollErr);
        if (!waitedRem) {
            CloseHandle(hCtl);
            *ioHandle = INVALID_HANDLE_VALUE;
            return fail_with("surprise_poll_did_not_complete_err=" + std::to_string(remPollErr));
        }

        /*
         * While hCtl remains open, PnP processes IRP_MN_SURPRISE_REMOVAL (EvtDeviceSurpriseRemoval),
         * tearing down the VHF HID interface while holding IRP_MN_REMOVE_DEVICE until handle close.
         */
        mark("5_stale");
        {
            uint8_t staleIn[PL_CONTRACT_HEADER_SIZE]{}, staleOut[256]{};
            size_t staleInLen = 0;
            PlContractHeader staleHdr{};
            pl_contract_header_init(&staleHdr, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++, 1u, 1u);
            staleHdr.device_generation = 1u; /* stale pre-removal generation */
            pl_contract_encode_frame(&staleHdr, nullptr, 0u, staleIn, sizeof(staleIn), &staleInLen);
            DWORD stBytes = 0, stErr = 0;
            bool staleOk = send_ioctl_sync_ov(
                hCtl, IOCTL_PL_TRANSACT, staleIn, static_cast<DWORD>(staleInLen),
                staleOut, sizeof(staleOut), &stBytes, &stErr);
            if (staleOk) {
                PlContractHeader stResp{};
                if (pl_contract_validate_frame(staleOut, stBytes, &stResp, nullptr, nullptr) == PL_CSTATUS_OK &&
                    stResp.status == PL_CSTATUS_OK) {
                    CloseHandle(hCtl);
                    *ioHandle = INVALID_HANDLE_VALUE;
                    return fail_with("stale_gen_unexpectedly_succeeded_after_surprise_remove");
                }
            }
        }

        mark("5_hid_gone");
        bool hidGone = false;
        for (int attempt = 0; attempt < 34; ++attempt) {
            if (!has_any_synthetic_hid_interface()) {
                hidGone = true;
                break;
            }
            Sleep(150);
        }
        trace_log("5_close_ctl_enter");
        CloseHandle(hCtl);
        trace_log("5_close_ctl_exit");
        *ioHandle = INVALID_HANDLE_VALUE;
        if (!hidGone) {
            return fail_with("hid_interface_still_present_after_surprise_removal");
        }
        Sleep(300);

        mark("5_restart");
        if (!restart_devnode_if_needed(spec.hwId, 15000)) {
            return fail_with("post_surprise_restart_failed");
        }

        mark("5_hid2");
        std::wstring restartedHid = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, PL_VHID_PID_VENDOR_8B, 10000);
        if (restartedHid.empty()) {
            return fail_with("post_surprise_hid_interface_missing");
        }
        *classIfacePath = restartedHid;

        std::wstring newCtlPath;
        for (int attempt = 0; attempt < 20 && newCtlPath.empty(); ++attempt) {
            newCtlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
            if (newCtlPath.empty()) Sleep(200);
        }
        if (newCtlPath.empty()) {
            return fail_with("post_surprise_ctl_missing");
        }
        *ctlPath = newCtlPath;

        HANDLE hNew = CreateFileW(
            ctlPath->c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hNew == INVALID_HANDLE_VALUE) {
            return fail_with("post_surprise_open_ctl_failed_err=" + std::to_string(GetLastError()));
        }
        *ioHandle = hNew;

        mark("5_hello2");
        PlHelloPayload hp{};
        hp.min_major = PL_CONTRACT_VERSION_MAJOR;
        hp.max_major = PL_CONTRACT_VERSION_MAJOR;
        hp.preferred_minor = PL_CONTRACT_VERSION_MINOR;
        hp.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
        hp.fidelity_level = spec.expectedFidelity;
        hp.capability_mask = PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT;
        uint8_t helloBody[PL_HELLO_PAYLOAD_SIZE]{};
        pl_hello_encode(&hp, helloBody, sizeof(helloBody));
        PlContractHeader h2Resp{};
        DWORD h2Err = 0;
        if (!send_contract_frame_ex(
                hNew, true, 3u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
                helloBody, sizeof(helloBody), &h2Resp, nullptr, &h2Err)) {
            return fail_with("post_surprise_hello_failed_err=" + std::to_string(h2Err));
        }
    }

    *outDetail = "all_3_personalities_hid_roundtrip_poll_cancel_cleanup_surprise_remove_ok";
    return true;
}

static std::vector<std::wstring> find_all_devnodes(const wchar_t* hwId) {
    std::vector<std::wstring> out;
    HDEVINFO hInfo = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hInfo == INVALID_HANDLE_VALUE) return out;
    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(hInfo, idx, &did); ++idx) {
        wchar_t buf[512]{};
        DWORD regType = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(
                hInfo, &did, SPDRP_HARDWAREID, &regType,
                reinterpret_cast<BYTE*>(buf), static_cast<DWORD>(sizeof(buf) - sizeof(wchar_t)), nullptr)) {
            continue;
        }
        const wchar_t* p = buf;
        while (*p) {
            if (iequals_w(p, hwId)) {
                wchar_t instIdW[MAX_DEVICE_ID_LEN]{};
                if (CM_Get_Device_IDW(did.DevInst, instIdW, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
                    out.emplace_back(instIdW);
                }
                break;
            }
            p += std::wcslen(p) + 1;
        }
    }
    SetupDiDestroyDeviceInfoList(hInfo);
    return out;
}

static std::wstring get_port_name_for_instance(const wchar_t* instId) {
    HDEVINFO hInfo = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (hInfo == INVALID_HANDLE_VALUE) return {};
    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    std::wstring result;
    if (SetupDiOpenDeviceInfoW(hInfo, instId, nullptr, 0, &did)) {
        HKEY hk = SetupDiOpenDevRegKey(hInfo, &did, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hk != INVALID_HANDLE_VALUE && hk != nullptr) {
            wchar_t buf[64]{};
            DWORD type = 0;
            DWORD cb = sizeof(buf) - sizeof(wchar_t);
            if (RegQueryValueExW(hk, L"PortName", nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) == ERROR_SUCCESS &&
                type == REG_SZ && buf[0] != L'\0') {
                result = buf;
            }
            RegCloseKey(hk);
        }
    }
    SetupDiDestroyDeviceInfoList(hInfo);
    return result;
}

static std::wstring get_devnode_port_name(const wchar_t* hwId) {
    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    if (!find_existing_devnode(hwId, &hInfo, &did, nullptr)) {
        return {};
    }
    std::wstring result;
    HKEY hk = SetupDiOpenDevRegKey(hInfo, &did, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (hk != INVALID_HANDLE_VALUE && hk != nullptr) {
        wchar_t buf[64]{};
        DWORD type = 0;
        DWORD cb = sizeof(buf) - sizeof(wchar_t);
        if (RegQueryValueExW(hk, L"PortName", nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) == ERROR_SUCCESS &&
            type == REG_SZ && buf[0] != L'\0') {
            result = buf;
        }
        RegCloseKey(hk);
    }
    SetupDiDestroyDeviceInfoList(hInfo);
    return result;
}

static bool serialcomm_has_port(const std::wstring& comName) {
    if (comName.empty()) return false;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return false;
    }
    bool found = false;
    wchar_t valName[256]{};
    wchar_t valData[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD nameLen = 256u;
        DWORD dataBytes = sizeof(valData) - sizeof(wchar_t);
        DWORD type = 0;
        LONG rc = RegEnumValueW(hk, idx, valName, &nameLen, nullptr, &type,
                                reinterpret_cast<BYTE*>(valData), &dataBytes);
        if (rc != ERROR_SUCCESS) break;
        if (type == REG_SZ) {
            valData[dataBytes / sizeof(wchar_t)] = L'\0';
            if (iequals_w(valData, comName.c_str())) {
                found = true;
                break;
            }
        }
    }
    RegCloseKey(hk);
    return found;
}

static bool send_contract_frame_4k(HANDLE h,
                                   uint64_t sessionId,
                                   uint16_t familyId,
                                   uint16_t opCode,
                                   uint64_t reqId,
                                   const uint8_t* payload,
                                   size_t payloadLen,
                                   PlContractHeader* outRespHdr,
                                   std::vector<uint8_t>* outPayload,
                                   DWORD* outErr) {
    *outErr = 0;
    if (outPayload) outPayload->clear();
    std::vector<uint8_t> reqBuf(PL_CONTRACT_HEADER_SIZE + payloadLen + 16u, 0u);
    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, familyId, opCode, reqId, sessionId, 1u);
    size_t reqWritten = 0;
    if (pl_contract_encode_frame(&hdr, payload, payloadLen, reqBuf.data(), reqBuf.size(), &reqWritten) != PL_CSTATUS_OK) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    std::vector<uint8_t> respBuf(PL_CONTRACT_HEADER_SIZE + 4096u, 0u);
    DWORD bytesReturned = 0;
    if (!send_ioctl_sync_ov(h, IOCTL_PL_TRANSACT, reqBuf.data(), static_cast<DWORD>(reqWritten),
                            respBuf.data(), static_cast<DWORD>(respBuf.size()), &bytesReturned, outErr)) {
        return false;
    }
    if (bytesReturned < PL_CONTRACT_HEADER_SIZE) {
        *outErr = ERROR_INVALID_DATA;
        return false;
    }
    const uint8_t* respPay = nullptr;
    size_t respPayLen = 0;
    PlContractStatus vst = pl_contract_validate_frame(respBuf.data(), bytesReturned, outRespHdr, &respPay, &respPayLen);
    if (vst != PL_CSTATUS_OK || outRespHdr->status != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(vst != PL_CSTATUS_OK ? vst : outRespHdr->status);
        return false;
    }
    if (outPayload && respPayLen > 0u) {
        outPayload->assign(respPay, respPay + respPayLen);
    }
    return true;
}

static bool ov_read_timed(HANDLE h, uint8_t* buf, DWORD cap, DWORD timeoutMs, DWORD* outRead, DWORD* outErr) {
    *outRead = 0;
    *outErr = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) { *outErr = GetLastError(); return false; }
    DWORD nr = 0;
    BOOL ok = ReadFile(h, buf, cap, &nr, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            *outErr = err;
            CloseHandle(ov.hEvent);
            return false;
        }
        DWORD w = WaitForSingleObject(ov.hEvent, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            DWORD d = 0;
            GetOverlappedResult(h, &ov, &d, TRUE);
            CloseHandle(ov.hEvent);
            *outErr = ERROR_TIMEOUT;
            return false;
        }
        if (!GetOverlappedResult(h, &ov, &nr, FALSE)) {
            *outErr = GetLastError();
            CloseHandle(ov.hEvent);
            return false;
        }
    }
    CloseHandle(ov.hEvent);
    *outRead = nr;
    return true;
}

static bool ov_write_timed(HANDLE h, const uint8_t* buf, DWORD len, DWORD timeoutMs, DWORD* outWritten, DWORD* outErr) {
    *outWritten = 0;
    *outErr = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) { *outErr = GetLastError(); return false; }
    DWORD nw = 0;
    BOOL ok = WriteFile(h, buf, len, &nw, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            *outErr = err;
            CloseHandle(ov.hEvent);
            return false;
        }
        DWORD w = WaitForSingleObject(ov.hEvent, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            DWORD d = 0;
            GetOverlappedResult(h, &ov, &d, TRUE);
            CloseHandle(ov.hEvent);
            *outErr = ERROR_TIMEOUT;
            return false;
        }
        if (!GetOverlappedResult(h, &ov, &nw, FALSE)) {
            *outErr = GetLastError();
            CloseHandle(ov.hEvent);
            return false;
        }
    }
    CloseHandle(ov.hEvent);
    *outWritten = nw;
    return true;
}

static constexpr int kWaitMaskGateTrials = 200;
static constexpr int kWaitMaskGateMaxPct = 6;

static bool check_wait_mask_rate_gate(int trials, int reorderFailures, std::string* outReason) {
    if (trials <= 0 || reorderFailures < 0 || reorderFailures > trials) {
        if (outReason) *outReason = "wait_mask_gate_invalid_counts";
        return false;
    }
    if (reorderFailures * 100 > trials * kWaitMaskGateMaxPct) {
        char buf[160];
        double pct = 100.0 * static_cast<double>(reorderFailures) / static_cast<double>(trials);
        std::snprintf(buf, sizeof(buf),
                      "wait_mask_reorder_rate_exceeded=%d/%d(%.2f%%>6.00%%)",
                      reorderFailures, trials, pct);
        if (outReason) *outReason = buf;
        return false;
    }
    return true;
}

static bool run_vserial_complete_suite(const DriverSpec& spec,
                                       const std::wstring& instIdW,
                                       HANDLE* ioHandle,
                                       std::wstring* ctlPath,
                                       std::wstring* classIfacePath,
                                       std::wstring* outComPort,
                                       std::string* outDetail) {
    HANDLE hCtl = *ioHandle;
    HANDLE hCom = INVALID_HANDLE_VALUE;
    uint64_t nextReq = 10u;
    std::string trail;
    std::string waitMaskSummary;
    auto mark = [&](const std::string& step) {
        if (!trail.empty()) trail += ">";
        trail += step;
        trace_log("vserial:" + step);
    };
    auto fail_with = [&](const std::string& reason) -> bool {
        trace_log("vserial:FAIL:" + reason);
        if (hCom != INVALID_HANDLE_VALUE) {
            CloseHandle(hCom);
            hCom = INVALID_HANDLE_VALUE;
        }
        *outDetail = reason + ";trail=" + trail;
        return false;
    };

    /* 1. PING round-trip */
    mark("1_ping");
    {
        const uint8_t pingMsg[] = "pl-vserial";
        DWORD pingErr = 0;
        PlContractHeader pingResp{};
        std::vector<uint8_t> pingPay;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++,
                                    pingMsg, 10u, &pingResp, &pingPay, &pingErr) ||
            pingPay.size() != 10u || std::memcmp(pingPay.data(), pingMsg, 10u) != 0) {
            return fail_with("ping_failed_err=" + std::to_string(pingErr));
        }
    }

    /* 2. COM port name assigned, SERIALCOMM entry present, exclusive open, control IOCTL rejected on COM handle */
    mark("2_com_open");
    std::wstring comName = get_devnode_port_name(spec.hwId);
    if (comName.empty()) {
        return fail_with("missing_port_name_in_registry");
    }
    *outComPort = comName;
    if (!serialcomm_has_port(comName)) {
        return fail_with("missing_serialcomm_entry_" + utf8_from_wide(comName.c_str()));
    }
    std::wstring comWinPath = L"\\\\.\\" + comName;
    hCom = CreateFileW(comWinPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                       OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (hCom == INVALID_HANDLE_VALUE) {
        return fail_with("open_com_failed_" + utf8_from_wide(comName.c_str()) + "_err=" + std::to_string(GetLastError()));
    }
    /* Second concurrent open must fail with ERROR_SHARING_VIOLATION */
    HANDLE hComDup = CreateFileW(comWinPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (hComDup != INVALID_HANDLE_VALUE) {
        CloseHandle(hComDup);
        return fail_with("com_exclusive_open_violated");
    }
    /* Control IOCTL on COM handle must be rejected */
    {
        uint8_t dummy[PL_CONTRACT_HEADER_SIZE]{};
        DWORD br = 0, err = 0;
        if (send_ioctl_sync_ov(hCom, IOCTL_PL_TRANSACT, dummy, sizeof(dummy), dummy, sizeof(dummy), &br, &err)) {
            return fail_with("control_ioctl_allowed_on_com_handle");
        }
    }
    /* Serial IOCTL on control handle must be rejected */
    {
        SERIAL_BAUD_RATE brVal{};
        DWORD br = 0, err = 0;
        if (send_ioctl_sync_ov(hCtl, IOCTL_SERIAL_GET_BAUD_RATE, nullptr, 0, &brVal, sizeof(brVal), &br, &err)) {
            return fail_with("serial_ioctl_allowed_on_ctl_handle");
        }
    }

    /* 3. Exercise full serial IOCTL set */
    mark("3_serial_ioctls");
    {
        DWORD br = 0, err = 0;
        SERIAL_BAUD_RATE sbr{57600u}, gbr{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_BAUD_RATE, &sbr, sizeof(sbr), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_BAUD_RATE, nullptr, 0, &gbr, sizeof(gbr), &br, &err) ||
            gbr.BaudRate != 57600u) {
            return fail_with("baud_rate_ioctl_failed_err=" + std::to_string(err));
        }
        SERIAL_LINE_CONTROL slc{STOP_BITS_2, EVEN_PARITY, 7u}, glc{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_LINE_CONTROL, &slc, sizeof(slc), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_LINE_CONTROL, nullptr, 0, &glc, sizeof(glc), &br, &err) ||
            glc.WordLength != 7u || glc.StopBits != STOP_BITS_2 || glc.Parity != EVEN_PARITY) {
            return fail_with("line_control_ioctl_failed_err=" + std::to_string(err));
        }
        SERIAL_LINE_CONTROL badLc{STOP_BIT_1, NO_PARITY, 9u};
        if (send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_LINE_CONTROL, &badLc, sizeof(badLc), nullptr, 0, &br, &err)) {
            return fail_with("invalid_line_control_accepted");
        }
        /* Restore 115200 8N1 */
        sbr.BaudRate = 115200u;
        slc = {STOP_BIT_1, NO_PARITY, 8u};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_BAUD_RATE, &sbr, sizeof(sbr), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_LINE_CONTROL, &slc, sizeof(slc), nullptr, 0, &br, &err)) {
            return fail_with("restore_115200_failed");
        }

        SERIAL_CHARS sch{0x1Au, 0x3Fu, 0x00u, 0x0Au, 0x11u, 0x13u}, gch{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_CHARS, &sch, sizeof(sch), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_CHARS, nullptr, 0, &gch, sizeof(gch), &br, &err) ||
            gch.EventChar != 0x0Au || gch.XonChar != 0x11u) {
            return fail_with("chars_ioctl_failed");
        }

        SERIAL_HANDFLOW shf{SERIAL_DTR_CONTROL, SERIAL_RTS_CONTROL, 512, 512}, ghf{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_HANDFLOW, &shf, sizeof(shf), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_HANDFLOW, nullptr, 0, &ghf, sizeof(ghf), &br, &err) ||
            ghf.XonLimit != 512) {
            return fail_with("handflow_ioctl_failed");
        }

        ULONG dtrrts = 0;
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_CLR_DTR, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_CLR_RTS, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_DTRRTS, nullptr, 0, &dtrrts, sizeof(dtrrts), &br, &err) ||
            dtrrts != 0u ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_DTR, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_RTS, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_DTRRTS, nullptr, 0, &dtrrts, sizeof(dtrrts), &br, &err) ||
            dtrrts != (SERIAL_DTR_STATE | SERIAL_RTS_STATE)) {
            return fail_with("dtr_rts_ioctl_failed");
        }

        ULONG ms = 0;
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_MODEMSTATUS, nullptr, 0, &ms, sizeof(ms), &br, &err) ||
            (ms & (SERIAL_CTS_STATE | SERIAL_DSR_STATE)) != (SERIAL_CTS_STATE | SERIAL_DSR_STATE)) {
            return fail_with("modemstatus_ioctl_failed");
        }

        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_BREAK_ON, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_BREAK_OFF, nullptr, 0, nullptr, 0, &br, &err)) {
            return fail_with("break_ioctl_failed");
        }

        SERIAL_QUEUE_SIZE qs{8192u, 8192u};
        SERIAL_COMMPROP cp{};
        ULONG cfgSz = 99u;
        UCHAR esc = 0u;
        SERIALPERF_STATS ps{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_QUEUE_SIZE, &qs, sizeof(qs), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_PROPERTIES, nullptr, 0, &cp, sizeof(cp), &br, &err) ||
            cp.CurrentRxQueue != 8192u ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_CONFIG_SIZE, nullptr, 0, &cfgSz, sizeof(cfgSz), &br, &err) ||
            cfgSz != 0u ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_LSRMST_INSERT, &esc, sizeof(esc), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_CLEAR_STATS, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_STATS, nullptr, 0, &ps, sizeof(ps), &br, &err) ||
            ps.ReceivedCount != 0u) {
            return fail_with("props_stats_ioctl_failed");
        }

        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_XOFF, nullptr, 0, nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_XON, nullptr, 0, nullptr, 0, &br, &err)) {
            return fail_with("xoff_xon_ioctl_failed");
        }

        UCHAR imm = 0x5Au;
        SERIAL_XOFF_COUNTER xc{100u, 1, 0x13u};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_IMMEDIATE_CHAR, &imm, sizeof(imm), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_XOFF_COUNTER, &xc, sizeof(xc), nullptr, 0, &br, &err)) {
            return fail_with("immediate_xoff_counter_failed");
        }

        ULONG purgeMask = SERIAL_PURGE_RXCLEAR | SERIAL_PURGE_TXCLEAR | SERIAL_PURGE_RXABORT | SERIAL_PURGE_TXABORT;
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_PURGE, &purgeMask, sizeof(purgeMask), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_RESET_DEVICE, nullptr, 0, nullptr, 0, &br, &err)) {
            return fail_with("purge_reset_failed");
        }

        SERIAL_TIMEOUTS sto{25u, 0u, 200u, 0u, 200u}, gto{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_TIMEOUTS, &sto, sizeof(sto), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_TIMEOUTS, nullptr, 0, &gto, sizeof(gto), &br, &err) ||
            gto.ReadIntervalTimeout != 25u || gto.ReadTotalTimeoutConstant != 200u) {
            return fail_with("timeouts_ioctl_failed");
        }

        /* Verify GetCommState / SetCommState Win32 API compatibility */
        DCB dcb{};
        dcb.DCBlength = sizeof(dcb);
        if (!GetCommState(hCom, &dcb) || dcb.BaudRate != 115200u || dcb.ByteSize != 8u || !SetCommState(hCom, &dcb)) {
            return fail_with("win32_get_set_comm_state_failed_err=" + std::to_string(GetLastError()));
        }
    }

    /* 4. Pended reads with serial timeouts + bidirectional data */
    mark("4_read_timeouts_data");
    {
        DWORD br = 0, err = 0;
        SERIAL_TIMEOUTS to{0u, 0u, 100u, 0u, 150u};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_TIMEOUTS, &to, sizeof(to), nullptr, 0, &br, &err)) {
            return fail_with("set_to_failed");
        }
        /* 4a. Empty RX ring times out after ~100ms with 0 bytes */
        uint8_t rxBuf[32]{};
        DWORD nr = 99u, rerr = 0;
        ULONGLONG t0 = GetTickCount64();
        if (!ov_read_timed(hCom, rxBuf, 16u, 3000u, &nr, &rerr) || nr != 0u) {
            return fail_with("empty_read_timeout_failed_nr=" + std::to_string(nr) + "_err=" + std::to_string(rerr));
        }
        ULONGLONG dt = GetTickCount64() - t0;
        if (dt < 50u || dt > 2500u) {
            return fail_with("empty_read_timeout_bad_dt=" + std::to_string(dt));
        }

        /* 4b. Pended read completes when broker injects RX data (interval timeout returns partial) */
        to = {30u, 0u, 2000u, 0u, 500u};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_TIMEOUTS, &to, sizeof(to), nullptr, 0, &br, &err)) {
            return fail_with("set_interval_to_failed");
        }
        OVERLAPPED ovR{};
        ovR.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD nr2 = 0;
        BOOL rfOk = ReadFile(hCom, rxBuf, 32u, &nr2, &ovR);
        if (rfOk || GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(ovR.hEvent);
            return fail_with("pended_read_did_not_pend");
        }
        const uint8_t rxMsg[] = "HELLO-VSERIAL!";
        PlContractHeader resp{};
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_RX_DATA, nextReq++,
                                    rxMsg, 14u, &resp, nullptr, &err)) {
            CancelIoEx(hCom, &ovR);
            GetOverlappedResult(hCom, &ovR, &nr2, TRUE);
            CloseHandle(ovR.hEvent);
            return fail_with("rx_inject_failed_err=" + std::to_string(err));
        }
        DWORD w = WaitForSingleObject(ovR.hEvent, 1500u);
        BOOL gor = (w == WAIT_OBJECT_0) ? GetOverlappedResult(hCom, &ovR, &nr2, FALSE) : FALSE;
        CloseHandle(ovR.hEvent);
        if (!gor || nr2 != 14u || std::memcmp(rxBuf, rxMsg, 14u) != 0) {
            return fail_with("pended_read_data_mismatch_nr=" + std::to_string(nr2));
        }
    }

    /* 5. Wait-mask events: EV_RXCHAR, EV_CTS, EV_ERR + GET_COMMSTATUS, SET_WAIT_MASK cancels old with 0 */
    mark("5_wait_mask");
    {
        DWORD br = 0, err = 0;
        ULONG mask = SERIAL_EV_RXCHAR | SERIAL_EV_CTS | SERIAL_EV_ERR;
        ULONG gmask = 0;
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_WAIT_MASK, &mask, sizeof(mask), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_WAIT_MASK, nullptr, 0, &gmask, sizeof(gmask), &br, &err) ||
            gmask != mask) {
            return fail_with("set_get_wait_mask_failed");
        }
        ULONG outEv = 0;
        OVERLAPPED ovW{};
        ovW.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD wbr = 0;
        if (DeviceIoControl(hCom, IOCTL_SERIAL_WAIT_ON_MASK, nullptr, 0, &outEv, sizeof(outEv), &wbr, &ovW) ||
            GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(ovW.hEvent);
            return fail_with("wait_on_mask_did_not_pend");
        }
        uint8_t errMaskRaw[4]{};
        pl_le32_write(errMaskRaw, PL_SERERR_FRAMING);
        PlContractHeader resp{};
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_INJECT_ERROR, nextReq++,
                                    errMaskRaw, 4u, &resp, nullptr, &err)) {
            CancelIoEx(hCom, &ovW);
            GetOverlappedResult(hCom, &ovW, &wbr, TRUE);
            CloseHandle(ovW.hEvent);
            return fail_with("inject_error_failed");
        }
        bool woke = (WaitForSingleObject(ovW.hEvent, 2000u) == WAIT_OBJECT_0) &&
                    GetOverlappedResult(hCom, &ovW, &wbr, FALSE);
        CloseHandle(ovW.hEvent);
        if (!woke || (outEv & SERIAL_EV_ERR) == 0u) {
            return fail_with("wait_on_mask_err_mismatch=" + std::to_string(outEv));
        }
        SERIAL_STATUS ss{};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_COMMSTATUS, nullptr, 0, &ss, sizeof(ss), &br, &err) ||
            (ss.Errors & SERIAL_ERROR_FRAMING) == 0u) {
            return fail_with("commstatus_framing_missing");
        }
        /* Second read must see Errors cleared */
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_GET_COMMSTATUS, nullptr, 0, &ss, sizeof(ss), &br, &err) ||
            ss.Errors != 0u) {
            return fail_with("commstatus_not_cleared");
        }
        /* SET_WAIT_MASK(0) racing overlapped WAIT_ON_MASK: 200-trial no-retry, no-pause rate gate (<= 6.0%) */
        int wmPassed = 0;
        int wmReorderFailed = 0;
        for (int t = 0; t < kWaitMaskGateTrials; ++t) {
            if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_WAIT_MASK, &mask, sizeof(mask), nullptr, 0, &br, &err)) {
                return fail_with("set_wait_mask_loop_setup_failed_t=" + std::to_string(t + 1) +
                                 "_err=" + std::to_string(err));
            }
            outEv = 0xDEADu;
            ovW = {};
            ovW.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ovW.hEvent) {
                return fail_with("wait_on_mask_loop_create_event_failed_t=" + std::to_string(t + 1));
            }
            BOOL imm = DeviceIoControl(hCom, IOCTL_SERIAL_WAIT_ON_MASK, nullptr, 0, &outEv, sizeof(outEv), &wbr, &ovW);
            DWORD pendErr = imm ? 0u : GetLastError();
            if (imm || pendErr != ERROR_IO_PENDING) {
                CloseHandle(ovW.hEvent);
                return fail_with("wait_on_mask_2_did_not_pend_t=" + std::to_string(t + 1) +
                                 "_imm=" + std::to_string(imm ? 1 : 0) +
                                 "_err=" + std::to_string(pendErr));
            }
            ULONG newMask = 0u;
            if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_WAIT_MASK, &newMask, sizeof(newMask), nullptr, 0, &br, &err)) {
                CancelIoEx(hCom, &ovW);
                GetOverlappedResult(hCom, &ovW, &wbr, TRUE);
                CloseHandle(ovW.hEvent);
                return fail_with("set_wait_mask_zero_failed_t=" + std::to_string(t + 1) +
                                 "_err=" + std::to_string(err));
            }
            DWORD waitRet = WaitForSingleObject(ovW.hEvent, 2000u);
            woke = (waitRet == WAIT_OBJECT_0) &&
                   GetOverlappedResult(hCom, &ovW, &wbr, FALSE);
            DWORD wokeErr = woke ? 0u : GetLastError();
            if (!woke && waitRet != WAIT_OBJECT_0) {
                CancelIoEx(hCom, &ovW);
                GetOverlappedResult(hCom, &ovW, &wbr, TRUE);
            }
            CloseHandle(ovW.hEvent);
            if (woke && outEv == 0u) {
                wmPassed++;
            } else if (!woke && wokeErr == ERROR_INVALID_PARAMETER && outEv == 0xDEADu) {
                wmReorderFailed++;
            } else {
                return fail_with("set_wait_mask_unexpected_t=" + std::to_string(t + 1) +
                                 "_outEv=" + std::to_string(outEv) +
                                 "_woke=" + std::to_string(woke ? 1 : 0) +
                                 "_err=" + std::to_string(wokeErr));
            }
        }
        double wmPct = 100.0 * static_cast<double>(wmReorderFailed) / static_cast<double>(kWaitMaskGateTrials);
        char wmBuf[200];
        std::snprintf(wmBuf, sizeof(wmBuf),
                      "wait_mask_200_trials=%d/%d;wait_mask_reorder_failed=%d;wait_mask_rate_pct=%.2f;wait_mask_limit_pct=6.0",
                      wmPassed, kWaitMaskGateTrials, wmReorderFailed, wmPct);
        waitMaskSummary = wmBuf;
        trace_log(waitMaskSummary);
        std::string wmGateReason;
        if (!check_wait_mask_rate_gate(kWaitMaskGateTrials, wmReorderFailed, &wmGateReason)) {
            return fail_with(wmGateReason + ";" + waitMaskSummary);
        }
    }

    /* 6. RTS/CTS flow control: clear CTS blocks WriteFile until WriteTotalTimeoutConstant; restore unblocks */
    mark("6_flow_control");
    {
        DWORD br = 0, err = 0;
        SERIAL_HANDFLOW shf{SERIAL_DTR_CONTROL | SERIAL_CTS_HANDSHAKE, SERIAL_RTS_HANDSHAKE, 512, 512};
        SERIAL_TIMEOUTS to{0u, 0u, 200u, 0u, 100u};
        if (!send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_HANDFLOW, &shf, sizeof(shf), nullptr, 0, &br, &err) ||
            !send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_TIMEOUTS, &to, sizeof(to), nullptr, 0, &br, &err)) {
            return fail_with("flow_setup_failed");
        }
        PlSerialModemLines mlLow{PL_MODEM_DTR | PL_MODEM_RTS | PL_MODEM_DSR, 0u};
        uint8_t mlRaw[PL_SERIAL_MODEM_SIZE]{};
        pl_serial_modem_encode(&mlLow, mlRaw, sizeof(mlRaw));
        PlContractHeader resp{};
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES, nextReq++,
                                    mlRaw, sizeof(mlRaw), &resp, nullptr, &err)) {
            return fail_with("clear_cts_failed");
        }
        const uint8_t txMsg[] = "BLOCKED";
        DWORD nw = 99u;
        ULONGLONG t0 = GetTickCount64();
        if (!ov_write_timed(hCom, txMsg, 7u, 2000u, &nw, &err) || nw != 0u) {
            return fail_with("cts_blocked_write_did_not_timeout_nw=" + std::to_string(nw));
        }
        ULONGLONG dt = GetTickCount64() - t0;
        if (dt < 50u) {
            return fail_with("cts_blocked_write_too_fast=" + std::to_string(dt));
        }
        /* Re-assert CTS and verify write succeeds and arrives at broker */
        PlSerialModemLines mlHigh{PL_MODEM_DTR | PL_MODEM_RTS | PL_MODEM_DSR | PL_MODEM_CTS, 0u};
        pl_serial_modem_encode(&mlHigh, mlRaw, sizeof(mlRaw));
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_SET_MODEM_LINES, nextReq++,
                                    mlRaw, sizeof(mlRaw), &resp, nullptr, &err)) {
            return fail_with("set_cts_failed");
        }
        if (!ov_write_timed(hCom, txMsg, 7u, 2000u, &nw, &err) || nw != 7u) {
            return fail_with("cts_unblocked_write_failed");
        }
        std::vector<uint8_t> txGot;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, nextReq++,
                                    nullptr, 0u, &resp, &txGot, &err) ||
            txGot.size() != 7u || std::memcmp(txGot.data(), txMsg, 7u) != 0) {
            return fail_with("broker_tx_drain_mismatch");
        }
        /* Restore no flow control */
        shf = {SERIAL_DTR_CONTROL, SERIAL_RTS_CONTROL, 512, 512};
        (void)send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_HANDFLOW, &shf, sizeof(shf), nullptr, 0, &br, &err);
    }

    /* 7. IOCTL_PL_POLL_EVENT, CancelIoEx, IOCTL_PL_CANCEL_ALL, PL_OP_CANCEL, EvtFileCleanup */
    mark("7_poll_cancel_cleanup");
    {
        /* Drain any queued events from earlier IOCTL calls (wait briefly so UMDF ALPC delivers ready events) */
        for (int i = 0; i < 64; ++i) {
            uint8_t evOut[128]{};
            DWORD br = 0;
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ov.hEvent) break;
            BOOL ok = DeviceIoControl(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &br, &ov);
            if (!ok) {
                DWORD e = GetLastError();
                if (e != ERROR_IO_PENDING) {
                    CloseHandle(ov.hEvent);
                    break;
                }
                DWORD w = WaitForSingleObject(ov.hEvent, 25u);
                if (w != WAIT_OBJECT_0) {
                    CancelIoEx(hCtl, &ov);
                    BOOL gor = GetOverlappedResult(hCtl, &ov, &br, TRUE);
                    CloseHandle(ov.hEvent);
                    if (!gor) break;
                    continue;
                }
                BOOL gor = GetOverlappedResult(hCtl, &ov, &br, FALSE);
                CloseHandle(ov.hEvent);
                if (!gor) break;
                continue;
            }
            CloseHandle(ov.hEvent);
        }

        /* 7a. CancelIoEx */
        auto* pSt = pend_poll_start(hCtl, 1u, 6001u);
        if (!pSt) return fail_with("poll_cancelioex_pend_failed");
        Sleep(40);
        CancelIoEx(hCtl, &pSt->ov);
        BOOL gok = FALSE; DWORD br = 0, gerr = 0;
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_cancelioex_unexpected=" + std::to_string(gerr));
        }

        /* 7b. IOCTL_PL_CANCEL_ALL */
        pSt = pend_poll_start(hCtl, 1u, 6002u);
        if (!pSt) return fail_with("poll_cancelall_pend_failed");
        Sleep(40);
        uint8_t caIn[PL_CONTRACT_HEADER_SIZE]{}, caOut[256]{};
        size_t caInLen = 0;
        PlContractHeader caHdr{};
        pl_contract_header_init(&caHdr, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, 1u, 1u);
        pl_contract_encode_frame(&caHdr, nullptr, 0u, caIn, sizeof(caIn), &caInLen);
        DWORD caBr = 0, caErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_CANCEL_ALL, caIn, static_cast<DWORD>(caInLen), caOut, sizeof(caOut), &caBr, &caErr)) {
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &gok, &br, &gerr);
            return fail_with("cancel_all_failed");
        }
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("cancel_all_poll_unexpected");
        }

        /* 7c. PL_OP_CANCEL targeted */
        pSt = pend_poll_start(hCtl, 1u, 6003u);
        if (!pSt) return fail_with("poll_opcancel_pend_failed");
        Sleep(40);
        PlCancelPayload cp{6003u};
        uint8_t cpRaw[PL_CANCEL_PAYLOAD_SIZE]{};
        pl_cancel_encode(&cp, cpRaw, sizeof(cpRaw));
        PlContractHeader cResp{};
        DWORD cErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, cpRaw, sizeof(cpRaw), &cResp, nullptr, &cErr) ||
            !pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("pl_op_cancel_failed");
        }

        /* 7d. EvtFileCleanup on secondary handle */
        HANDLE hCtl2 = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (hCtl2 == INVALID_HANDLE_VALUE) return fail_with("open_ctl2_failed");
        auto* pSt2 = pend_poll_start(hCtl2, 2u, 6004u);
        if (pSt2) Sleep(40);
        CloseHandle(hCtl2);
        if (pSt2) pend_poll_wait_and_free(hCtl2, pSt2, 3000u, &gok, &br, &gerr);

        /* 7e. Poll wakes when COM app writes data */
        pSt = pend_poll_start(hCtl, 1u, 6005u);
        if (!pSt) return fail_with("poll_tx_wake_pend_failed");
        const uint8_t wakeMsg[] = "PING";
        DWORD nw = 0, werr = 0;
        std::vector<uint8_t> evCopy;
        if (!ov_write_timed(hCom, wakeMsg, 4u, 2000u, &nw, &werr) ||
            !pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr, &evCopy) || !gok) {
            return fail_with("poll_tx_wake_failed");
        }
        std::vector<uint8_t> drained;
        (void)send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, nextReq++, nullptr, 0u, &cResp, &drained, &cErr);
    }

    /* 8. Surprise removal via PL_OP_DEVICE_REMOVE + clean devnode restart */
    mark("8_surprise_remove");
    {
        auto* pStRem = pend_poll_start(hCtl, 1u, 6006u);
        if (!pStRem) return fail_with("surprise_poll_pend_failed");

        /* Pend a COM read that must fail with device removal */
        SERIAL_TIMEOUTS infTo{0u, 0u, 0u, 0u, 0u};
        DWORD br = 0, err = 0;
        (void)send_ioctl_sync_ov(hCom, IOCTL_SERIAL_SET_TIMEOUTS, &infTo, sizeof(infTo), nullptr, 0, &br, &err);
        uint8_t rxDummy[8]{};
        OVERLAPPED ovR{};
        ovR.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD nr = 0;
        BOOL rfOk = ReadFile(hCom, rxDummy, sizeof(rxDummy), &nr, &ovR);
        bool readPended = (!rfOk && GetLastError() == ERROR_IO_PENDING);

        PlDeviceRemoveReq remReq{1u, PL_DEVICE_REMOVE_FLAG_SURPRISE, 0u};
        uint8_t remRaw[PL_DEVICE_REMOVE_SIZE]{};
        pl_device_remove_encode(&remReq, remRaw, sizeof(remRaw));
        PlContractHeader remResp{};
        DWORD remErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, nextReq++,
                                    remRaw, sizeof(remRaw), &remResp, nullptr, &remErr)) {
            if (readPended) { CancelIoEx(hCom, &ovR); GetOverlappedResult(hCom, &ovR, &nr, TRUE); }
            CloseHandle(ovR.hEvent);
            BOOL dg = FALSE; DWORD dbr = 0, de = 0;
            CancelIoEx(hCtl, &pStRem->ov);
            pend_poll_wait_and_free(hCtl, pStRem, 1000u, &dg, &dbr, &de);
            return fail_with("device_remove_failed_err=" + std::to_string(remErr));
        }

        BOOL gok = FALSE; DWORD pbr = 0, perr = 0;
        (void)pend_poll_wait_and_free(hCtl, pStRem, 3000u, &gok, &pbr, &perr);
        if (readPended) {
            DWORD rw = WaitForSingleObject(ovR.hEvent, 3000u);
            if (rw != WAIT_OBJECT_0) {
                CancelIoEx(hCom, &ovR);
            }
            GetOverlappedResult(hCom, &ovR, &nr, TRUE);
        }
        CloseHandle(ovR.hEvent);

        CloseHandle(hCom);
        hCom = INVALID_HANDLE_VALUE;

        bool goneFromSerialcomm = false;
        for (int i = 0; i < 20; ++i) {
            if (!serialcomm_has_port(comName)) { goneFromSerialcomm = true; break; }
            Sleep(100);
        }
        CloseHandle(hCtl);
        *ioHandle = INVALID_HANDLE_VALUE;
        if (!goneFromSerialcomm) {
            return fail_with("serialcomm_entry_remained_after_surprise_remove");
        }

        Sleep(300);
        mark("8_restart");
        if (!restart_devnode_if_needed(spec.hwId, 15000)) {
            return fail_with("post_surprise_restart_failed");
        }
        std::wstring newCtl;
        for (int i = 0; i < 20 && newCtl.empty(); ++i) {
            newCtl = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
            if (newCtl.empty()) Sleep(200);
        }
        if (newCtl.empty()) return fail_with("post_surprise_ctl_missing");
        if (spec.ctlRefSuffix && !ends_with_ci(newCtl, spec.ctlRefSuffix)) newCtl += spec.ctlRefSuffix;
        *ctlPath = newCtl;
        *classIfacePath = find_interface_for_instance(PL_GUID_DEVINTERFACE_COMPORT, instIdW.c_str());
        *outComPort = get_devnode_port_name(spec.hwId);

        HANDLE hNew = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (hNew == INVALID_HANDLE_VALUE) return fail_with("post_surprise_open_ctl_failed");
        *ioHandle = hNew;

        PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                          PL_CONTRACT_MAX_PAYLOAD, spec.expectedFidelity,
                          PL_CCAP_SERIAL | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
        uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
        pl_hello_encode(&hp, hBody, sizeof(hBody));
        PlContractHeader h2Resp{};
        DWORD h2Err = 0;
        if (!send_contract_frame_ex(hNew, true, 3u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
                                    hBody, sizeof(hBody), &h2Resp, nullptr, &h2Err)) {
            return fail_with("post_surprise_hello_failed");
        }
    }

    *outDetail = "com_port_all_serial_ioctls_timeouts_waitmask_flow_poll_cancel_cleanup_surprise_remove_ok;" + waitMaskSummary;
    return true;
}

static int cmd_vserial_nullmodem(const DriverSpec& spec, DWORD durationMs, const wchar_t* riTriggerFile) {
    auto insts = find_all_devnodes(spec.hwId);
    if (insts.size() < 2u) {
        std::fwprintf(stderr, L"vserial-nullmodem: expected >=2 devnodes, found %zu\n", insts.size());
        return 1;
    }
    HANDLE hCtl[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    std::wstring coms[2];
    for (int i = 0; i < 2; ++i) {
        std::wstring cp = find_interface_for_instance(*spec.ctlIfaceGuid, insts[i].c_str());
        if (cp.empty()) {
            std::fwprintf(stderr, L"vserial-nullmodem: ctl iface %d missing\n", i);
            if (hCtl[0] != INVALID_HANDLE_VALUE) CloseHandle(hCtl[0]);
            return 1;
        }
        if (spec.ctlRefSuffix && !ends_with_ci(cp, spec.ctlRefSuffix)) cp += spec.ctlRefSuffix;
        coms[i] = get_port_name_for_instance(insts[i].c_str());
        hCtl[i] = CreateFileW(cp.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (hCtl[i] == INVALID_HANDLE_VALUE) {
            std::fwprintf(stderr, L"vserial-nullmodem: open %d failed err=%lu\n", i, GetLastError());
            if (hCtl[0] != INVALID_HANDLE_VALUE) CloseHandle(hCtl[0]);
            return 1;
        }
        PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                          PL_CONTRACT_MAX_PAYLOAD, 3u,
                          PL_CCAP_SERIAL | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
        uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
        pl_hello_encode(&hp, hBody, sizeof(hBody));
        PlContractHeader resp{};
        DWORD err = 0;
        if (!send_contract_frame_ex(hCtl[i], true, 88u + static_cast<uint64_t>(i), PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
                                    hBody, sizeof(hBody), &resp, nullptr, &err)) {
            std::fwprintf(stderr, L"vserial-nullmodem: HELLO %d failed err=%lu\n", i, err);
            for (int k = 0; k <= i; ++k) CloseHandle(hCtl[k]);
            return 1;
        }
    }
    if (coms[0].empty() || coms[1].empty() || iequals_w(coms[0].c_str(), coms[1].c_str())) {
        std::fwprintf(stderr, L"vserial-nullmodem: invalid/duplicate COM names (%ls, %ls)\n", coms[0].c_str(), coms[1].c_str());
        CloseHandle(hCtl[0]); CloseHandle(hCtl[1]);
        return 1;
    }
    std::printf("VSERIAL_NULLMODEM_READY COM0=%s COM1=%s\n",
                utf8_from_wide(coms[0].c_str()).c_str(), utf8_from_wide(coms[1].c_str()).c_str());
    std::fflush(stdout);

    uint64_t reqId = 2u;
    uint32_t lastOut[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    bool lastBrk[2] = {false, false};
    bool lastRi = false;
    ULONGLONG endTick = GetTickCount64() + durationMs;
    while (GetTickCount64() < endTick) {
        bool riNow = (riTriggerFile != nullptr && *riTriggerFile != L'\0' &&
                      GetFileAttributesW(riTriggerFile) != INVALID_FILE_ATTRIBUTES);
        uint32_t curMask[2] = {0u, 0u};
        bool gotMask[2] = {false, false};
        for (int i = 0; i < 2; ++i) {
            PlContractHeader resp{};
            std::vector<uint8_t> mlPay;
            DWORD err = 0;
            if (send_contract_frame_4k(hCtl[i], 88u + static_cast<uint64_t>(i), PL_FAMILY_SERIAL,
                                       PL_SERIAL_OP_GET_MODEM_LINES, reqId++, nullptr, 0u, &resp, &mlPay, &err) &&
                mlPay.size() >= PL_SERIAL_MODEM_SIZE) {
                PlSerialModemLines ml{};
                if (pl_serial_modem_decode(mlPay.data(), mlPay.size(), &ml) == PL_CSTATUS_OK) {
                    curMask[i] = ml.lines_mask;
                    gotMask[i] = true;
                }
            }
            std::vector<uint8_t> tx;
            if (send_contract_frame_4k(hCtl[i], 88u + static_cast<uint64_t>(i), PL_FAMILY_SERIAL,
                                       PL_SERIAL_OP_TX_DATA, reqId++, nullptr, 0u, &resp, &tx, &err) && !tx.empty()) {
                int peer = 1 - i;
                (void)send_contract_frame_4k(hCtl[peer], 88u + static_cast<uint64_t>(peer), PL_FAMILY_SERIAL,
                                             PL_SERIAL_OP_RX_DATA, reqId++, tx.data(), tx.size(), &resp, nullptr, &err);
            }
        }
        if (gotMask[0] && gotMask[1]) {
            for (int src = 0; src < 2; ++src) {
                int dst = 1 - src;
                uint32_t outBits = curMask[src] & (PL_MODEM_DTR | PL_MODEM_RTS | PL_MODEM_BREAK);
                bool brkNow = (outBits & PL_MODEM_BREAK) != 0u;
                bool wantRi = (dst == 1) && riNow;
                bool riChanged = (dst == 1) && (riNow != lastRi);
                if (outBits != lastOut[src] || riChanged) {
                    uint32_t dstMask = curMask[dst] & (PL_MODEM_DTR | PL_MODEM_RTS | PL_MODEM_BREAK);
                    if (outBits & PL_MODEM_RTS) dstMask |= PL_MODEM_CTS;
                    if (outBits & PL_MODEM_DTR) dstMask |= (PL_MODEM_DSR | PL_MODEM_DCD);
                    if (wantRi) dstMask |= PL_MODEM_RI;
                    uint32_t errMask = (brkNow && !lastBrk[src]) ? PL_SERERR_BREAK : 0u;
                    PlSerialModemLines setMl{dstMask, errMask};
                    uint8_t buf[PL_SERIAL_MODEM_SIZE]{};
                    pl_serial_modem_encode(&setMl, buf, sizeof(buf));
                    PlContractHeader resp{};
                    DWORD err = 0;
                    if (send_contract_frame_4k(hCtl[dst], 88u + static_cast<uint64_t>(dst), PL_FAMILY_SERIAL,
                                               PL_SERIAL_OP_SET_MODEM_LINES, reqId++, buf, sizeof(buf), &resp, nullptr, &err)) {
                        curMask[dst] = dstMask;
                        lastOut[src] = outBits;
                        lastBrk[src] = brkNow;
                        if (dst == 1) lastRi = riNow;
                    }
                }
            }
        }
        Sleep(5u);
    }
    CloseHandle(hCtl[0]);
    CloseHandle(hCtl[1]);
    return 0;
}

static int cmd_vserial_bridge(const DriverSpec& spec, DWORD durationMs) {
    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    if (!find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW)) {
        std::fwprintf(stderr, L"vserial-bridge: devnode not found\n");
        return 1;
    }
    SetupDiDestroyDeviceInfoList(hInfo);
    std::wstring ctlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
    if (ctlPath.empty()) {
        std::fwprintf(stderr, L"vserial-bridge: control interface not found\n");
        return 1;
    }
    if (spec.ctlRefSuffix && !ends_with_ci(ctlPath, spec.ctlRefSuffix)) ctlPath += spec.ctlRefSuffix;
    std::wstring comName = get_devnode_port_name(spec.hwId);
    HANDLE hCtl = CreateFileW(ctlPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (hCtl == INVALID_HANDLE_VALUE) {
        std::fwprintf(stderr, L"vserial-bridge: open failed err=%lu\n", GetLastError());
        return 1;
    }
    PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                      PL_CONTRACT_MAX_PAYLOAD, 3u,
                      PL_CCAP_SERIAL | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
    uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, hBody, sizeof(hBody));
    PlContractHeader resp{};
    DWORD err = 0;
    if (!send_contract_frame_ex(hCtl, true, 77u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u, hBody, sizeof(hBody), &resp, nullptr, &err)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vserial-bridge: HELLO failed err=%lu\n", err);
        return 1;
    }
    std::printf("VSERIAL_BRIDGE_READY COM=%s\n", utf8_from_wide(comName.c_str()).c_str());
    std::fflush(stdout);

    std::string darkness = "12";
    uint64_t jobs = 0;
    std::string rxLine;
    uint64_t reqId = 2u;
    ULONGLONG endTick = GetTickCount64() + durationMs;
    while (GetTickCount64() < endTick) {
        uint8_t evOut[128]{};
        DWORD evBr = 0, evErr = 0;
        (void)send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &evBr, &evErr, 25u);

        std::vector<uint8_t> tx;
        if (send_contract_frame_4k(hCtl, 77u, PL_FAMILY_SERIAL, PL_SERIAL_OP_TX_DATA, reqId++,
                                   nullptr, 0u, &resp, &tx, &err) && !tx.empty()) {
            for (uint8_t b : tx) {
                char c = static_cast<char>(b);
                if (c == '\r' || c == '\n') {
                    if (rxLine.empty()) continue;
                    std::string cmd = rxLine;
                    rxLine.clear();
                    std::string rep;
                    if (cmd == "@ID?") {
                        rep = "PL-REF-LP1 FW=1.0.0 SN=PLREF-000001 PROTO=PLDL-1\r\n";
                    } else if (cmd == "@STAT?") {
                        rep = "STATE=READY PAPER=OK COVER=CLOSED JOBS=" + std::to_string(jobs) + " IFACE=vserial\r\n";
                    } else if (cmd == "@GET media.darkness") {
                        rep = "media.darkness=" + darkness + "\r\n";
                    } else if (cmd.rfind("@SET media.darkness=", 0) == 0) {
                        darkness = cmd.substr(20);
                        rep = "OK media.darkness=" + darkness + "\r\n";
                    } else if (cmd.rfind("@PRINT", 0) == 0) {
                        jobs++;
                        rep = "OK PRINTED 1\r\n";
                    } else {
                        rep = "ERR UNKNOWN_CMD\r\n";
                    }
                    (void)send_contract_frame_4k(hCtl, 77u, PL_FAMILY_SERIAL, PL_SERIAL_OP_RX_DATA, reqId++,
                                                 reinterpret_cast<const uint8_t*>(rep.data()), rep.size(), &resp, nullptr, &err);
                } else if (rxLine.size() < 4096u) {
                    rxLine.push_back(c);
                }
            }
        }
    }
    CloseHandle(hCtl);
    return 0;
}

static bool send_contract_frame_16k(HANDLE h,
                                    uint64_t sessionId,
                                    uint16_t familyId,
                                    uint16_t opCode,
                                    uint64_t reqId,
                                    const uint8_t* payload,
                                    size_t payloadLen,
                                    PlContractHeader* outRespHdr,
                                    std::vector<uint8_t>* outPayload,
                                    DWORD* outErr) {
    *outErr = 0;
    if (outPayload) outPayload->clear();
    if (payloadLen > PL_CONTRACT_MAX_ETH_FRAME) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    std::vector<uint8_t> reqBuf(PL_CONTRACT_HEADER_SIZE + payloadLen, 0u);
    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, familyId, opCode, reqId, sessionId, 1u);
    size_t reqWritten = 0;
    if (pl_contract_encode_frame(&hdr, payload, payloadLen, reqBuf.data(), reqBuf.size(), &reqWritten) != PL_CSTATUS_OK) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    std::vector<uint8_t> respBuf(16384u, 0u);
    DWORD bytesReturned = 0;
    if (!send_ioctl_sync_ov(h, IOCTL_PL_TRANSACT, reqBuf.data(), static_cast<DWORD>(reqWritten),
                            respBuf.data(), static_cast<DWORD>(respBuf.size()), &bytesReturned, outErr)) {
        return false;
    }
    if (bytesReturned < PL_CONTRACT_HEADER_SIZE) {
        *outErr = ERROR_INVALID_DATA;
        return false;
    }
    const uint8_t* respPayload = nullptr;
    size_t respPayloadLen = 0;
    PlContractStatus vst = pl_contract_validate_frame(
        respBuf.data(), bytesReturned, outRespHdr, &respPayload, &respPayloadLen);
    if (vst != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(vst);
        return false;
    }
    if (outRespHdr->status != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(outRespHdr->status);
        return false;
    }
    if (outPayload && respPayloadLen > 0u) {
        outPayload->assign(respPayload, respPayload + respPayloadLen);
    }
    return true;
}

static uint16_t vnet_inet_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0u;
    size_t i = 0u;
    while (i + 1u < len) {
        sum += (static_cast<uint32_t>(data[i]) << 8) | static_cast<uint32_t>(data[i + 1u]);
        i += 2u;
    }
    if (i < len) {
        sum += static_cast<uint32_t>(data[i]) << 8;
    }
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

static uint16_t vnet_udp_checksum(const uint8_t srcIp[4],
                                  const uint8_t dstIp[4],
                                  const uint8_t* udpHdrAndData,
                                  size_t udpLen) {
    uint32_t sum = 0u;
    sum += (static_cast<uint32_t>(srcIp[0]) << 8) | srcIp[1];
    sum += (static_cast<uint32_t>(srcIp[2]) << 8) | srcIp[3];
    sum += (static_cast<uint32_t>(dstIp[0]) << 8) | dstIp[1];
    sum += (static_cast<uint32_t>(dstIp[2]) << 8) | dstIp[3];
    sum += 17u; /* IPPROTO_UDP */
    sum += static_cast<uint32_t>(udpLen);
    size_t i = 0u;
    while (i + 1u < udpLen) {
        sum += (static_cast<uint32_t>(udpHdrAndData[i]) << 8) | udpHdrAndData[i + 1u];
        i += 2u;
    }
    if (i < udpLen) {
        sum += static_cast<uint32_t>(udpHdrAndData[i]) << 8;
    }
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    uint16_t csum = static_cast<uint16_t>(~sum & 0xFFFFu);
    return (csum == 0u) ? 0xFFFFu : csum;
}

static bool vnet_find_luid_by_mac(const uint8_t mac[6], NET_LUID* outLuid, NET_IFINDEX* outIdx, int timeoutMs) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    do {
        PMIB_IF_TABLE2 tbl = nullptr;
        if (GetIfTable2(&tbl) == NO_ERROR && tbl != nullptr) {
            bool found = false;
            for (ULONG i = 0; i < tbl->NumEntries; ++i) {
                const MIB_IF_ROW2& r = tbl->Table[i];
                if (r.Type == IF_TYPE_ETHERNET_CSMACD &&
                    r.PhysicalAddressLength == 6u &&
                    std::memcmp(r.PhysicalAddress, mac, 6u) == 0 &&
                    r.InterfaceAndOperStatusFlags.FilterInterface == 0) {
                    *outLuid = r.InterfaceLuid;
                    *outIdx = r.InterfaceIndex;
                    found = true;
                    break;
                }
            }
            FreeMibTable(tbl);
            if (found) return true;
        }
        Sleep(200);
    } while (GetTickCount64() < deadline);
    return false;
}

static bool vnet_check_no_default_route_or_forwarding(const NET_LUID& luid, std::string* outErr) {
    MIB_IF_ROW2 ifRow{};
    ifRow.InterfaceLuid = luid;
    if (GetIfEntry2(&ifRow) != NO_ERROR) {
        *outErr = "get_if_entry_failed";
        return false;
    }
    if (ifRow.Type != IF_TYPE_ETHERNET_CSMACD) {
        *outErr = "unexpected_if_type=" + std::to_string(ifRow.Type);
        return false;
    }
    for (ADDRESS_FAMILY fam : {static_cast<ADDRESS_FAMILY>(AF_INET), static_cast<ADDRESS_FAMILY>(AF_INET6)}) {
        MIB_IPINTERFACE_ROW ipRow{};
        InitializeIpInterfaceEntry(&ipRow);
        ipRow.Family = fam;
        ipRow.InterfaceLuid = luid;
        if (GetIpInterfaceEntry(&ipRow) == NO_ERROR) {
            if (ipRow.ForwardingEnabled) {
                *outErr = "ip_forwarding_enabled_af=" + std::to_string(fam);
                return false;
            }
        }
    }
    PMIB_IPFORWARD_TABLE2 ft = nullptr;
    if (GetIpForwardTable2(AF_UNSPEC, &ft) != NO_ERROR || ft == nullptr) {
        *outErr = "get_ip_forward_table_failed";
        return false;
    }
    bool ok = true;
    for (ULONG i = 0; i < ft->NumEntries; ++i) {
        const MIB_IPFORWARD_ROW2& r = ft->Table[i];
        if (r.InterfaceLuid.Value == luid.Value && r.DestinationPrefix.PrefixLength == 0u) {
            *outErr = "default_route_present_af=" + std::to_string(r.DestinationPrefix.Prefix.si_family);
            ok = false;
            break;
        }
    }
    FreeMibTable(ft);
    return ok;
}

static bool run_vnet_complete_suite(const DriverSpec& spec,
                                    const std::wstring& instIdW,
                                    HANDLE* ioHandle,
                                    std::wstring* ctlPath,
                                    std::wstring* classIfacePath,
                                    std::string* outDetail) {
    HANDLE hCtl = *ioHandle;
    std::string stage = "init";
    uint64_t nextReq = 10u;
    static const uint8_t kGuestMac[6] = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x01u};
    static const uint8_t kPeerMac[6]  = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0xFEu};
    static const uint8_t kGuestIp[4]  = {192u, 0u, 2u, 2u}; /* RFC 5737 TEST-NET-1 */
    static const uint8_t kPeerIp[4]   = {192u, 0u, 2u, 1u};
    static const uint16_t kGuestPort  = 19501u;
    static const uint16_t kPeerPort   = 19500u;

    auto mark = [&](const char* s) {
        stage = s;
        trace_log(std::string("vnet:") + s);
    };
    auto fail_with = [&](const std::string& reason) -> bool {
        *outDetail = "stage=" + stage + ":" + reason;
        trace_log("vnet:FAIL:" + *outDetail);
        return false;
    };

    /* 1. PING echo */
    mark("1_ping");
    {
        const uint8_t msg[] = "pl-vnet-v3";
        PlContractHeader resp{};
        std::vector<uint8_t> pay;
        DWORD err = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++,
                                    msg, 10u, &resp, &pay, &err) ||
            pay.size() != 10u || std::memcmp(pay.data(), msg, 10u) != 0) {
            return fail_with("ping_failed_err=" + std::to_string(err));
        }
    }

    /* 2. SET_LINK_STATE + SET_IMPAIRMENT + invalid MTU rejection */
    mark("2_link_and_impairment");
    {
        uint8_t linkUp[12]{};
        linkUp[0] = 1u;
        pl_le32_write(linkUp + 4u, 1500u);
        pl_le32_write(linkUp + 8u, 1000u);
        PlContractHeader resp{};
        DWORD err = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq++,
                                    linkUp, sizeof(linkUp), &resp, nullptr, &err)) {
            return fail_with("set_link_up_failed_err=" + std::to_string(err));
        }
        uint8_t badMtu[12]{};
        badMtu[0] = 1u;
        pl_le32_write(badMtu + 4u, 67u);
        pl_le32_write(badMtu + 8u, 1000u);
        if (send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq++,
                                   badMtu, sizeof(badMtu), &resp, nullptr, &err)) {
            return fail_with("bad_mtu_67_accepted");
        }
        PlNetImpairmentPayload imp{};
        uint8_t impRaw[PL_NET_IMPAIRMENT_SIZE]{};
        pl_net_impairment_encode(&imp, impRaw, sizeof(impRaw));
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_NETWORK, PL_NET_OP_SET_IMPAIRMENT, nextReq++,
                                    impRaw, sizeof(impRaw), &resp, nullptr, &err)) {
            return fail_with("set_impairment_failed_err=" + std::to_string(err));
        }
    }

    /* 3. Resolve NetAdapterCx NET_LUID by LAA MAC & verify isolation (no default route, no forwarding) */
    mark("3_find_luid_and_isolation");
    NET_LUID luid{};
    NET_IFINDEX ifIdx = 0;
    if (!vnet_find_luid_by_mac(kGuestMac, &luid, &ifIdx, 15000)) {
        return fail_with("adapter_luid_not_found");
    }
    /* Wait for tcpip.sys IPv4 interface binding before checking forwarding or assigning IP */
    {
        bool ipIfReady = false;
        const ULONGLONG ipIfDeadline = GetTickCount64() + 15000u;
        do {
            MIB_IPINTERFACE_ROW ipIf{};
            InitializeIpInterfaceEntry(&ipIf);
            ipIf.Family = AF_INET;
            ipIf.InterfaceLuid = luid;
            if (GetIpInterfaceEntry(&ipIf) == NO_ERROR) {
                ipIfReady = true;
                break;
            }
            Sleep(200);
        } while (GetTickCount64() < ipIfDeadline);
        if (!ipIfReady) {
            return fail_with("ipv4_interface_not_bound");
        }
    }
    std::string isoErr;
    if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
        return fail_with("pre_ip_" + isoErr);
    }

    /* 4. Isolated IP 192.0.2.2/24 (no gateway) + static neighbor + guest UDP <-> broker TX/RX round-trip */
    mark("4_udp_tx_rx_roundtrip");
    {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            return fail_with("wsastartup_failed");
        }
        bool ipAdded = false;
        bool arpAdded = false;
        SOCKET sock = INVALID_SOCKET;
        MIB_UNICASTIPADDRESS_ROW ipRow{};
        MIB_IPNET_ROW2 arpRow{};

        auto cleanup_net = [&]() {
            if (sock != INVALID_SOCKET) {
                closesocket(sock);
                sock = INVALID_SOCKET;
            }
            if (arpAdded) {
                DeleteIpNetEntry2(&arpRow);
                arpAdded = false;
            }
            if (ipAdded) {
                DeleteUnicastIpAddressEntry(&ipRow);
                ipAdded = false;
            }
            WSACleanup();
        };

        InitializeUnicastIpAddressEntry(&ipRow);
        ipRow.InterfaceLuid = luid;
        ipRow.Address.Ipv4.sin_family = AF_INET;
        std::memcpy(&ipRow.Address.Ipv4.sin_addr, kGuestIp, 4u);
        ipRow.OnLinkPrefixLength = 24u;
        ipRow.DadState = IpDadStatePreferred;
        ipRow.SkipAsSource = TRUE; /* Never hijack unrelated outbound traffic on hosted runner */
        (void)DeleteUnicastIpAddressEntry(&ipRow);
        DWORD ipRc = ERROR_NOT_FOUND;
        for (int attempt = 0; attempt < 50; ++attempt) {
            ipRc = CreateUnicastIpAddressEntry(&ipRow);
            if (ipRc != ERROR_NOT_FOUND) break;
            Sleep(200);
        }
        if (ipRc != NO_ERROR && ipRc != ERROR_OBJECT_ALREADY_EXISTS) {
            cleanup_net();
            return fail_with("create_unicast_ip_failed=" + std::to_string(ipRc));
        }
        ipAdded = true;

        /* Wait until IP is preferred/usable */
        for (int i = 0; i < 30; ++i) {
            MIB_UNICASTIPADDRESS_ROW q = ipRow;
            if (GetUnicastIpAddressEntry(&q) == NO_ERROR && q.DadState == IpDadStatePreferred) {
                break;
            }
            Sleep(100);
        }

        std::memset(&arpRow, 0, sizeof(arpRow));
        arpRow.InterfaceLuid = luid;
        arpRow.Address.Ipv4.sin_family = AF_INET;
        std::memcpy(&arpRow.Address.Ipv4.sin_addr, kPeerIp, 4u);
        std::memcpy(arpRow.PhysicalAddress, kPeerMac, 6u);
        arpRow.PhysicalAddressLength = 6u;
        arpRow.State = NlnsPermanent;
        arpRow.IsRouter = FALSE;
        arpRow.IsUnreachable = FALSE;
        (void)DeleteIpNetEntry2(&arpRow);
        DWORD arpRc = ERROR_NOT_FOUND;
        for (int attempt = 0; attempt < 25; ++attempt) {
            arpRc = CreateIpNetEntry2(&arpRow);
            if (arpRc != ERROR_NOT_FOUND) break;
            Sleep(200);
        }
        if (arpRc != NO_ERROR && arpRc != ERROR_OBJECT_ALREADY_EXISTS) {
            cleanup_net();
            return fail_with("create_ip_net_entry_failed=" + std::to_string(arpRc));
        }
        arpAdded = true;

        if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
            cleanup_net();
            return fail_with("post_ip_" + isoErr);
        }

        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            cleanup_net();
            return fail_with("socket_failed=" + std::to_string(WSAGetLastError()));
        }
        sockaddr_in localAddr{};
        localAddr.sin_family = AF_INET;
        std::memcpy(&localAddr.sin_addr, kGuestIp, 4u);
        localAddr.sin_port = htons(kGuestPort);
        if (bind(sock, reinterpret_cast<const sockaddr*>(&localAddr), sizeof(localAddr)) != 0) {
            int we = WSAGetLastError();
            cleanup_net();
            return fail_with("bind_failed=" + std::to_string(we));
        }

        /* Drain stale background OS TX frames (ARP/IPv6/DHCP/mDNS) before sending */
        for (int d = 0; d < 32; ++d) {
            PlContractHeader dr{};
            std::vector<uint8_t> dp;
            DWORD derr = 0;
            if (!send_contract_frame_16k(hCtl, 1u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq++,
                                         nullptr, 0u, &dr, &dp, &derr) || dp.empty()) {
                break;
            }
        }
        for (int d = 0; d < 32; ++d) {
            uint8_t evOut[128]{};
            DWORD evBr = 0, evErr = 0;
            if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &evBr, &evErr, 20u)) {
                break;
            }
        }

        const char* kTxText = "PL-VNET-TX-ROUNDTRIP-01";
        const size_t kTxLen = std::strlen(kTxText);
        const char* kRxText = "PL-VNET-RX-ROUNDTRIP-02";
        const size_t kRxLen = std::strlen(kRxText);

        sockaddr_in peerAddr{};
        peerAddr.sin_family = AF_INET;
        std::memcpy(&peerAddr.sin_addr, kPeerIp, 4u);
        peerAddr.sin_port = htons(kPeerPort);

        /* Retry send/poll up to 3 times in case the 16-slot ring saw a burst of OS background traffic */
        bool txMatched = false;
        size_t totalTxSeen = 0u;
        bool pollWoke = false;
        for (int attempt = 0; attempt < 3 && !txMatched; ++attempt) {
            auto* pSt = pend_poll_start(hCtl, 1u, 7000u + static_cast<uint64_t>(attempt));
            int sent = sendto(sock, kTxText, static_cast<int>(kTxLen), 0,
                              reinterpret_cast<const sockaddr*>(&peerAddr), sizeof(peerAddr));
            if (sent != static_cast<int>(kTxLen)) {
                int we = WSAGetLastError();
                if (pSt) {
                    BOOL dg = FALSE; DWORD dbr = 0, de = 0;
                    CancelIoEx(hCtl, &pSt->ov);
                    pend_poll_wait_and_free(hCtl, pSt, 1000u, &dg, &dbr, &de);
                }
                cleanup_net();
                return fail_with("sendto_failed=" + std::to_string(we));
            }
            if (pSt) {
                BOOL gok = FALSE; DWORD pbr = 0, perr = 0;
                if (pend_poll_wait_and_free(hCtl, pSt, 1500u, &gok, &pbr, &perr) && gok) {
                    pollWoke = true;
                }
            }
            for (int pollIter = 0; pollIter < 40 && !txMatched; ++pollIter) {
                PlContractHeader tr{};
                std::vector<uint8_t> frame;
                DWORD terr = 0;
                if (!send_contract_frame_16k(hCtl, 1u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq++,
                                             nullptr, 0u, &tr, &frame, &terr) || frame.empty()) {
                    Sleep(25);
                    continue;
                }
                totalTxSeen++;
                if (frame.size() >= 14u + 20u + 8u + kTxLen &&
                    std::memcmp(frame.data(), kPeerMac, 6u) == 0 &&
                    frame[12] == 0x08u && frame[13] == 0x00u) {
                    const uint8_t* ip = frame.data() + 14u;
                    uint8_t ihl = static_cast<uint8_t>((ip[0] & 0x0Fu) * 4u);
                    if ((ip[0] >> 4) == 4u && ihl >= 20u && ip[9] == 17u &&
                        frame.size() >= 14u + ihl + 8u + kTxLen &&
                        std::memcmp(ip + 12u, kGuestIp, 4u) == 0 &&
                        std::memcmp(ip + 16u, kPeerIp, 4u) == 0) {
                        const uint8_t* udp = ip + ihl;
                        uint16_t sp = static_cast<uint16_t>((udp[0] << 8) | udp[1]);
                        uint16_t dp = static_cast<uint16_t>((udp[2] << 8) | udp[3]);
                        uint16_t ulen = static_cast<uint16_t>((udp[4] << 8) | udp[5]);
                        if (sp == kGuestPort && dp == kPeerPort && ulen == 8u + kTxLen &&
                            std::memcmp(udp + 8u, kTxText, kTxLen) == 0) {
                            txMatched = true;
                        }
                    }
                }
            }
        }
        if (!txMatched) {
            cleanup_net();
            return fail_with("tx_udp_not_received_by_broker_seen=" + std::to_string(totalTxSeen) +
                             "_pollWoke=" + std::to_string(pollWoke ? 1 : 0));
        }

        /* Craft Ethernet + IPv4 + UDP reply and inject via PL_NET_OP_FRAME_RX */
        const uint16_t udpLen = static_cast<uint16_t>(8u + kRxLen);
        const uint16_t ipLen = static_cast<uint16_t>(20u + udpLen);
        std::vector<uint8_t> rxFrame(14u + ipLen, 0u);
        std::memcpy(rxFrame.data() + 0u, kGuestMac, 6u);
        std::memcpy(rxFrame.data() + 6u, kPeerMac, 6u);
        rxFrame[12] = 0x08u;
        rxFrame[13] = 0x00u;

        uint8_t* ip = rxFrame.data() + 14u;
        ip[0] = 0x45u;
        ip[2] = static_cast<uint8_t>(ipLen >> 8);
        ip[3] = static_cast<uint8_t>(ipLen & 0xFFu);
        ip[4] = 0x12u; ip[5] = 0x34u;
        ip[8] = 64u;
        ip[9] = 17u; /* UDP */
        std::memcpy(ip + 12u, kPeerIp, 4u);
        std::memcpy(ip + 16u, kGuestIp, 4u);
        uint16_t ipCsum = vnet_inet_checksum(ip, 20u);
        ip[10] = static_cast<uint8_t>(ipCsum >> 8);
        ip[11] = static_cast<uint8_t>(ipCsum & 0xFFu);

        uint8_t* udp = ip + 20u;
        udp[0] = static_cast<uint8_t>(kPeerPort >> 8);
        udp[1] = static_cast<uint8_t>(kPeerPort & 0xFFu);
        udp[2] = static_cast<uint8_t>(kGuestPort >> 8);
        udp[3] = static_cast<uint8_t>(kGuestPort & 0xFFu);
        udp[4] = static_cast<uint8_t>(udpLen >> 8);
        udp[5] = static_cast<uint8_t>(udpLen & 0xFFu);
        std::memcpy(udp + 8u, kRxText, kRxLen);
        uint16_t udpCsum = vnet_udp_checksum(kPeerIp, kGuestIp, udp, udpLen);
        udp[6] = static_cast<uint8_t>(udpCsum >> 8);
        udp[7] = static_cast<uint8_t>(udpCsum & 0xFFu);

        PlContractHeader rr{};
        DWORD rerr = 0;
        if (!send_contract_frame_16k(hCtl, 1u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_RX, nextReq++,
                                     rxFrame.data(), rxFrame.size(), &rr, nullptr, &rerr)) {
            cleanup_net();
            return fail_with("inject_rx_failed_err=" + std::to_string(rerr));
        }

        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        timeval tv{};
        tv.tv_sec = 3;
        tv.tv_usec = 0;
        int sr = select(0, &rfds, nullptr, nullptr, &tv);
        if (sr <= 0) {
            int we = (sr == 0) ? 0 : WSAGetLastError();
            cleanup_net();
            return fail_with("rx_udp_timeout_sr=" + std::to_string(sr) + "_err=" + std::to_string(we));
        }
        char rxBuf[128]{};
        sockaddr_in fromAddr{};
        int fromLen = static_cast<int>(sizeof(fromAddr));
        int recvd = recvfrom(sock, rxBuf, static_cast<int>(sizeof(rxBuf)), 0,
                             reinterpret_cast<sockaddr*>(&fromAddr), &fromLen);
        if (recvd != static_cast<int>(kRxLen) ||
            std::memcmp(rxBuf, kRxText, kRxLen) != 0 ||
            std::memcmp(&fromAddr.sin_addr, kPeerIp, 4u) != 0 ||
            ntohs(fromAddr.sin_port) != kPeerPort) {
            cleanup_net();
            return fail_with("rx_udp_payload_mismatch_len=" + std::to_string(recvd));
        }

        cleanup_net();
    }

    /* 5. IOCTL_PL_POLL_EVENT cancellation (CancelIoEx, IOCTL_PL_CANCEL_ALL, PL_OP_CANCEL), EvtFileCleanup & FAULT_INJECT */
    mark("5_poll_cancel_cleanup");
    {
        /* Drop link briefly so OS background traffic cannot wake our idle poll-cancel tests */
        uint8_t linkDown[12]{};
        linkDown[0] = 0u;
        pl_le32_write(linkDown + 4u, 1500u);
        pl_le32_write(linkDown + 8u, 1000u);
        PlContractHeader cResp{};
        DWORD cErr = 0;
        (void)send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq++,
                                     linkDown, sizeof(linkDown), &cResp, nullptr, &cErr);
        for (int d = 0; d < 40; ++d) {
            uint8_t evOut[128]{};
            DWORD evBr = 0, evErr = 0;
            if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &evBr, &evErr, 20u)) {
                break;
            }
        }

        BOOL gok = FALSE; DWORD br = 0, gerr = 0;
        auto* pSt = pend_poll_start(hCtl, 1u, 7101u);
        if (!pSt) return fail_with("poll_cancelioex_pend_failed");
        CancelIoEx(hCtl, &pSt->ov);
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_cancelioex_unexpected=" + std::to_string(gerr));
        }

        pSt = pend_poll_start(hCtl, 1u, 7102u);
        if (!pSt) return fail_with("poll_cancelall_pend_failed");
        uint8_t caOut[64]{};
        DWORD caBr = 0, caErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_CANCEL_ALL, nullptr, 0, caOut, sizeof(caOut), &caBr, &caErr)) {
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &gok, &br, &gerr);
            return fail_with("cancel_all_ioctl_failed=" + std::to_string(caErr));
        }
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_cancelall_unexpected=" + std::to_string(gerr));
        }

        pSt = pend_poll_start(hCtl, 1u, 7103u);
        if (!pSt) return fail_with("poll_opcancel_pend_failed");
        PlCancelPayload cp{7103u};
        uint8_t cpRaw[PL_CANCEL_PAYLOAD_SIZE]{};
        pl_cancel_encode(&cp, cpRaw, sizeof(cpRaw));
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++,
                                    cpRaw, sizeof(cpRaw), &cResp, nullptr, &cErr)) {
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &gok, &br, &gerr);
            return fail_with("op_cancel_failed=" + std::to_string(cErr));
        }
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_opcancel_unexpected=" + std::to_string(gerr));
        }

        /* Secondary handle EvtFileCleanup */
        HANDLE hCtl2 = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (hCtl2 == INVALID_HANDLE_VALUE) return fail_with("open_ctl2_failed=" + std::to_string(GetLastError()));
        auto* pSt2 = pend_poll_start(hCtl2, 2u, 7104u);
        if (pSt2) Sleep(40);
        CloseHandle(hCtl2);
        if (pSt2) pend_poll_wait_and_free(hCtl2, pSt2, 3000u, &gok, &br, &gerr);

        /* Restore link up */
        linkDown[0] = 1u;
        (void)send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq++,
                                     linkDown, sizeof(linkDown), &cResp, nullptr, &cErr);
    }

    /* 6. Surprise removal via PL_OP_DEVICE_REMOVE + clean devnode restart */
    mark("6_surprise_remove");
    {
        auto* pStRem = pend_poll_start(hCtl, 1u, 7200u);
        PlDeviceRemoveReq remReq{1u, PL_DEVICE_REMOVE_FLAG_SURPRISE, 0u};
        uint8_t remRaw[PL_DEVICE_REMOVE_SIZE]{};
        pl_device_remove_encode(&remReq, remRaw, sizeof(remRaw));
        PlContractHeader remResp{};
        DWORD remErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, nextReq++,
                                    remRaw, sizeof(remRaw), &remResp, nullptr, &remErr)) {
            if (pStRem) {
                BOOL dg = FALSE; DWORD dbr = 0, de = 0;
                CancelIoEx(hCtl, &pStRem->ov);
                pend_poll_wait_and_free(hCtl, pStRem, 1000u, &dg, &dbr, &de);
            }
            return fail_with("device_remove_failed_err=" + std::to_string(remErr));
        }
        if (pStRem) {
            BOOL gok = FALSE; DWORD pbr = 0, perr = 0;
            (void)pend_poll_wait_and_free(hCtl, pStRem, 3000u, &gok, &pbr, &perr);
        }
        CloseHandle(hCtl);
        *ioHandle = INVALID_HANDLE_VALUE;

        Sleep(500);
        mark("6_restart");
        if (!restart_devnode_if_needed(spec.hwId, 20000)) {
            return fail_with("post_surprise_restart_failed");
        }
        HANDLE hNew = INVALID_HANDLE_VALUE;
        for (int i = 0; i < 40 && hNew == INVALID_HANDLE_VALUE; ++i) {
            hNew = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (hNew == INVALID_HANDLE_VALUE) Sleep(250);
        }
        if (hNew == INVALID_HANDLE_VALUE) {
            return fail_with("post_surprise_open_ctl_failed=" + std::to_string(GetLastError()));
        }
        *ioHandle = hNew;
        *classIfacePath = find_interface_for_instance(PL_GUID_DEVINTERFACE_NET, instIdW.c_str());

        PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                          PL_CONTRACT_MAX_PAYLOAD, spec.expectedFidelity,
                          PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
        uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
        pl_hello_encode(&hp, hBody, sizeof(hBody));
        PlContractHeader h2Resp{};
        DWORD h2Err = 0;
        if (!send_contract_frame_ex(hNew, true, 3u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
                                    hBody, sizeof(hBody), &h2Resp, nullptr, &h2Err)) {
            return fail_with("post_surprise_hello_failed=" + std::to_string(h2Err));
        }
    }

    *outDetail = "udp_tx_rx_roundtrip_192.0.2.2_no_default_route_no_forwarding_poll_cancel_cleanup_surprise_remove_ok";
    return true;
}

static int cmd_vnet_bridge(const DriverSpec& spec, DWORD durationMs, const wchar_t* stopFile) {
    static const uint8_t kGuestMac[6] = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0x01u};
    static const uint8_t kPeerMac[6]  = {0x02u, 0x50u, 0x4Cu, 0x00u, 0x00u, 0xFEu};
    static const uint8_t kGuestIp[4]  = {192u, 0u, 2u, 2u}; /* RFC 5737 TEST-NET-1 */
    static const uint8_t kPeerIp[4]   = {192u, 0u, 2u, 1u};
    static const uint16_t kPeerPort   = 19101u;

    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    if (!find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW)) {
        std::fwprintf(stderr, L"vnet-bridge: devnode not found\n");
        return 1;
    }
    SetupDiDestroyDeviceInfoList(hInfo);

    std::wstring ctlPath = spec.ctlSymlink ? std::wstring(spec.ctlSymlink) : std::wstring();
    if (ctlPath.empty() && spec.ctlIfaceGuid) {
        ctlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
    }
    if (ctlPath.empty()) {
        std::fwprintf(stderr, L"vnet-bridge: control path not found\n");
        return 1;
    }

    HANDLE hCtl = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40 && hCtl == INVALID_HANDLE_VALUE; ++i) {
        hCtl = CreateFileW(ctlPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
        if (hCtl == INVALID_HANDLE_VALUE) Sleep(200);
    }
    if (hCtl == INVALID_HANDLE_VALUE) {
        std::fwprintf(stderr, L"vnet-bridge: open failed err=%lu\n", GetLastError());
        return 1;
    }

    uint64_t nextReq = 1u;
    PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                      PL_CONTRACT_MAX_PAYLOAD, spec.expectedFidelity,
                      PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
    uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, hBody, sizeof(hBody));
    PlContractHeader hResp{};
    DWORD err = 0;
    if (!send_contract_frame_ex(hCtl, true, 10u, PL_FAMILY_CONTROL, PL_OP_HELLO, nextReq++,
                                hBody, sizeof(hBody), &hResp, nullptr, &err)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-bridge: HELLO failed err=%lu\n", err);
        return 1;
    }

    uint8_t linkUp[12]{};
    linkUp[0] = 1u;
    pl_le32_write(linkUp + 4u, 1500u);
    pl_le32_write(linkUp + 8u, 1000u);
    if (!send_contract_frame_ex(hCtl, true, 10u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq++,
                                linkUp, sizeof(linkUp), &hResp, nullptr, &err)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-bridge: SET_LINK_STATE up failed err=%lu\n", err);
        return 1;
    }

    NET_LUID luid{};
    NET_IFINDEX ifIdx = 0;
    if (!vnet_find_luid_by_mac(kGuestMac, &luid, &ifIdx, 15000)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-bridge: adapter LUID not found\n");
        return 1;
    }
    bool ipIfReady = false;
    const ULONGLONG ipIfDeadline = GetTickCount64() + 15000u;
    do {
        MIB_IPINTERFACE_ROW ipIf{};
        InitializeIpInterfaceEntry(&ipIf);
        ipIf.Family = AF_INET;
        ipIf.InterfaceLuid = luid;
        if (GetIpInterfaceEntry(&ipIf) == NO_ERROR) {
            ipIfReady = true;
            break;
        }
        Sleep(200);
    } while (GetTickCount64() < ipIfDeadline);
    if (!ipIfReady) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-bridge: IPv4 interface not bound\n");
        return 1;
    }

    std::string isoErr;
    if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-bridge: pre-IP isolation check failed: %hs\n", isoErr.c_str());
        return 1;
    }

    bool ipAdded = false;
    bool arpAdded = false;
    MIB_UNICASTIPADDRESS_ROW ipRow{};
    MIB_IPNET_ROW2 arpRow{};
    auto cleanup = [&]() {
        if (arpAdded) {
            (void)DeleteIpNetEntry2(&arpRow);
            arpAdded = false;
        }
        if (ipAdded) {
            (void)DeleteUnicastIpAddressEntry(&ipRow);
            ipAdded = false;
        }
        CloseHandle(hCtl);
    };

    InitializeUnicastIpAddressEntry(&ipRow);
    ipRow.InterfaceLuid = luid;
    ipRow.Address.Ipv4.sin_family = AF_INET;
    std::memcpy(&ipRow.Address.Ipv4.sin_addr, kGuestIp, 4u);
    ipRow.OnLinkPrefixLength = 24u;
    ipRow.DadState = IpDadStatePreferred;
    ipRow.SkipAsSource = TRUE;
    (void)DeleteUnicastIpAddressEntry(&ipRow);
    DWORD ipRc = ERROR_NOT_FOUND;
    for (int attempt = 0; attempt < 50; ++attempt) {
        ipRc = CreateUnicastIpAddressEntry(&ipRow);
        if (ipRc != ERROR_NOT_FOUND) break;
        Sleep(200);
    }
    if (ipRc != NO_ERROR && ipRc != ERROR_OBJECT_ALREADY_EXISTS) {
        cleanup();
        std::fwprintf(stderr, L"vnet-bridge: CreateUnicastIpAddressEntry failed err=%lu\n", ipRc);
        return 1;
    }
    ipAdded = true;

    for (int i = 0; i < 30; ++i) {
        MIB_UNICASTIPADDRESS_ROW q = ipRow;
        if (GetUnicastIpAddressEntry(&q) == NO_ERROR && q.DadState == IpDadStatePreferred) {
            break;
        }
        Sleep(100);
    }

    std::memset(&arpRow, 0, sizeof(arpRow));
    arpRow.InterfaceLuid = luid;
    arpRow.Address.Ipv4.sin_family = AF_INET;
    std::memcpy(&arpRow.Address.Ipv4.sin_addr, kPeerIp, 4u);
    std::memcpy(arpRow.PhysicalAddress, kPeerMac, 6u);
    arpRow.PhysicalAddressLength = 6u;
    arpRow.State = NlnsPermanent;
    arpRow.IsRouter = FALSE;
    arpRow.IsUnreachable = FALSE;
    (void)DeleteIpNetEntry2(&arpRow);
    DWORD arpRc = ERROR_NOT_FOUND;
    for (int attempt = 0; attempt < 25; ++attempt) {
        arpRc = CreateIpNetEntry2(&arpRow);
        if (arpRc != ERROR_NOT_FOUND) break;
        Sleep(200);
    }
    if (arpRc != NO_ERROR && arpRc != ERROR_OBJECT_ALREADY_EXISTS) {
        cleanup();
        std::fwprintf(stderr, L"vnet-bridge: CreateIpNetEntry2 failed err=%lu\n", arpRc);
        return 1;
    }
    arpAdded = true;

    if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
        cleanup();
        std::fwprintf(stderr, L"vnet-bridge: post-IP isolation check failed: %hs\n", isoErr.c_str());
        return 1;
    }

    /* Drain stale background OS TX frames and events before advertising ready */
    for (int d = 0; d < 64; ++d) {
        PlContractHeader dr{};
        std::vector<uint8_t> dp;
        DWORD derr = 0;
        if (!send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq++,
                                     nullptr, 0u, &dr, &dp, &derr) || dp.empty()) {
            break;
        }
    }
    for (int d = 0; d < 64; ++d) {
        uint8_t evOut[128]{};
        DWORD evBr = 0, evErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &evBr, &evErr, 10u)) {
            break;
        }
    }

    std::printf("VNET_BRIDGE_READY IFINDEX=%lu GUEST_IP=192.0.2.2 PEER_IP=192.0.2.1 PEER_PORT=%u\n",
                static_cast<unsigned long>(ifIdx), static_cast<unsigned>(kPeerPort));
    std::fflush(stdout);

    uint64_t echoedCount = 0u;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationMs);
    while (GetTickCount64() < deadline) {
        if (stopFile && *stopFile && GetFileAttributesW(stopFile) != INVALID_FILE_ATTRIBUTES) {
            break;
        }
        bool gotAny = false;
        for (int burst = 0; burst < 16; ++burst) {
            PlContractHeader tr{};
            std::vector<uint8_t> frame;
            DWORD terr = 0;
            if (!send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq++,
                                         nullptr, 0u, &tr, &frame, &terr) || frame.empty()) {
                break;
            }
            gotAny = true;
            if (frame.size() < 14u + 20u + 8u) continue;
            if (std::memcmp(frame.data(), kPeerMac, 6u) != 0) continue;
            if (frame[12] != 0x08u || frame[13] != 0x00u) continue;
            const uint8_t* ip = frame.data() + 14u;
            if ((ip[0] >> 4) != 4u) continue;
            uint8_t ihl = static_cast<uint8_t>((ip[0] & 0x0Fu) * 4u);
            if (ihl < 20u || ip[9] != 17u) continue;
            if (frame.size() < 14u + static_cast<size_t>(ihl) + 8u) continue;
            if (std::memcmp(ip + 12u, kGuestIp, 4u) != 0) continue;
            if (std::memcmp(ip + 16u, kPeerIp, 4u) != 0) continue;
            const uint8_t* udp = ip + ihl;
            uint16_t srcPort = static_cast<uint16_t>((static_cast<uint16_t>(udp[0]) << 8) | udp[1]);
            uint16_t dstPort = static_cast<uint16_t>((static_cast<uint16_t>(udp[2]) << 8) | udp[3]);
            uint16_t udpLen = static_cast<uint16_t>((static_cast<uint16_t>(udp[4]) << 8) | udp[5]);
            if (dstPort != kPeerPort || udpLen < 8u) continue;
            size_t payloadLen = static_cast<size_t>(udpLen - 8u);
            if (payloadLen > 1472u) continue;
            if (frame.size() < 14u + static_cast<size_t>(ihl) + static_cast<size_t>(udpLen)) continue;

            const uint16_t replyIpLen = static_cast<uint16_t>(20u + udpLen);
            std::vector<uint8_t> rxFrame(14u + static_cast<size_t>(replyIpLen), 0u);
            std::memcpy(rxFrame.data() + 0u, kGuestMac, 6u);
            std::memcpy(rxFrame.data() + 6u, kPeerMac, 6u);
            rxFrame[12] = 0x08u;
            rxFrame[13] = 0x00u;

            uint8_t* rip = rxFrame.data() + 14u;
            rip[0] = 0x45u;
            rip[2] = static_cast<uint8_t>(replyIpLen >> 8);
            rip[3] = static_cast<uint8_t>(replyIpLen & 0xFFu);
            rip[4] = static_cast<uint8_t>((echoedCount >> 8) & 0xFFu);
            rip[5] = static_cast<uint8_t>(echoedCount & 0xFFu);
            rip[8] = 64u;
            rip[9] = 17u;
            std::memcpy(rip + 12u, kPeerIp, 4u);
            std::memcpy(rip + 16u, kGuestIp, 4u);
            uint16_t ipCsum = vnet_inet_checksum(rip, 20u);
            rip[10] = static_cast<uint8_t>(ipCsum >> 8);
            rip[11] = static_cast<uint8_t>(ipCsum & 0xFFu);

            uint8_t* rudp = rip + 20u;
            rudp[0] = static_cast<uint8_t>(kPeerPort >> 8);
            rudp[1] = static_cast<uint8_t>(kPeerPort & 0xFFu);
            rudp[2] = static_cast<uint8_t>(srcPort >> 8);
            rudp[3] = static_cast<uint8_t>(srcPort & 0xFFu);
            rudp[4] = static_cast<uint8_t>(udpLen >> 8);
            rudp[5] = static_cast<uint8_t>(udpLen & 0xFFu);
            if (payloadLen > 0u) {
                std::memcpy(rudp + 8u, udp + 8u, payloadLen);
            }
            uint16_t udpCsum = vnet_udp_checksum(kPeerIp, kGuestIp, rudp, udpLen);
            rudp[6] = static_cast<uint8_t>(udpCsum >> 8);
            rudp[7] = static_cast<uint8_t>(udpCsum & 0xFFu);

            PlContractHeader rr{};
            DWORD rerr = 0;
            if (send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_RX, nextReq++,
                                        rxFrame.data(), rxFrame.size(), &rr, nullptr, &rerr)) {
                ++echoedCount;
            }
        }
        if (!gotAny) {
            Sleep(2);
        }
    }

    cleanup();
    std::printf("VNET_BRIDGE_DONE echoed=%llu\n", static_cast<unsigned long long>(echoedCount));
    std::fflush(stdout);
    return 0;
}

static bool parse_ipv4_w(const wchar_t* s, uint8_t out[4]) {
    if (!s || !*s) return false;
    unsigned a = 0, b = 0, c = 0, d = 0;
    wchar_t tail = 0;
    if (swscanf_s(s, L"%u.%u.%u.%u%lc", &a, &b, &c, &d, &tail, 1u) != 4) return false;
    if (a > 255u || b > 255u || c > 255u || d > 255u) return false;
    out[0] = static_cast<uint8_t>(a);
    out[1] = static_cast<uint8_t>(b);
    out[2] = static_cast<uint8_t>(c);
    out[3] = static_cast<uint8_t>(d);
    return true;
}

static bool parse_mac_w(const wchar_t* s, uint8_t out[6]) {
    if (!s || !*s) return false;
    unsigned v[6]{};
    wchar_t tail = 0;
    if (swscanf_s(s, L"%x:%x:%x:%x:%x:%x%lc", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &tail, 1u) != 6 &&
        swscanf_s(s, L"%x-%x-%x-%x-%x-%x%lc", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &tail, 1u) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        if (v[i] > 0xFFu) return false;
        out[i] = static_cast<uint8_t>(v[i]);
    }
    return true;
}

static bool mac_is_local_unicast(const uint8_t mac[6]) {
    if ((mac[0] & 0x01u) != 0u) return false;
    if ((mac[0] & 0x02u) == 0u) return false;
    if (mac[0] == 0x02u && mac[1] == 0u && mac[2] == 0u &&
        mac[3] == 0u && mac[4] == 0u && mac[5] == 0u) {
        return false;
    }
    return true;
}

static bool tcp_send_all(SOCKET s, const uint8_t* data, size_t len) {
    size_t sentTotal = 0u;
    while (sentTotal < len) {
        int n = ::send(s, reinterpret_cast<const char*>(data + sentTotal),
                       static_cast<int>(len - sentTotal), 0);
        if (n <= 0) return false;
        sentTotal += static_cast<size_t>(n);
    }
    return true;
}

static bool tcp_recv_exact(SOCKET s, uint8_t* dst, size_t len, const std::atomic<bool>& stopFlag) {
    size_t gotTotal = 0u;
    while (gotTotal < len) {
        if (stopFlag.load()) return false;
        fd_set rfds{};
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100000; /* 100 ms */
        int sr = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (sr == 0) continue;
        if (sr < 0) return false;
        int n = ::recv(s, reinterpret_cast<char*>(dst + gotTotal),
                       static_cast<int>(len - gotTotal), 0);
        if (n <= 0) return false;
        gotTotal += static_cast<size_t>(n);
    }
    return true;
}

static int cmd_vnet_wire_bridge(const DriverSpec& spec,
                                const wchar_t* guestIpW,
                                const wchar_t* macW,
                                const wchar_t* wireHostW,
                                uint16_t wirePort,
                                DWORD durationMs,
                                const wchar_t* stopFile,
                                bool keepIp) {
    uint8_t guestIp[4]{};
    uint8_t mac[6]{};
    if (!parse_ipv4_w(guestIpW, guestIp) || guestIp[0] != 192u || guestIp[1] != 0u || guestIp[2] != 2u ||
        guestIp[3] == 0u || guestIp[3] == 255u) {
        std::fwprintf(stderr, L"vnet-wire-bridge: --guest-ip must be RFC 5737 192.0.2.1..254\n");
        return 2;
    }
    if (!parse_mac_w(macW, mac) || !mac_is_local_unicast(mac)) {
        std::fwprintf(stderr, L"vnet-wire-bridge: --mac must be a valid locally administered unicast MAC\n");
        return 2;
    }
    if (!wireHostW || !*wireHostW || wirePort == 0u) {
        std::fwprintf(stderr, L"vnet-wire-bridge: --wire-host and --wire-port (1..65535) are required\n");
        return 2;
    }

    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    if (!find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW)) {
        std::fwprintf(stderr, L"vnet-wire-bridge: devnode not found\n");
        return 1;
    }
    SetupDiDestroyDeviceInfoList(hInfo);

    std::wstring ctlPath = spec.ctlSymlink ? std::wstring(spec.ctlSymlink) : std::wstring();
    if (ctlPath.empty() && spec.ctlIfaceGuid) {
        ctlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
    }
    if (ctlPath.empty()) {
        std::fwprintf(stderr, L"vnet-wire-bridge: control path not found\n");
        return 1;
    }

    HANDLE hCtl = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 40 && hCtl == INVALID_HANDLE_VALUE; ++i) {
        hCtl = CreateFileW(ctlPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
        if (hCtl == INVALID_HANDLE_VALUE) Sleep(200);
    }
    if (hCtl == INVALID_HANDLE_VALUE) {
        std::fwprintf(stderr, L"vnet-wire-bridge: open failed err=%lu\n", GetLastError());
        return 1;
    }

    std::atomic<uint64_t> nextReq{1u};
    PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                      PL_CONTRACT_MAX_PAYLOAD, spec.expectedFidelity,
                      PL_CCAP_NETWORK | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
    uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, hBody, sizeof(hBody));
    PlContractHeader hResp{};
    DWORD err = 0;
    if (!send_contract_frame_ex(hCtl, true, 10u, PL_FAMILY_CONTROL, PL_OP_HELLO, nextReq.fetch_add(1u),
                                hBody, sizeof(hBody), &hResp, nullptr, &err)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-wire-bridge: HELLO failed err=%lu\n", err);
        return 1;
    }

    uint8_t linkUp[12]{};
    linkUp[0] = 1u;
    pl_le32_write(linkUp + 4u, 1500u);
    pl_le32_write(linkUp + 8u, 1000u);
    if (!send_contract_frame_ex(hCtl, true, 10u, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, nextReq.fetch_add(1u),
                                linkUp, sizeof(linkUp), &hResp, nullptr, &err)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-wire-bridge: SET_LINK_STATE up failed err=%lu\n", err);
        return 1;
    }

    NET_LUID luid{};
    NET_IFINDEX ifIdx = 0;
    if (!vnet_find_luid_by_mac(mac, &luid, &ifIdx, 20000)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-wire-bridge: adapter LUID not found for MAC %ls\n", macW);
        return 1;
    }

    bool ipIfReady = false;
    const ULONGLONG ipIfDeadline = GetTickCount64() + 15000u;
    do {
        MIB_IPINTERFACE_ROW ipIf{};
        InitializeIpInterfaceEntry(&ipIf);
        ipIf.Family = AF_INET;
        ipIf.InterfaceLuid = luid;
        if (GetIpInterfaceEntry(&ipIf) == NO_ERROR) {
            ipIfReady = true;
            break;
        }
        Sleep(200);
    } while (GetTickCount64() < ipIfDeadline);
    if (!ipIfReady) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-wire-bridge: IPv4 interface not bound\n");
        return 1;
    }

    std::string isoErr;
    if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
        CloseHandle(hCtl);
        std::fwprintf(stderr, L"vnet-wire-bridge: pre-IP isolation check failed: %hs\n", isoErr.c_str());
        return 1;
    }

    bool ipAdded = false;
    bool wsaStarted = false;
    SOCKET wireSock = INVALID_SOCKET;
    MIB_UNICASTIPADDRESS_ROW ipRow{};
    auto cleanup = [&]() {
        if (wireSock != INVALID_SOCKET) {
            shutdown(wireSock, SD_BOTH);
            closesocket(wireSock);
            wireSock = INVALID_SOCKET;
        }
        if (wsaStarted) {
            WSACleanup();
            wsaStarted = false;
        }
        if (ipAdded && !keepIp) {
            (void)DeleteUnicastIpAddressEntry(&ipRow);
            ipAdded = false;
        }
        CloseHandle(hCtl);
    };

    /* Isolated RFC 5737 /24 address with NO default gateway and NO static ARP entry. */
    InitializeUnicastIpAddressEntry(&ipRow);
    ipRow.InterfaceLuid = luid;
    ipRow.Address.Ipv4.sin_family = AF_INET;
    std::memcpy(&ipRow.Address.Ipv4.sin_addr, guestIp, 4u);
    ipRow.OnLinkPrefixLength = 24u;
    ipRow.SkipAsSource = TRUE;

    MIB_UNICASTIPADDRESS_ROW existing = ipRow;
    const bool alreadyPreferred =
        (GetUnicastIpAddressEntry(&existing) == NO_ERROR && existing.DadState == IpDadStatePreferred);
    if (alreadyPreferred) {
        ipAdded = true;
    } else {
        (void)DeleteUnicastIpAddressEntry(&ipRow);
        DWORD ipRc = ERROR_NOT_FOUND;
        for (int attempt = 0; attempt < 50; ++attempt) {
            ipRc = CreateUnicastIpAddressEntry(&ipRow);
            if (ipRc != ERROR_NOT_FOUND) break;
            Sleep(200);
        }
        if (ipRc != NO_ERROR && ipRc != ERROR_OBJECT_ALREADY_EXISTS) {
            cleanup();
            std::fwprintf(stderr, L"vnet-wire-bridge: CreateUnicastIpAddressEntry failed err=%lu\n", ipRc);
            return 1;
        }
        ipAdded = true;

        for (int i = 0; i < 80; ++i) {
            MIB_UNICASTIPADDRESS_ROW q = ipRow;
            if (GetUnicastIpAddressEntry(&q) == NO_ERROR && q.DadState == IpDadStatePreferred) {
                break;
            }
            Sleep(100);
        }

        /* Let RFC 5227 ACD probes / gratuitous ARP announcements settle before attaching the wire. */
        const ULONGLONG acdStart = GetTickCount64();
        ULONGLONG lastArpTick = acdStart;
        while ((GetTickCount64() - lastArpTick) < 2500u && (GetTickCount64() - acdStart) < 8000u) {
            if (stopFile && *stopFile && GetFileAttributesW(stopFile) != INVALID_FILE_ATTRIBUTES) {
                break;
            }
            bool gotAny = false;
            for (int d = 0; d < 64; ++d) {
                PlContractHeader dr{};
                std::vector<uint8_t> dp;
                DWORD derr = 0;
                if (!send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq.fetch_add(1u),
                                             nullptr, 0u, &dr, &dp, &derr) || dp.empty()) {
                    break;
                }
                gotAny = true;
                if (dp.size() >= 14u && dp[12] == 0x08u && dp[13] == 0x06u) {
                    lastArpTick = GetTickCount64();
                }
            }
            if (!gotAny) {
                Sleep(50);
            }
        }
    }

    if (!vnet_check_no_default_route_or_forwarding(luid, &isoErr)) {
        cleanup();
        std::fwprintf(stderr, L"vnet-wire-bridge: post-IP isolation check failed: %hs\n", isoErr.c_str());
        return 1;
    }

    /* Drain stale background OS TX frames before attaching the wire. */
    for (int d = 0; d < 64; ++d) {
        PlContractHeader dr{};
        std::vector<uint8_t> dp;
        DWORD derr = 0;
        if (!send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX, nextReq.fetch_add(1u),
                                     nullptr, 0u, &dr, &dp, &derr) || dp.empty()) {
            break;
        }
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        cleanup();
        std::fwprintf(stderr, L"vnet-wire-bridge: WSAStartup failed\n");
        return 1;
    }
    wsaStarted = true;

    std::string wireHost = utf8_from_wide(wireHostW);
    std::string wirePortStr = std::to_string(wirePort);
    const ULONGLONG connDeadline = GetTickCount64() + 30000u;
    while (GetTickCount64() < connDeadline && wireSock == INVALID_SOCKET) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(wireHost.c_str(), wirePortStr.c_str(), &hints, &res) == 0 && res) {
            SOCKET cand = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
            if (cand != INVALID_SOCKET) {
                if (::connect(cand, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0) {
                    int one = 1;
                    (void)setsockopt(cand, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
                    wireSock = cand;
                } else {
                    closesocket(cand);
                }
            }
            freeaddrinfo(res);
        }
        if (wireSock == INVALID_SOCKET) Sleep(250);
    }
    if (wireSock == INVALID_SOCKET) {
        cleanup();
        std::fwprintf(stderr, L"vnet-wire-bridge: failed to connect to wire %ls:%u\n", wireHostW, static_cast<unsigned>(wirePort));
        return 1;
    }

    (void)SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    std::printf("VNET_WIRE_BRIDGE_READY IFINDEX=%lu GUEST_IP=%ls MAC=%ls WIRE=%ls:%u\n",
                static_cast<unsigned long>(ifIdx), guestIpW, macW, wireHostW, static_cast<unsigned>(wirePort));
    std::fflush(stdout);

    std::mutex ctlMtx;
    std::atomic<bool> stopFlag{false};
    std::atomic<uint64_t> txForwarded{0u};
    std::atomic<uint64_t> rxInjected{0u};
    std::atomic<uint64_t> rxBusyRetries{0u};
    std::atomic<uint64_t> rxDropped{0u};
    std::atomic<DWORD> rxLastErr{0u};
    uint64_t txIoctlErrors = 0u;
    DWORD txLastErr = 0u;
    uint64_t txSizeDropped = 0u;
    uint64_t txMaxBatch = 0u;
    uint64_t txMaxLoopGapMs = 0u;
    uint64_t tcpSendMaxMs = 0u;

    std::thread rxThread([&]() {
        std::vector<uint8_t> frameBuf(1518u, 0u);
        while (!stopFlag.load()) {
            uint8_t hdr[4]{};
            if (!tcp_recv_exact(wireSock, hdr, 4u, stopFlag)) {
                stopFlag.store(true);
                break;
            }
            uint32_t flen = (static_cast<uint32_t>(hdr[0]) << 24) |
                            (static_cast<uint32_t>(hdr[1]) << 16) |
                            (static_cast<uint32_t>(hdr[2]) << 8) |
                            static_cast<uint32_t>(hdr[3]);
            if (flen < 14u || flen > 1518u) {
                stopFlag.store(true);
                break;
            }
            if (!tcp_recv_exact(wireSock, frameBuf.data(), flen, stopFlag)) {
                stopFlag.store(true);
                break;
            }
            PlContractHeader rr{};
            DWORD rerr = 0;
            bool injected = false;
            for (int attempt = 0; attempt < 200; ++attempt) {
                {
                    std::lock_guard<std::mutex> lk(ctlMtx);
                    injected = send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_RX,
                                                       nextReq.fetch_add(1u), frameBuf.data(), flen,
                                                       &rr, nullptr, &rerr);
                }
                if (injected || rerr != static_cast<DWORD>(PL_CSTATUS_BUSY) || stopFlag.load()) {
                    break;
                }
                rxBusyRetries.fetch_add(1u);
                Sleep(1);
            }
            if (injected) {
                rxInjected.fetch_add(1u);
            } else {
                rxLastErr.store(rerr);
                rxDropped.fetch_add(1u);
            }
        }
    });

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationMs);
    ULONGLONG lastLoopTick = GetTickCount64();
    std::vector<uint8_t> wirePkt;
    wirePkt.reserve(4u + 1518u);
    while (!stopFlag.load() && GetTickCount64() < deadline) {
        const ULONGLONG nowTick = GetTickCount64();
        const uint64_t loopGapMs = static_cast<uint64_t>(nowTick - lastLoopTick);
        if (loopGapMs > txMaxLoopGapMs) txMaxLoopGapMs = loopGapMs;
        lastLoopTick = nowTick;

        if (stopFile && *stopFile && GetFileAttributesW(stopFile) != INVALID_FILE_ATTRIBUTES) {
            break;
        }
        std::vector<std::vector<uint8_t>> batch;
        batch.reserve(64u);
        {
            std::lock_guard<std::mutex> lk(ctlMtx);
            for (int burst = 0; burst < 64; ++burst) {
                PlContractHeader tr{};
                std::vector<uint8_t> frame;
                DWORD terr = 0;
                if (!send_contract_frame_16k(hCtl, 10u, PL_FAMILY_NETWORK, PL_NET_OP_FRAME_TX,
                                             nextReq.fetch_add(1u), nullptr, 0u, &tr, &frame, &terr)) {
                    if (terr != 0u) {
                        ++txIoctlErrors;
                        txLastErr = terr;
                    }
                    break;
                }
                if (frame.empty()) {
                    break;
                }
                if (frame.size() >= 14u && frame.size() <= 1518u) {
                    batch.push_back(std::move(frame));
                } else {
                    ++txSizeDropped;
                }
            }
        }
        if (batch.empty()) {
            Sleep(1);
            continue;
        }
        if (static_cast<uint64_t>(batch.size()) > txMaxBatch) {
            txMaxBatch = static_cast<uint64_t>(batch.size());
        }
        for (const auto& f : batch) {
            uint32_t flen = static_cast<uint32_t>(f.size());
            wirePkt.resize(4u + f.size());
            wirePkt[0] = static_cast<uint8_t>((flen >> 24) & 0xFFu);
            wirePkt[1] = static_cast<uint8_t>((flen >> 16) & 0xFFu);
            wirePkt[2] = static_cast<uint8_t>((flen >> 8) & 0xFFu);
            wirePkt[3] = static_cast<uint8_t>(flen & 0xFFu);
            std::memcpy(wirePkt.data() + 4u, f.data(), f.size());
            const ULONGLONG sendStart = GetTickCount64();
            const bool sentOk = tcp_send_all(wireSock, wirePkt.data(), wirePkt.size());
            const uint64_t sendMs = static_cast<uint64_t>(GetTickCount64() - sendStart);
            if (sendMs > tcpSendMaxMs) tcpSendMaxMs = sendMs;
            if (!sentOk) {
                stopFlag.store(true);
                break;
            }
            txForwarded.fetch_add(1u);
        }
    }

    stopFlag.store(true);
    if (wireSock != INVALID_SOCKET) {
        shutdown(wireSock, SD_BOTH);
    }
    if (rxThread.joinable()) {
        rxThread.join();
    }
    const uint64_t finalTx = txForwarded.load();
    const uint64_t finalRx = rxInjected.load();
    const uint64_t finalRxBusyRetries = rxBusyRetries.load();
    const uint64_t finalRxDropped = rxDropped.load();
    const DWORD finalRxLastErr = rxLastErr.load();
    cleanup();
    std::printf("VNET_WIRE_BRIDGE_DONE tx_frames=%llu rx_frames=%llu rx_busy_retries=%llu rx_dropped=%llu tx_ioctl_errors=%llu tx_last_err=%lu tx_size_dropped=%llu tx_max_batch=%llu tx_max_loop_gap_ms=%llu tcp_send_max_ms=%llu rx_last_err=%lu\n",
                static_cast<unsigned long long>(finalTx),
                static_cast<unsigned long long>(finalRx),
                static_cast<unsigned long long>(finalRxBusyRetries),
                static_cast<unsigned long long>(finalRxDropped),
                static_cast<unsigned long long>(txIoctlErrors),
                static_cast<unsigned long>(txLastErr),
                static_cast<unsigned long long>(txSizeDropped),
                static_cast<unsigned long long>(txMaxBatch),
                static_cast<unsigned long long>(txMaxLoopGapMs),
                static_cast<unsigned long long>(tcpSendMaxMs),
                static_cast<unsigned long>(finalRxLastErr));
    std::fflush(stdout);
    return 0;
}

static bool send_contract_frame_dev(HANDLE h,
                                    uint64_t sessionId,
                                    uint64_t deviceId,
                                    uint16_t familyId,
                                    uint16_t opCode,
                                    uint64_t reqId,
                                    const uint8_t* payload,
                                    size_t payloadLen,
                                    PlContractHeader* outRespHdr,
                                    std::vector<uint8_t>* outPayload,
                                    DWORD* outErr,
                                    DWORD timeoutMs = 10000u) {
    *outErr = 0;
    if (outPayload) outPayload->clear();
    if (payloadLen > 8192u) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    std::vector<uint8_t> reqBuf(PL_CONTRACT_HEADER_SIZE + payloadLen, 0u);
    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, familyId, opCode, reqId, sessionId, deviceId);
    size_t reqWritten = 0;
    if (pl_contract_encode_frame(&hdr, payload, payloadLen, reqBuf.data(), reqBuf.size(), &reqWritten) != PL_CSTATUS_OK) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    std::vector<uint8_t> respBuf(8192u, 0u);
    DWORD bytesReturned = 0;
    if (!send_ioctl_sync_ov(h, IOCTL_PL_TRANSACT, reqBuf.data(), static_cast<DWORD>(reqWritten),
                            respBuf.data(), static_cast<DWORD>(respBuf.size()), &bytesReturned, outErr, timeoutMs)) {
        return false;
    }
    if (bytesReturned < PL_CONTRACT_HEADER_SIZE) {
        *outErr = ERROR_INVALID_DATA;
        return false;
    }
    const uint8_t* respPayload = nullptr;
    size_t respPayloadLen = 0;
    PlContractStatus vst = pl_contract_validate_frame(
        respBuf.data(), bytesReturned, outRespHdr, &respPayload, &respPayloadLen);
    if (vst != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(vst);
        return false;
    }
    if (outRespHdr->status != PL_CSTATUS_OK) {
        *outErr = static_cast<DWORD>(outRespHdr->status);
        return false;
    }
    if (outPayload && respPayloadLen > 0u) {
        outPayload->assign(respPayload, respPayload + respPayloadLen);
    }
    return true;
}

static std::wstring to_upper_w(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    return out;
}

static bool vusb_find_pnp_child(uint16_t pid,
                                const wchar_t* requireService,
                                std::wstring* outInstId,
                                std::wstring* outService,
                                ULONG* outProblem,
                                int timeoutMs) {
    wchar_t needleBuf[64]{};
    std::swprintf(needleBuf, 64, L"VID_1209&PID_%04X", static_cast<unsigned>(pid));
    const std::wstring needle = needleBuf;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    outInstId->clear();
    outService->clear();
    *outProblem = 0xFFFFFFFFu;
    bool everFound = false;

    do {
        HDEVINFO hSet = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
        if (hSet != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA did{};
            did.cbSize = sizeof(did);
            for (DWORD idx = 0; SetupDiEnumDeviceInfo(hSet, idx, &did); ++idx) {
                wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
                if (CM_Get_Device_IDW(did.DevInst, idBuf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
                    continue;
                }
                std::wstring idUp = to_upper_w(idBuf);
                if (idUp.find(needle) == std::wstring::npos) {
                    continue;
                }
                if (idUp.find(L"&MI_") != std::wstring::npos) {
                    continue;
                }
                everFound = true;
                *outInstId = idBuf;
                wchar_t svcBuf[128]{};
                DWORD regType = 0, reqSz = 0;
                if (SetupDiGetDeviceRegistryPropertyW(hSet, &did, SPDRP_SERVICE, &regType,
                                                      reinterpret_cast<BYTE*>(svcBuf), sizeof(svcBuf), &reqSz)) {
                    *outService = svcBuf;
                } else {
                    outService->clear();
                }
                ULONG dnStatus = 0, dnProblem = 0;
                if (CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0) == CR_SUCCESS) {
                    *outProblem = dnProblem;
                } else {
                    *outProblem = 0xFFFFFFFEu;
                }
                bool svcOk = (requireService == nullptr) ||
                             (!outService->empty() && iequals_w(outService->c_str(), requireService));
                bool probOk = (requireService == nullptr) || (*outProblem == 0u && ((dnStatus & 0x0Au) == 0x0Au));
                if (svcOk && probOk) {
                    SetupDiDestroyDeviceInfoList(hSet);
                    return true;
                }
            }
            SetupDiDestroyDeviceInfoList(hSet);
        }
        Sleep(200);
    } while (GetTickCount64() < deadline);

    return (requireService == nullptr) && everFound;
}

static bool vusb_wait_pnp_composite_child(uint16_t pid, const wchar_t* miSuffix, const wchar_t* requireService, int timeoutMs) {
    wchar_t needleBuf[64]{};
    std::swprintf(needleBuf, 64, L"VID_1209&PID_%04X&%ls", static_cast<unsigned>(pid), miSuffix);
    const std::wstring needle = needleBuf;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    do {
        HDEVINFO hSet = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
        if (hSet != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA did{};
            did.cbSize = sizeof(did);
            for (DWORD idx = 0; SetupDiEnumDeviceInfo(hSet, idx, &did); ++idx) {
                wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
                if (CM_Get_Device_IDW(did.DevInst, idBuf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) continue;
                std::wstring idUp = to_upper_w(idBuf);
                if (idUp.find(needle) == std::wstring::npos) continue;
                wchar_t svcBuf[128]{};
                DWORD regType = 0, reqSz = 0;
                if (!SetupDiGetDeviceRegistryPropertyW(hSet, &did, SPDRP_SERVICE, &regType,
                                                       reinterpret_cast<BYTE*>(svcBuf), sizeof(svcBuf), &reqSz)) {
                    continue;
                }
                ULONG dnStatus = 0, dnProblem = 0;
                if (CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0) != CR_SUCCESS) continue;
                if (iequals_w(svcBuf, requireService) && dnProblem == 0u && ((dnStatus & 0x0Au) == 0x0Au)) {
                    SetupDiDestroyDeviceInfoList(hSet);
                    return true;
                }
            }
            SetupDiDestroyDeviceInfoList(hSet);
        }
        Sleep(150);
    } while (GetTickCount64() < deadline);
    return false;
}

static bool vusb_wait_pnp_gone(uint16_t pid, int timeoutMs) {
    wchar_t needleBuf[64]{};
    std::swprintf(needleBuf, 64, L"VID_1209&PID_%04X", static_cast<unsigned>(pid));
    const std::wstring needle = needleBuf;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    do {
        bool found = false;
        HDEVINFO hSet = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
        if (hSet != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA did{};
            did.cbSize = sizeof(did);
            for (DWORD idx = 0; SetupDiEnumDeviceInfo(hSet, idx, &did); ++idx) {
                wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
                if (CM_Get_Device_IDW(did.DevInst, idBuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
                    if (to_upper_w(idBuf).find(needle) != std::wstring::npos) {
                        found = true;
                        break;
                    }
                }
            }
            SetupDiDestroyDeviceInfoList(hSet);
        }
        if (!found) return true;
        Sleep(200);
    } while (GetTickCount64() < deadline);
    return false;
}

struct PlVUsbHeldUrb {
    uint64_t       token{0};
    uint64_t       deviceId{0};
    PlUsbUrbHeader hdr{};
};

struct PlVUsbPendingComp {
    uint64_t             token{0};
    uint64_t             deviceId{0};
    PlUsbUrbHeader       hdr{};
    std::vector<uint8_t> data;
};

struct PlVUsbBroker {
    HANDLE                                 hPoll{INVALID_HANDLE_VALUE};
    HANDLE                                 hComp{INVALID_HANDLE_VALUE};
    std::unique_ptr<PlVUsbControllerState> sim;
    std::mutex                             mtx;
    std::vector<PlVUsbHeldUrb>             held;
    std::atomic<bool>                      stop{false};
    std::atomic<uint64_t>                  urbsHandled{0};
    std::atomic<uint64_t>                  urbsCompleted{0};
    std::atomic<uint64_t>                  urbsHeld{0};
    std::atomic<uint64_t>                  urbsCancelled{0};
    std::atomic<uint64_t>                  urbsCompFailed{0};
    std::string                            firstCompFail;
    std::unordered_map<uint64_t, uint64_t> lastUrbTickMs;
    std::mutex                             urbExecMtx;
    std::thread                            thr;

    void wait_device_quiescent(uint64_t deviceId, uint64_t quietMs, uint64_t maxWaitMs) {
        const ULONGLONG start = GetTickCount64();
        const ULONGLONG deadline = start + static_cast<ULONGLONG>(maxWaitMs);
        while (GetTickCount64() < deadline) {
            ULONGLONG now = GetTickCount64();
            ULONGLONG last = 0u;
            {
                std::lock_guard<std::mutex> lk(mtx);
                auto it = lastUrbTickMs.find(deviceId);
                if (it != lastUrbTickMs.end()) {
                    last = static_cast<ULONGLONG>(it->second);
                }
            }
            ULONGLONG ref = (last > 0u) ? last : start;
            if (now >= ref && (now - ref) >= static_cast<ULONGLONG>(quietMs)) {
                return;
            }
            Sleep(50);
        }
    }

    void drop_held_for_device(uint64_t deviceId) {
        std::lock_guard<std::mutex> lk(mtx);
        size_t i = 0u;
        while (i < held.size()) {
            if (held[i].deviceId == deviceId) {
                held.erase(held.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }

    PlVUsbBroker() : sim(std::make_unique<PlVUsbControllerState>()) {
        pl_vusb_controller_init(sim.get(), 1u);
    }

    void send_completion(const PlVUsbPendingComp& c) {
        if (hComp == INVALID_HANDLE_VALUE) return;
        std::vector<uint8_t> pay(PL_USB_URB_HEADER_SIZE + c.data.size(), 0u);
        if (pl_usb_urb_header_encode(&c.hdr, pay.data(), pay.size()) != PL_CSTATUS_OK) return;
        if (!c.data.empty()) {
            std::memcpy(pay.data() + PL_USB_URB_HEADER_SIZE, c.data.data(), c.data.size());
        }
        PlContractHeader resp{};
        DWORD err = 0;
        if (send_contract_frame_dev(hComp, 2u, c.deviceId, PL_FAMILY_USB, PL_USB_OP_COMPLETE_URB,
                                    c.token, pay.data(), pay.size(), &resp, nullptr, &err, 2000u)) {
            urbsCompleted.fetch_add(1u);
        } else {
            char msg[192]{};
            std::snprintf(msg, sizeof(msg), "vusb:comp_fail dev=%llu tok=%llu err=%lu signed=%ld",
                          static_cast<unsigned long long>(c.deviceId),
                          static_cast<unsigned long long>(c.token),
                          static_cast<unsigned long>(err),
                          static_cast<long>(static_cast<int32_t>(err)));
            urbsCompFailed.fetch_add(1u);
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (firstCompFail.empty()) {
                    firstCompFail = msg;
                }
            }
            trace_log(msg);
        }
    }

    void collect_ready_held_locked(std::vector<PlVUsbPendingComp>* outComps) {
        size_t i = 0u;
        while (i < held.size()) {
            const PlVUsbHeldUrb& h = held[i];
            PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(sim.get(), h.deviceId);
            if (!port || !port->attached) {
                PlVUsbPendingComp c{};
                c.token = h.token;
                c.deviceId = h.deviceId;
                c.hdr = h.hdr;
                c.hdr.actual_length = 0u;
                c.hdr.urb_status = PL_CSTATUS_DEVICE_REMOVED;
                outComps->push_back(std::move(c));
                held.erase(held.begin() + static_cast<std::ptrdiff_t>(i));
                continue;
            }
            bool ready = false;
            if (h.hdr.transfer_type == static_cast<uint8_t>(PL_USB_XFER_BULK)) {
                ready = (port->bulk_in_count > 0u);
            } else if (h.hdr.transfer_type == static_cast<uint8_t>(PL_USB_XFER_INTERRUPT)) {
                ready = port->intr_in_ready;
            } else {
                ready = true;
            }
            if (!ready) {
                ++i;
                continue;
            }
            PlVUsbPendingComp c{};
            c.token = h.token;
            c.deviceId = h.deviceId;
            std::vector<uint8_t> buf(PL_VUSB_MAX_URB_DATA, 0u);
            (void)pl_vusb_port_submit_urb(port, &h.hdr, nullptr, 0u, &c.hdr, buf.data(), buf.size());
            if (c.hdr.actual_length > 0u) {
                size_t n = (c.hdr.actual_length <= buf.size()) ? static_cast<size_t>(c.hdr.actual_length) : buf.size();
                c.data.assign(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
            }
            if (h.deviceId == 104u) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "vusb:flush104 tok=%llu ep=%02X st=%d act=%u",
                              static_cast<unsigned long long>(h.token),
                              static_cast<unsigned>(h.hdr.endpoint_address),
                              static_cast<int>(c.hdr.urb_status),
                              static_cast<unsigned>(c.hdr.actual_length));
                trace_log(msg);
            }
            outComps->push_back(std::move(c));
            held.erase(held.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    void flush_held() {
        std::vector<PlVUsbPendingComp> comps;
        {
            std::lock_guard<std::mutex> lk(mtx);
            collect_ready_held_locked(&comps);
        }
        for (const auto& c : comps) {
            send_completion(c);
        }
    }

    void handle_urb(uint64_t deviceId, uint64_t token, const PlUsbUrbHeader& reqUrb,
                    const uint8_t* reqData, size_t reqDataLen) {
        urbsHandled.fetch_add(1u);
        std::vector<PlVUsbPendingComp> comps;
        {
            std::lock_guard<std::mutex> lk(mtx);
            lastUrbTickMs[deviceId] = static_cast<uint64_t>(GetTickCount64());
            PlVUsbPortState* port = pl_vusb_controller_find_port_by_device(sim.get(), deviceId);
            bool isIn = (reqUrb.transfer_type == static_cast<uint8_t>(PL_USB_XFER_CONTROL))
                      ? ((reqUrb.setup_packet[0] & 0x80u) != 0u)
                      : ((reqUrb.endpoint_address & 0x80u) != 0u);
            if (!port || !port->attached) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "vusb:urb_after_detach dev=%llu tok=%llu",
                              static_cast<unsigned long long>(deviceId),
                              static_cast<unsigned long long>(token));
                trace_log(msg);
                return;
            } else if (reqUrb.transfer_type == static_cast<uint8_t>(PL_USB_XFER_BULK) && isIn &&
                       port->bulk_in_count == 0u) {
                if (held.size() >= 64u) held.erase(held.begin());
                held.push_back({token, deviceId, reqUrb});
                urbsHeld.fetch_add(1u);
                if (deviceId == 104u) {
                    char msg[160]{};
                    std::snprintf(msg, sizeof(msg), "vusb:hold104 tok=%llu ep=%02X len=%u held=%zu",
                                  static_cast<unsigned long long>(token),
                                  static_cast<unsigned>(reqUrb.endpoint_address),
                                  static_cast<unsigned>(reqUrb.transfer_length),
                                  held.size());
                    trace_log(msg);
                }
            } else if (reqUrb.transfer_type == static_cast<uint8_t>(PL_USB_XFER_INTERRUPT) && isIn &&
                       !port->intr_in_ready) {
                if (held.size() >= 64u) held.erase(held.begin());
                held.push_back({token, deviceId, reqUrb});
                urbsHeld.fetch_add(1u);
            } else {
                PlVUsbPendingComp c{};
                c.token = token;
                c.deviceId = deviceId;
                std::vector<uint8_t> buf(PL_VUSB_MAX_URB_DATA, 0u);
                (void)pl_vusb_port_submit_urb(port, &reqUrb, reqData, reqDataLen, &c.hdr, buf.data(), buf.size());
                if (reqUrb.transfer_type == static_cast<uint8_t>(PL_USB_XFER_BULK) && deviceId == 104u) {
                    char msg[160]{};
                    std::snprintf(msg, sizeof(msg), "vusb:bulk104 tok=%llu ep=%02X in=%d len=%u st=%d act=%u q=%u",
                                  static_cast<unsigned long long>(token),
                                  static_cast<unsigned>(reqUrb.endpoint_address),
                                  isIn ? 1 : 0,
                                  static_cast<unsigned>(reqUrb.transfer_length),
                                  static_cast<int>(c.hdr.urb_status),
                                  static_cast<unsigned>(c.hdr.actual_length),
                                  static_cast<unsigned>(port->bulk_in_count));
                    trace_log(msg);
                }
                if (reqUrb.transfer_type == static_cast<uint8_t>(PL_USB_XFER_CONTROL) &&
                    (deviceId >= 104u || c.hdr.urb_status != PL_CSTATUS_OK)) {
                    char msg[320]{};
                    int off = std::snprintf(msg, sizeof(msg),
                                  "vusb:ep0 dev=%llu setup=%02X %02X %02X %02X %02X %02X %02X %02X st=%d len=%u",
                                  static_cast<unsigned long long>(deviceId),
                                  reqUrb.setup_packet[0], reqUrb.setup_packet[1],
                                  reqUrb.setup_packet[2], reqUrb.setup_packet[3],
                                  reqUrb.setup_packet[4], reqUrb.setup_packet[5],
                                  reqUrb.setup_packet[6], reqUrb.setup_packet[7],
                                  static_cast<int>(c.hdr.urb_status),
                                  static_cast<unsigned>(c.hdr.actual_length));
                    if (isIn && c.hdr.actual_length > 0u && off > 0 && static_cast<size_t>(off) + 8u < sizeof(msg)) {
                        size_t dumpN = (c.hdr.actual_length < 32u) ? static_cast<size_t>(c.hdr.actual_length) : 32u;
                        off += std::snprintf(msg + off, sizeof(msg) - static_cast<size_t>(off), " data=");
                        for (size_t di = 0u; di < dumpN && static_cast<size_t>(off) + 4u < sizeof(msg); ++di) {
                            off += std::snprintf(msg + off, sizeof(msg) - static_cast<size_t>(off), "%02X", buf[di]);
                        }
                    }
                    trace_log(msg);
                }
                if (isIn && c.hdr.actual_length > 0u) {
                    size_t n = (c.hdr.actual_length <= buf.size()) ? static_cast<size_t>(c.hdr.actual_length) : buf.size();
                    c.data.assign(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
                }
                comps.push_back(std::move(c));
                if (!isIn) {
                    collect_ready_held_locked(&comps);
                }
            }
        }
        for (const auto& c : comps) {
            send_completion(c);
        }
    }

    void run_loop() {
        std::vector<uint8_t> evBuf(8192u, 0u);
        while (!stop.load()) {
            DWORD br = 0, err = 0;
            if (!send_ioctl_sync_ov(hPoll, IOCTL_PL_POLL_EVENT, nullptr, 0,
                                    evBuf.data(), static_cast<DWORD>(evBuf.size()), &br, &err, 100u)) {
                if (err == ERROR_DEVICE_NOT_CONNECTED || err == ERROR_INVALID_HANDLE) {
                    break;
                }
                continue;
            }
            if (br < PL_CONTRACT_HEADER_SIZE) continue;
            PlContractHeader hdr{};
            const uint8_t* pay = nullptr;
            size_t payLen = 0u;
            if (pl_contract_validate_frame(evBuf.data(), br, &hdr, &pay, &payLen) != PL_CSTATUS_OK) {
                continue;
            }
            if (hdr.family_id == PL_FAMILY_USB && hdr.op_code == PL_USB_OP_SUBMIT_URB &&
                payLen >= PL_USB_URB_HEADER_SIZE) {
                PlUsbUrbHeader urb{};
                if (pl_usb_urb_header_decode(pay, payLen, &urb) == PL_CSTATUS_OK) {
                    const uint8_t* data = (payLen > PL_USB_URB_HEADER_SIZE) ? (pay + PL_USB_URB_HEADER_SIZE) : nullptr;
                    std::lock_guard<std::mutex> execLk(urbExecMtx);
                    handle_urb(hdr.device_id, hdr.request_id, urb, data, payLen - PL_USB_URB_HEADER_SIZE);
                }
            } else if (hdr.family_id == PL_FAMILY_CONTROL && hdr.op_code == PL_OP_CANCEL &&
                       payLen >= PL_CANCEL_PAYLOAD_SIZE) {
                PlCancelPayload cp{};
                if (pl_cancel_decode(pay, payLen, &cp) == PL_CSTATUS_OK) {
                    std::lock_guard<std::mutex> lk(mtx);
                    size_t i = 0u;
                    size_t matched = 0u;
                    while (i < held.size()) {
                        if (held[i].token == cp.target_request_id) {
                            held.erase(held.begin() + static_cast<std::ptrdiff_t>(i));
                            urbsCancelled.fetch_add(1u);
                            ++matched;
                        } else {
                            ++i;
                        }
                    }
                    if (hdr.device_id == 104u) {
                        char msg[160]{};
                        std::snprintf(msg, sizeof(msg), "vusb:cancel_ev tok=%llu matched=%zu held=%zu",
                                      static_cast<unsigned long long>(cp.target_request_id),
                                      matched, held.size());
                        trace_log(msg);
                    }
                }
            }
        }
    }

    void stop_and_join() {
        stop.store(true);
        if (hPoll != INVALID_HANDLE_VALUE) {
            CancelIoEx(hPoll, nullptr);
        }
        if (thr.joinable()) {
            thr.join();
        }
        if (hPoll != INVALID_HANDLE_VALUE) {
            CloseHandle(hPoll);
            hPoll = INVALID_HANDLE_VALUE;
        }
        if (hComp != INVALID_HANDLE_VALUE) {
            CloseHandle(hComp);
            hComp = INVALID_HANDLE_VALUE;
        }
    }
};

using PFN_WinUsb_Initialize = BOOL(WINAPI*)(HANDLE, PVOID*);
using PFN_WinUsb_Free = BOOL(WINAPI*)(PVOID);
using PFN_WinUsb_SetPipePolicy = BOOL(WINAPI*)(PVOID, UCHAR, ULONG, ULONG, PVOID);
using PFN_WinUsb_WritePipe = BOOL(WINAPI*)(PVOID, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
using PFN_WinUsb_ReadPipe = BOOL(WINAPI*)(PVOID, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);

static bool check_comp_fail_gate(uint64_t compFailCount, const std::string& firstErr, std::string* outReason) {
    if (compFailCount > 0u) {
        if (outReason) {
            *outReason = "vusb_comp_fail=" + std::to_string(compFailCount) + ":" + firstErr;
        }
        return false;
    }
    return true;
}

static bool run_vusb_complete_suite(const DriverSpec& spec,
                                    const std::wstring& instIdW,
                                    HANDLE* ioHandle,
                                    std::wstring* ctlPath,
                                    std::string* outDetail) {
    HANDLE hCtl = *ioHandle;
    uint64_t nextReq = 10u;
    std::string trail;
    PlVUsbBroker broker;

    auto mark = [&](const std::string& step) {
        if (!trail.empty()) trail += ">";
        trail += step;
        trace_log("vusb:" + step);
    };
    auto fail_with = [&](const std::string& reason) -> bool {
        size_t heldNow = 0u;
        {
            std::lock_guard<std::mutex> lk(broker.mtx);
            heldNow = broker.held.size();
        }
        trace_log("vusb:FAIL:" + reason +
                  " urbs=" + std::to_string(broker.urbsHandled.load()) +
                  "/" + std::to_string(broker.urbsCompleted.load()) +
                  " comp_fail=" + std::to_string(broker.urbsCompFailed.load()) +
                  " cancels=" + std::to_string(broker.urbsCancelled.load()) +
                  " held=" + std::to_string(heldNow));
        broker.stop_and_join();
        *outDetail = reason + ";urbs=" + std::to_string(broker.urbsHandled.load()) +
                     "/" + std::to_string(broker.urbsCompleted.load()) +
                     ";comp_fail=" + std::to_string(broker.urbsCompFailed.load()) +
                     ";cancels=" + std::to_string(broker.urbsCancelled.load()) +
                     ";held=" + std::to_string(heldNow) + ";trail=" + trail;
        return false;
    };

    /* 1. PING round-trip */
    mark("1_ping");
    {
        const uint8_t pingMsg[] = "pl-vusb";
        PlContractHeader pResp{};
        std::vector<uint8_t> pPay;
        DWORD pErr = 0;
        if (!send_contract_frame_dev(hCtl, 1u, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++,
                                     pingMsg, 7u, &pResp, &pPay, &pErr) ||
            pPay.size() != 7u || std::memcmp(pPay.data(), pingMsg, 7u) != 0) {
            return fail_with("ping_failed_err=" + std::to_string(pErr));
        }
    }

    /* 2. IOCTL_PL_POLL_EVENT + CancelIoEx, IOCTL_PL_CANCEL_ALL, PL_OP_CANCEL */
    mark("2_poll_cancel");
    {
        for (int d = 0; d < 40; ++d) {
            uint8_t evOut[256]{};
            DWORD evBr = 0, evErr = 0;
            if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0, evOut, sizeof(evOut), &evBr, &evErr, 20u)) {
                break;
            }
        }
        BOOL gok = FALSE; DWORD br = 0, gerr = 0;
        auto* pSt = pend_poll_start(hCtl, 1u, 8101u);
        if (!pSt) return fail_with("poll_cancelioex_pend_failed");
        CancelIoEx(hCtl, &pSt->ov);
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_cancelioex_unexpected=" + std::to_string(gerr));
        }
        pSt = pend_poll_start(hCtl, 1u, 8102u);
        if (!pSt) return fail_with("poll_cancelall_pend_failed");
        DWORD caBr = 0, caErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_CANCEL_ALL, nullptr, 0, nullptr, 0, &caBr, &caErr)) {
            CancelIoEx(hCtl, &pSt->ov);
            pend_poll_wait_and_free(hCtl, pSt, 1000u, &gok, &br, &gerr);
            return fail_with("cancel_all_failed=" + std::to_string(caErr));
        }
        if (!pend_poll_wait_and_free(hCtl, pSt, 3000u, &gok, &br, &gerr) || gok || gerr != ERROR_OPERATION_ABORTED) {
            return fail_with("poll_cancelall_unexpected=" + std::to_string(gerr));
        }
        PlContractHeader cResp{};
        DWORD cErr = 0;
        if (!send_contract_frame_dev(hCtl, 1u, 0u, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++,
                                     nullptr, 0u, &cResp, nullptr, &cErr)) {
            return fail_with("op_cancel_failed=" + std::to_string(cErr));
        }
    }

    /* 3. Start async user-mode URB broker thread */
    mark("3_broker_start");
    broker.hPoll = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    broker.hComp = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (broker.hPoll == INVALID_HANDLE_VALUE || broker.hComp == INVALID_HANDLE_VALUE) {
        return fail_with("open_broker_handles_failed=" + std::to_string(GetLastError()));
    }
    broker.thr = std::thread([&broker]() { broker.run_loop(); });
    Sleep(50);

    /* 4. Attach and verify all 5 in-box class drivers + WinUSB bulk round-trip on 0x0004 */
    struct UsbCase {
        const char*       label;
        PlVUsbPersonality personality;
        uint16_t          pid;
        const wchar_t*    expectedSvc;
        uint8_t           portIndex;
        uint64_t          deviceId;
    };
    static const UsbCase kCases[] = {
        {"printer",   PL_VUSB_PERSONALITY_PRINTER,     PL_VUSB_PID_PRINTER,     L"usbprint", 1u, 101u},
        {"cdc_acm",   PL_VUSB_PERSONALITY_CDC_ACM,     PL_VUSB_PID_CDC_ACM,     L"usbser",   2u, 102u},
        {"hid",       PL_VUSB_PERSONALITY_HID,         PL_VUSB_PID_HID,         L"hidusb",   3u, 103u},
        {"winusb",    PL_VUSB_PERSONALITY_VENDOR_BULK, PL_VUSB_PID_VENDOR_BULK, L"winusb",   4u, 104u},
        {"composite", PL_VUSB_PERSONALITY_COMPOSITE,   PL_VUSB_PID_COMPOSITE,   L"usbccgp",  5u, 105u},
    };
    std::string boundSummary;
    std::string firstBindErr;
    bool winusbBulkOk = false;
    bool winusbTimeoutCancelOk = false;
    int winusbSdkItersPassed = 0;
    constexpr int kWinUsbSdkIters = 5;

    for (const auto& tc : kCases) {
        mark(std::string("4_") + tc.label);
        PlVUsbAttachPayload ap{};
        ap.port_index = tc.portIndex;
        ap.personality = static_cast<uint8_t>(tc.personality);
        ap.speed = static_cast<uint8_t>((tc.personality == PL_VUSB_PERSONALITY_VENDOR_BULK)
                                            ? PL_VUSB_SPEED_HIGH
                                            : PL_VUSB_SPEED_FULL);
        ap.flags = PL_VUSB_ATTACH_FLAG_LOOPBACK;
        ap.vid = PL_VUSB_VID_SYNTHETIC;
        ap.pid = tc.pid;
        {
            std::lock_guard<std::mutex> lk(broker.mtx);
            PlContractStatus sst = pl_vusb_controller_attach_port(
                broker.sim.get(), tc.deviceId, &ap, nullptr, nullptr, nullptr, nullptr);
            if (sst != PL_CSTATUS_OK) {
                return fail_with(std::string("sim_attach_failed_") + tc.label);
            }
        }
        uint8_t apRaw[PL_VUSB_ATTACH_PAYLOAD_SIZE]{};
        pl_vusb_attach_payload_encode(&ap, apRaw, sizeof(apRaw));
        PlContractHeader aResp{};
        DWORD aErr = 0;
        if (!send_contract_frame_dev(hCtl, 1u, tc.deviceId, PL_FAMILY_USB, PL_USB_OP_ATTACH_DEVICE, nextReq++,
                                     apRaw, sizeof(apRaw), &aResp, nullptr, &aErr, 15000u)) {
            return fail_with(std::string("attach_failed_") + tc.label + "_err=" + std::to_string(aErr));
        }
        std::wstring childInst, childSvc;
        ULONG childProb = 0;
        bool bound = vusb_find_pnp_child(tc.pid, tc.expectedSvc, &childInst, &childSvc, &childProb, 20000);
        trace_log(std::string("vusb:child ") + tc.label +
                  " bound=" + (bound ? "1" : "0") +
                  " svc=" + utf8_from_wide(childSvc.c_str()) +
                  " prob=" + std::to_string(childProb) +
                  " inst=" + utf8_from_wide(childInst.c_str()));
        if (!bound) {
            HDEVINFO hAll = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
            if (hAll != INVALID_HANDLE_VALUE) {
                SP_DEVINFO_DATA d{};
                d.cbSize = sizeof(d);
                for (DWORD i = 0; SetupDiEnumDeviceInfo(hAll, i, &d); ++i) {
                    wchar_t idB[MAX_DEVICE_ID_LEN]{}, svcB[128]{}, descB[256]{};
                    if (CM_Get_Device_IDW(d.DevInst, idB, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
                        std::wstring idU = to_upper_w(idB);
                        if (idU.find(L"1209") != std::wstring::npos || idU.find(L"0000") != std::wstring::npos) {
                            (void)SetupDiGetDeviceRegistryPropertyW(hAll, &d, SPDRP_SERVICE, nullptr,
                                                                    reinterpret_cast<PBYTE>(svcB), sizeof(svcB), nullptr);
                            (void)SetupDiGetDeviceRegistryPropertyW(hAll, &d, SPDRP_DEVICEDESC, nullptr,
                                                                    reinterpret_cast<PBYTE>(descB), sizeof(descB), nullptr);
                            ULONG ds = 0, dp = 0;
                            (void)CM_Get_DevNode_Status(&ds, &dp, d.DevInst, 0);
                            trace_log(std::string("vusb:usb_node id=") + utf8_from_wide(idB) +
                                      " svc=" + utf8_from_wide(svcB) + " prob=" + std::to_string(dp) +
                                      " desc=" + utf8_from_wide(descB));
                        }
                    }
                }
                SetupDiDestroyDeviceInfoList(hAll);
            }
            if (firstBindErr.empty()) {
                firstBindErr = std::string("bind_mismatch_") + tc.label +
                               "_got_svc=" + utf8_from_wide(childSvc.c_str()) +
                               "_prob=" + std::to_string(childProb) +
                               "_inst=" + utf8_from_wide(childInst.c_str());
            }
            broker.wait_device_quiescent(tc.deviceId, 800u, 6000u);
            {
                std::lock_guard<std::mutex> execLk(broker.urbExecMtx);
                uint8_t detFlags[4]{};
                PlContractHeader dResp{};
                DWORD dErr = 0;
                (void)send_contract_frame_dev(hCtl, 1u, tc.deviceId, PL_FAMILY_USB, PL_USB_OP_DETACH_DEVICE, nextReq++,
                                              detFlags, sizeof(detFlags), &dResp, nullptr, &dErr, 5000u);
                {
                    std::lock_guard<std::mutex> lk(broker.mtx);
                    (void)pl_vusb_controller_detach_device(broker.sim.get(), tc.deviceId, false, nullptr);
                }
                broker.drop_held_for_device(tc.deviceId);
            }
            continue;
        }
        if (!boundSummary.empty()) boundSummary += ",";
        boundSummary += utf8_from_wide(childSvc.c_str());

        if (tc.pid == PL_VUSB_PID_VENDOR_BULK) {
            mark("4_winusb_io");
            std::wstring wPath;
            for (int i = 0; i < 50 && wPath.empty(); ++i) {
                auto list = find_all_present_interfaces_matching(GUID_PL_VUSB_WINUSB_IFACE, nullptr);
                if (!list.empty()) {
                    wPath = list[0];
                    break;
                }
                Sleep(200);
            }
            if (wPath.empty()) {
                return fail_with("winusb_iface_missing");
            }
            HMODULE hMod = LoadLibraryW(L"winusb.dll");
            if (!hMod) {
                return fail_with("load_winusb_dll_failed=" + std::to_string(GetLastError()));
            }
            auto pInit = reinterpret_cast<PFN_WinUsb_Initialize>(GetProcAddress(hMod, "WinUsb_Initialize"));
            auto pFree = reinterpret_cast<PFN_WinUsb_Free>(GetProcAddress(hMod, "WinUsb_Free"));
            auto pSetPol = reinterpret_cast<PFN_WinUsb_SetPipePolicy>(GetProcAddress(hMod, "WinUsb_SetPipePolicy"));
            auto pWrite = reinterpret_cast<PFN_WinUsb_WritePipe>(GetProcAddress(hMod, "WinUsb_WritePipe"));
            auto pRead = reinterpret_cast<PFN_WinUsb_ReadPipe>(GetProcAddress(hMod, "WinUsb_ReadPipe"));
            if (!pInit || !pFree || !pSetPol || !pWrite || !pRead) {
                FreeLibrary(hMod);
                return fail_with("winusb_proc_missing");
            }
            HANDLE hDev = CreateFileW(wPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED, nullptr);
            if (hDev == INVALID_HANDLE_VALUE) {
                DWORD oe = GetLastError();
                FreeLibrary(hMod);
                return fail_with("winusb_open_failed=" + std::to_string(oe));
            }
            PVOID wHandle = nullptr;
            if (!pInit(hDev, &wHandle)) {
                DWORD ie = GetLastError();
                CloseHandle(hDev);
                FreeLibrary(hMod);
                return fail_with("winusb_init_failed=" + std::to_string(ie));
            }
            /* PIPE_TRANSFER_TIMEOUT = 0x03: verify empty Bulk IN is held then cleanly cancelled */
            ULONG shortTo = 200u;
            (void)pSetPol(wHandle, 0x81u, 0x03u, sizeof(shortTo), &shortTo);
            uint8_t tmpRx[512]{};
            ULONG tmpGot = 0;
            BOOL emptyOk = pRead(wHandle, 0x81u, tmpRx, sizeof(tmpRx), &tmpGot, nullptr);
            DWORD emptyErr = emptyOk ? 0u : GetLastError();
            if (!emptyOk && (emptyErr == ERROR_SEM_TIMEOUT || emptyErr == ERROR_OPERATION_ABORTED)) {
                winusbTimeoutCancelOk = true;
            }
            trace_log("vusb:winusb_empty_read ok=" + std::to_string(emptyOk) + " err=" + std::to_string(emptyErr));
            /* Wait briefly for broker to drop the cancelled held URB before writing round-trip data */
            if (winusbTimeoutCancelOk) {
                for (int w = 0; w < 20 && broker.urbsCancelled.load() == 0u; ++w) {
                    Sleep(25);
                }
                trace_log("vusb:urbs_cancelled_events=" + std::to_string(broker.urbsCancelled.load()));
                if (broker.urbsCancelled.load() == 0u) {
                    std::lock_guard<std::mutex> lk(broker.mtx);
                    broker.held.clear();
                }
            }

            ULONG ioTo = 5000u;
            (void)pSetPol(wHandle, 0x01u, 0x03u, sizeof(ioTo), &ioTo);
            (void)pSetPol(wHandle, 0x81u, 0x03u, sizeof(ioTo), &ioTo);
            const char txStr[] = "PL-VUSB-BULK-ROUNDTRIP-04";
            ULONG txLen = 25u, txDone = 0;
            BOOL wOk = pWrite(wHandle, 0x01u, reinterpret_cast<PUCHAR>(const_cast<char*>(txStr)), txLen, &txDone, nullptr);
            DWORD wErr = wOk ? 0u : GetLastError();
            uint8_t rxBuf[512]{};
            ULONG rxDone = 0;
            BOOL rOk = wOk ? pRead(wHandle, 0x81u, rxBuf, sizeof(rxBuf), &rxDone, nullptr) : FALSE;
            DWORD rErr = rOk ? 0u : GetLastError();
            pFree(wHandle);
            CloseHandle(hDev);
            FreeLibrary(hMod);
            if (!wOk || txDone != txLen || !rOk || rxDone != txLen || std::memcmp(rxBuf, txStr, txLen) != 0) {
                return fail_with("winusb_bulk_mismatch_w=" + std::to_string(wOk) + "/" + std::to_string(wErr) +
                                 "_r=" + std::to_string(rOk) + "/" + std::to_string(rErr) +
                                 "_n=" + std::to_string(rxDone));
            }
            winusbBulkOk = true;
            if (g_winUsbTestExe && *g_winUsbTestExe) {
                mark("4_winusb_sdk_test");
                std::wstring cmdLine = L"\"" + std::wstring(g_winUsbTestExe) + L"\"";
                std::wstring logPathW;
                if (g_winUsbJsonOut && *g_winUsbJsonOut) {
                    cmdLine += L" --json-out \"" + std::wstring(g_winUsbJsonOut) + L"\"";
                    logPathW = std::wstring(g_winUsbJsonOut) + L".log";
                }
                if (g_winUsbRunId && *g_winUsbRunId) cmdLine += L" --run-id \"" + std::wstring(g_winUsbRunId) + L"\"";
                if (g_winUsbLabCommit && *g_winUsbLabCommit) cmdLine += L" --lab-commit \"" + std::wstring(g_winUsbLabCommit) + L"\"";
                if (g_winUsbSdkCommit && *g_winUsbSdkCommit) cmdLine += L" --sdk-commit \"" + std::wstring(g_winUsbSdkCommit) + L"\"";
                if (g_winUsbRig && *g_winUsbRig) cmdLine += L" --rig \"" + std::wstring(g_winUsbRig) + L"\"";
                for (int iter = 1; iter <= kWinUsbSdkIters; ++iter) {
                    trace_log("vusb:winusb_sdk_test_start iter=" + std::to_string(iter) +
                              "/" + std::to_string(kWinUsbSdkIters));
                    SECURITY_ATTRIBUTES sa{};
                    sa.nLength = sizeof(sa);
                    sa.bInheritHandle = TRUE;
                    HANDLE hLog = INVALID_HANDLE_VALUE;
                    if (!logPathW.empty()) {
                        hLog = CreateFileW(logPathW.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    }
                    STARTUPINFOW si{};
                    si.cb = sizeof(si);
                    if (hLog != INVALID_HANDLE_VALUE) {
                        si.dwFlags = STARTF_USESTDHANDLES;
                        si.hStdOutput = hLog;
                        si.hStdError = hLog;
                        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
                    }
                    PROCESS_INFORMATION pi{};
                    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
                    cmdBuf.push_back(L'\0');
                    BOOL cpOk = CreateProcessW(g_winUsbTestExe, cmdBuf.data(), nullptr, nullptr,
                                               (hLog != INVALID_HANDLE_VALUE) ? TRUE : FALSE,
                                               CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
                    if (!cpOk) {
                        DWORD ce = GetLastError();
                        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
                        return fail_with("winusb_sdk_test_spawn_failed=" + std::to_string(ce) +
                                         "_iter=" + std::to_string(iter));
                    }
                    DWORD wr = WaitForSingleObject(pi.hProcess, 40000u);
                    DWORD exitCode = 999u;
                    if (wr == WAIT_OBJECT_0) {
                        (void)GetExitCodeProcess(pi.hProcess, &exitCode);
                    } else {
                        TerminateProcess(pi.hProcess, 998u);
                        (void)WaitForSingleObject(pi.hProcess, 2000u);
                        exitCode = 998u;
                    }
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
                    if (!logPathW.empty() && (exitCode != 0u || iter == 1)) {
                        HANDLE hLf = CreateFileW(logPathW.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (hLf != INVALID_HANDLE_VALUE) {
                            char lbuf[4096]{};
                            DWORD rn = 0;
                            if (ReadFile(hLf, lbuf, static_cast<DWORD>(sizeof(lbuf) - 1u), &rn, nullptr) && rn > 0) {
                                std::string ltxt(lbuf, static_cast<size_t>(rn));
                                for (size_t pos = 0; pos < ltxt.size(); ) {
                                    size_t nl = ltxt.find('\n', pos);
                                    std::string ln = (nl == std::string::npos) ? ltxt.substr(pos) : ltxt.substr(pos, nl - pos);
                                    while (!ln.empty() && ln.back() == '\r') ln.pop_back();
                                    if (!ln.empty()) trace_log("vusb:winusb_out: " + ln);
                                    if (nl == std::string::npos) break;
                                    pos = nl + 1u;
                                }
                            }
                            CloseHandle(hLf);
                        }
                    }
                    trace_log("vusb:winusb_sdk_test iter=" + std::to_string(iter) +
                              "/" + std::to_string(kWinUsbSdkIters) +
                              " exit=" + std::to_string(exitCode));
                    if (exitCode != 0u) {
                        return fail_with("winusb_sdk_test_failed_exit=" + std::to_string(exitCode) +
                                         "_iter=" + std::to_string(iter));
                    }
                    ++winusbSdkItersPassed;
                }
            }
        }

        if (tc.personality == PL_VUSB_PERSONALITY_COMPOSITE) {
            bool mi0Ok = vusb_wait_pnp_composite_child(tc.pid, L"MI_00", L"usbprint", 8000);
            trace_log(std::string("vusb:composite_mi00 bound=") + (mi0Ok ? "1" : "0"));
            bool mi1Ok = vusb_wait_pnp_composite_child(tc.pid, L"MI_01", L"usbser", 8000);
            trace_log(std::string("vusb:composite_mi01 bound=") + (mi1Ok ? "1" : "0"));
        }
        broker.wait_device_quiescent(tc.deviceId, 800u, 6000u);
        {
            std::lock_guard<std::mutex> execLk(broker.urbExecMtx);
            uint8_t detFlags[4]{};
            pl_le32_write(detFlags, 0u);
            PlContractHeader dResp{};
            DWORD dErr = 0;
            if (!send_contract_frame_dev(hCtl, 1u, tc.deviceId, PL_FAMILY_USB, PL_USB_OP_DETACH_DEVICE, nextReq++,
                                         detFlags, sizeof(detFlags), &dResp, nullptr, &dErr, 15000u)) {
                return fail_with(std::string("detach_failed_") + tc.label + "_err=" + std::to_string(dErr));
            }
            {
                std::lock_guard<std::mutex> lk(broker.mtx);
                (void)pl_vusb_controller_detach_device(broker.sim.get(), tc.deviceId, false, nullptr);
            }
            broker.drop_held_for_device(tc.deviceId);
        }
        if (!vusb_wait_pnp_gone(tc.pid, 15000)) {
            return fail_with(std::string("detach_still_present_") + tc.label);
        }
    }
    if (!firstBindErr.empty()) {
        return fail_with(firstBindErr + "_bound=" + boundSummary);
    }

    /* 5. EvtFileCleanup auto-detaches ports owned by closed handle */
    mark("5_file_cleanup");
    {
        HANDLE hTemp = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OVERLAPPED, nullptr);
        if (hTemp == INVALID_HANDLE_VALUE) {
            return fail_with("open_htemp_failed=" + std::to_string(GetLastError()));
        }
        PlVUsbAttachPayload ap{};
        ap.port_index = 6u;
        ap.personality = static_cast<uint8_t>(PL_VUSB_PERSONALITY_VENDOR_BULK);
        ap.speed = static_cast<uint8_t>(PL_VUSB_SPEED_HIGH);
        ap.flags = PL_VUSB_ATTACH_FLAG_LOOPBACK;
        ap.vid = PL_VUSB_VID_SYNTHETIC;
        ap.pid = PL_VUSB_PID_VENDOR_BULK;
        {
            std::lock_guard<std::mutex> lk(broker.mtx);
            (void)pl_vusb_controller_attach_port(broker.sim.get(), 106u, &ap, nullptr, nullptr, nullptr, nullptr);
        }
        uint8_t apRaw[PL_VUSB_ATTACH_PAYLOAD_SIZE]{};
        pl_vusb_attach_payload_encode(&ap, apRaw, sizeof(apRaw));
        PlContractHeader aResp{};
        DWORD aErr = 0;
        if (!send_contract_frame_dev(hTemp, 9u, 106u, PL_FAMILY_USB, PL_USB_OP_ATTACH_DEVICE, nextReq++,
                                     apRaw, sizeof(apRaw), &aResp, nullptr, &aErr, 15000u)) {
            CloseHandle(hTemp);
            return fail_with("cleanup_attach_failed=" + std::to_string(aErr));
        }
        std::wstring ci, cs; ULONG cp = 0;
        bool appeared = vusb_find_pnp_child(PL_VUSB_PID_VENDOR_BULK, nullptr, &ci, &cs, &cp, 10000);
        broker.wait_device_quiescent(106u, 800u, 5000u);
        {
            std::lock_guard<std::mutex> execLk(broker.urbExecMtx);
            CloseHandle(hTemp);
            {
                std::lock_guard<std::mutex> lk(broker.mtx);
                (void)pl_vusb_controller_detach_device(broker.sim.get(), 106u, true, nullptr);
            }
            broker.drop_held_for_device(106u);
        }
        if (!appeared) {
            return fail_with("cleanup_child_never_appeared");
        }
        if (!vusb_wait_pnp_gone(PL_VUSB_PID_VENDOR_BULK, 15000)) {
            return fail_with("cleanup_child_remained_after_close");
        }
    }

    /* 6. Stop broker thread cleanly */
    mark("6_broker_stop");
    broker.stop_and_join();

    /* 7. Controller surprise removal (PL_OP_DEVICE_REMOVE device_id=0) + restart + HELLO */
    mark("7_surprise_remove");
    {
        auto* pStRem = pend_poll_start(hCtl, 1u, 8200u);
        PlDeviceRemoveReq remReq{0u, PL_DEVICE_REMOVE_FLAG_SURPRISE, 0u};
        uint8_t remRaw[PL_DEVICE_REMOVE_SIZE]{};
        pl_device_remove_encode(&remReq, remRaw, sizeof(remRaw));
        PlContractHeader remResp{};
        DWORD remErr = 0;
        if (!send_contract_frame_dev(hCtl, 1u, 0u, PL_FAMILY_CONTROL, PL_OP_DEVICE_REMOVE, nextReq++,
                                     remRaw, sizeof(remRaw), &remResp, nullptr, &remErr, 15000u)) {
            if (pStRem) {
                BOOL dg = FALSE; DWORD dbr = 0, de = 0;
                CancelIoEx(hCtl, &pStRem->ov);
                pend_poll_wait_and_free(hCtl, pStRem, 1000u, &dg, &dbr, &de);
            }
            return fail_with("device_remove_failed=" + std::to_string(remErr));
        }
        if (pStRem) {
            BOOL gok = FALSE; DWORD pbr = 0, perr = 0;
            (void)pend_poll_wait_and_free(hCtl, pStRem, 3000u, &gok, &pbr, &perr);
        }
        CloseHandle(hCtl);
        *ioHandle = INVALID_HANDLE_VALUE;
        Sleep(500);

        mark("7_restart");
        if (!restart_devnode_if_needed(spec.hwId, 20000)) {
            return fail_with("post_surprise_restart_failed");
        }
        std::wstring newCtl;
        for (int i = 0; i < 40 && newCtl.empty(); ++i) {
            newCtl = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
            if (newCtl.empty()) Sleep(250);
        }
        if (newCtl.empty()) return fail_with("post_surprise_ctl_missing");
        *ctlPath = newCtl;
        HANDLE hNew = CreateFileW(ctlPath->c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OVERLAPPED, nullptr);
        if (hNew == INVALID_HANDLE_VALUE) {
            return fail_with("post_surprise_open_failed=" + std::to_string(GetLastError()));
        }
        *ioHandle = hNew;
        PlHelloPayload hp{PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MAJOR, PL_CONTRACT_VERSION_MINOR, 0u,
                          PL_CONTRACT_MAX_PAYLOAD, spec.expectedFidelity,
                          PL_CCAP_USB | PL_CCAP_FAULT_INJECT | PL_CCAP_CANCEL | PL_CCAP_EVENTS};
        uint8_t hBody[PL_HELLO_PAYLOAD_SIZE]{};
        pl_hello_encode(&hp, hBody, sizeof(hBody));
        PlContractHeader h2Resp{};
        DWORD h2Err = 0;
        if (!send_contract_frame_dev(hNew, 3u, 1u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
                                     hBody, sizeof(hBody), &h2Resp, nullptr, &h2Err)) {
            return fail_with("post_surprise_hello_failed=" + std::to_string(h2Err));
        }
    }

    const uint64_t compFailCount = broker.urbsCompFailed.load();
    std::string firstErr;
    if (compFailCount > 0u) {
        std::lock_guard<std::mutex> lk(broker.mtx);
        firstErr = broker.firstCompFail;
    }
    std::string gateReason;
    if (!check_comp_fail_gate(compFailCount, firstErr, &gateReason)) {
        return fail_with(gateReason);
    }

    *outDetail = "bound=[" + boundSummary + "];winusb_bulk=" + (winusbBulkOk ? "1" : "0") +
                 ";winusb_to_cancel=" + (winusbTimeoutCancelOk ? "1" : "0") +
                 ";winusb_iters=" + std::to_string(winusbSdkItersPassed) + "/" +
                 std::to_string((g_winUsbTestExe && *g_winUsbTestExe) ? kWinUsbSdkIters : 0) +
                 ";urbs=" + std::to_string(broker.urbsHandled.load()) + "/" +
                 std::to_string(broker.urbsCompleted.load()) +
                 ";comp_fail=" + std::to_string(compFailCount) +
                 ";cancels=" + std::to_string(broker.urbsCancelled.load()) + ";cleanup_surprise_ok";
    return winusbBulkOk && winusbTimeoutCancelOk && compFailCount == 0u;
}

static bool run_driver_tests(const DriverSpec& spec,
                             const std::wstring& instIdW,
                             bool started,
                             std::wstring* outCtlPath,
                             std::wstring* outClassIfacePath,
                             bool* outHelloOk,
                             DWORD* outHelloErr,
                             uint32_t* outNegFidelity,
                             bool* outExtraOk,
                             std::string* outExtraDetail) {
    *outHelloOk = false;
    *outHelloErr = 0;
    *outNegFidelity = 0;
    *outExtraOk = false;
    outExtraDetail->clear();
    outCtlPath->clear();
    outClassIfacePath->clear();

    if (!started) {
        *outExtraDetail = "devnode_not_started";
        return false;
    }

    if (spec.ctlSymlink) {
        *outCtlPath = spec.ctlSymlink;
    } else if (spec.ctlIfaceGuid) {
        for (int attempt = 0; attempt < 20 && outCtlPath->empty(); ++attempt) {
            *outCtlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
            if (outCtlPath->empty()) Sleep(250);
        }
        if (!outCtlPath->empty() && spec.ctlRefSuffix && !ends_with_ci(*outCtlPath, spec.ctlRefSuffix)) {
            *outCtlPath += spec.ctlRefSuffix;
        }
    }

    if (std::strcmp(spec.name, "pl_vserial") == 0) {
        *outClassIfacePath = find_interface_for_instance(PL_GUID_DEVINTERFACE_COMPORT, instIdW.c_str());
    } else if (std::strcmp(spec.name, "pl_vnet") == 0) {
        for (int attempt = 0; attempt < 20 && outClassIfacePath->empty(); ++attempt) {
            *outClassIfacePath = find_interface_for_instance(PL_GUID_DEVINTERFACE_NET, instIdW.c_str());
            if (outClassIfacePath->empty()) Sleep(250);
        }
    } else if (std::strcmp(spec.name, "pl_vhid") == 0) {
        *outClassIfacePath = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, PL_VHID_PID_VENDOR_8B, 5000);
    }

    if (outCtlPath->empty()) {
        *outHelloErr = ERROR_FILE_NOT_FOUND;
        *outExtraDetail = "control_interface_missing";
        return false;
    }

    std::wstring* outComPort = nullptr;
    (void)outComPort;
    const bool isVHid = (std::strcmp(spec.name, "pl_vhid") == 0);
    const bool isVSerial = (std::strcmp(spec.name, "pl_vserial") == 0);
    const bool isVNet = (std::strcmp(spec.name, "pl_vnet") == 0);
    const bool isVUsb = (std::strcmp(spec.name, "pl_vusb") == 0);
    const bool useOverlapped = isVHid || isVSerial || isVNet || isVUsb;
    HANDLE h = CreateFileW(
        outCtlPath->c_str(),
        GENERIC_READ | GENERIC_WRITE,
        useOverlapped ? (FILE_SHARE_READ | FILE_SHARE_WRITE) : 0u,
        nullptr,
        OPEN_EXISTING,
        useOverlapped ? FILE_FLAG_OVERLAPPED : FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *outHelloErr = GetLastError();
        *outExtraDetail = "open_ctl_failed";
        return false;
    }

    PlHelloPayload hp{};
    hp.min_major = PL_CONTRACT_VERSION_MAJOR;
    hp.max_major = PL_CONTRACT_VERSION_MAJOR;
    hp.preferred_minor = PL_CONTRACT_VERSION_MINOR;
    hp.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
    hp.fidelity_level = spec.expectedFidelity;
    hp.capability_mask = isVHid
        ? (PL_CCAP_EXTENSIONS | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT)
        : (isVSerial
            ? (PL_CCAP_SERIAL | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT)
            : (isVNet
                ? (PL_CCAP_NETWORK | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT)
                : (isVUsb
                    ? (PL_CCAP_USB | PL_CCAP_CANCEL | PL_CCAP_EVENTS | PL_CCAP_FAULT_INJECT)
                    : PL_CCAP_EXTENSIONS)));

    uint8_t helloBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, helloBody, sizeof(helloBody));

    PlContractHeader respHdr{};
    std::vector<uint8_t> respPayload;
    *outHelloOk = send_contract_frame_ex(
        h, useOverlapped, 1u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
        helloBody, sizeof(helloBody), &respHdr, &respPayload, outHelloErr);
    if (*outHelloOk) {
        PlHelloPayload neg{};
        if (pl_hello_decode(respPayload.data(), respPayload.size(), &neg) == PL_CSTATUS_OK) {
            *outNegFidelity = neg.fidelity_level;
        }
    }

    if (isVHid) {
        if (*outHelloOk) {
            *outExtraOk = run_vhid_complete_suite(spec, instIdW, &h, outCtlPath, outClassIfacePath, outExtraDetail);
        } else {
            *outExtraDetail = "hello_failed_before_vhid_suite";
        }
    } else if (isVSerial) {
        if (*outHelloOk) {
            std::wstring comPortW;
            *outExtraOk = run_vserial_complete_suite(spec, instIdW, &h, outCtlPath, outClassIfacePath, &comPortW, outExtraDetail);
            if (!comPortW.empty() && *outExtraOk) {
                *outExtraDetail += ";com=" + utf8_from_wide(comPortW.c_str());
            }
        } else {
            *outExtraDetail = "hello_failed_before_vserial_suite";
        }
    } else if (isVNet) {
        if (*outHelloOk) {
            *outExtraOk = run_vnet_complete_suite(spec, instIdW, &h, outCtlPath, outClassIfacePath, outExtraDetail);
        } else {
            *outExtraDetail = "hello_failed_before_vnet_suite";
        }
    } else if (isVUsb) {
        if (*outHelloOk) {
            *outExtraOk = run_vusb_complete_suite(spec, instIdW, &h, outCtlPath, outExtraDetail);
        } else {
            *outExtraDetail = "hello_failed_before_vusb_suite";
        }
    } else {
        *outExtraOk = true;
        *outExtraDetail = "none";
    }

    if (h != INVALID_HANDLE_VALUE) {
        trace_log("final_close_ctl_enter");
        CloseHandle(h);
        trace_log("final_close_ctl_exit");
    }
    return *outHelloOk && *outExtraOk;
}

static int cmd_install_and_test(const DriverSpec& spec, const wchar_t* infPath, bool runTests = true, bool createExtra = false) {
    trace_log(std::string("install_and_test_enter:") + spec.name);
    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    bool foundExisting = (!createExtra) && find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW);
    bool created = !foundExisting;
    DWORD createErr = 0;

    if (!foundExisting) {
        hInfo = SetupDiCreateDeviceInfoList(spec.classGuid, nullptr);
        if (hInfo == INVALID_HANDLE_VALUE) {
            createErr = GetLastError();
        } else {
            did.cbSize = sizeof(did);
            if (!SetupDiCreateDeviceInfoW(
                    hInfo, spec.hwId + 5, spec.classGuid, spec.desc, nullptr, DICD_GENERATE_ID, &did)) {
                createErr = GetLastError();
            } else {
                std::vector<wchar_t> multi(std::wcslen(spec.hwId) + 2, L'\0');
                std::memcpy(multi.data(), spec.hwId, std::wcslen(spec.hwId) * sizeof(wchar_t));
                if (!SetupDiSetDeviceRegistryPropertyW(
                        hInfo, &did, SPDRP_HARDWAREID,
                        reinterpret_cast<const BYTE*>(multi.data()),
                        static_cast<DWORD>(multi.size() * sizeof(wchar_t)))) {
                    createErr = GetLastError();
                } else if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, hInfo, &did)) {
                    createErr = GetLastError();
                }
            }
        }
    }

    BOOL updated = FALSE;
    DWORD updateErr = 0;
    BOOL diOk = FALSE;
    DWORD diErr = 0;
    BOOL rebootReq = FALSE;
    ULONG dnStatus = 0;
    ULONG dnProblem = 0;
    CONFIGRET cr = CR_FAILURE;

    if (createErr == 0) {
        if (foundExisting) {
            cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
        }
        bool alreadyStarted = foundExisting && cr == CR_SUCCESS && ((dnStatus & 0x0Au) == 0x0Au) && dnProblem == 0u;
        if (!alreadyStarted) {
            updated = UpdateDriverForPlugAndPlayDevicesW(
                nullptr, spec.hwId, infPath, INSTALLFLAG_FORCE, &rebootReq);
            updateErr = updated ? ERROR_SUCCESS : GetLastError();
            if (!updated) {
                BOOL diReboot = FALSE;
                diOk = DiInstallDevice(nullptr, hInfo, &did, nullptr, 0, &diReboot);
                diErr = diOk ? ERROR_SUCCESS : GetLastError();
                if (diReboot) rebootReq = TRUE;
            }
            for (int t = 0; t < 25; ++t) {
                cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
                if (cr == CR_SUCCESS && (dnStatus & 0x0Au) == 0x0Au && dnProblem == 0u) {
                    break;
                }
                Sleep(400);
            }
        } else {
            updated = TRUE;
        }
        wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
        if (CM_Get_Device_IDW(did.DevInst, idBuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
            instIdW = idBuf;
        }
    }

    if (hInfo != INVALID_HANDLE_VALUE) {
        SetupDiDestroyDeviceInfoList(hInfo);
    }

    bool started = (createErr == 0) && (updated || diOk) && (cr == CR_SUCCESS) &&
                   ((dnStatus & 0x0Au) == 0x0Au) && (dnProblem == 0u);

    std::wstring ctlPath;
    std::wstring classIfacePath;
    bool helloOk = false;
    DWORD helloErr = 0;
    uint32_t negFidelity = 0;
    bool extraOk = false;
    std::string extraDetail;

    if (runTests) {
        run_driver_tests(
            spec, instIdW, started,
            &ctlPath, &classIfacePath, &helloOk, &helloErr, &negFidelity, &extraOk, &extraDetail);
        trace_log("install_and_test_after_tests:" + extraDetail);
    } else {
        extraDetail = "install_only_tests_deferred";
        trace_log("install_only_done");
    }

    std::printf(
        "{\"mode\":\"install-and-test\",\"driver\":\"%s\",\"created\":%s,\"create_err\":%lu,"
        "\"instance_id\":\"%s\",\"update_ok\":%s,\"update_err\":%lu,\"di_ok\":%s,\"di_err\":%lu,"
        "\"reboot_required\":%s,\"cm_ret\":%lu,\"devnode_status\":%lu,\"problem_number\":%lu,"
        "\"started\":%s,\"ctl_path\":\"%s\",\"class_iface_path\":\"%s\","
        "\"hello_ok\":%s,\"hello_err\":%lu,\"negotiated_fidelity\":%lu,"
        "\"extra_ok\":%s,\"extra_detail\":\"%s\"}\n",
        spec.name,
        created ? "true" : "false",
        createErr,
        json_escape(utf8_from_wide(instIdW.c_str())).c_str(),
        updated ? "true" : "false", updateErr,
        diOk ? "true" : "false", diErr,
        rebootReq ? "true" : "false",
        static_cast<unsigned long>(cr),
        static_cast<unsigned long>(dnStatus),
        static_cast<unsigned long>(dnProblem),
        started ? "true" : "false",
        json_escape(utf8_from_wide(ctlPath.c_str())).c_str(),
        json_escape(utf8_from_wide(classIfacePath.c_str())).c_str(),
        helloOk ? "true" : "false",
        helloErr,
        static_cast<unsigned long>(negFidelity),
        extraOk ? "true" : "false",
        json_escape(extraDetail).c_str());

    return started ? 0 : 1;
}

static int cmd_test_only(const DriverSpec& spec) {
    trace_log(std::string("test_only_enter:") + spec.name);
    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    bool found = find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW);
    ULONG dnStatus = 0;
    ULONG dnProblem = 0;
    CONFIGRET cr = CR_FAILURE;
    if (found) {
        cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
        SetupDiDestroyDeviceInfoList(hInfo);
    }
    bool started = found && (cr == CR_SUCCESS) && ((dnStatus & 0x0Au) == 0x0Au) && (dnProblem == 0u);

    std::wstring ctlPath;
    std::wstring classIfacePath;
    bool helloOk = false;
    DWORD helloErr = 0;
    uint32_t negFidelity = 0;
    bool extraOk = false;
    std::string extraDetail;

    bool ok = run_driver_tests(
        spec, instIdW, started,
        &ctlPath, &classIfacePath, &helloOk, &helloErr, &negFidelity, &extraOk, &extraDetail);

    std::printf(
        "{\"mode\":\"test-only\",\"driver\":\"%s\",\"found\":%s,\"instance_id\":\"%s\","
        "\"started\":%s,\"devnode_status\":%lu,\"problem_number\":%lu,"
        "\"ctl_path\":\"%s\",\"class_iface_path\":\"%s\","
        "\"hello_ok\":%s,\"hello_err\":%lu,\"negotiated_fidelity\":%lu,"
        "\"extra_ok\":%s,\"extra_detail\":\"%s\",\"ok\":%s}\n",
        spec.name,
        found ? "true" : "false",
        json_escape(utf8_from_wide(instIdW.c_str())).c_str(),
        started ? "true" : "false",
        static_cast<unsigned long>(dnStatus),
        static_cast<unsigned long>(dnProblem),
        json_escape(utf8_from_wide(ctlPath.c_str())).c_str(),
        json_escape(utf8_from_wide(classIfacePath.c_str())).c_str(),
        helloOk ? "true" : "false",
        helloErr,
        static_cast<unsigned long>(negFidelity),
        extraOk ? "true" : "false",
        json_escape(extraDetail).c_str(),
        ok ? "true" : "false");

    return ok ? 0 : 1;
}

static int cmd_self_test_comp_fail() {
    std::string reason;
    bool ok = check_comp_fail_gate(1u, "vusb:comp_fail dev=105 tok=152 err=4294967290 signed=-6", &reason);
    if (!ok) {
        std::fprintf(stderr, "VUSB_COMP_FAIL_GATE_TRIPPED: %s\n", reason.c_str());
        return 1;
    }
    std::fprintf(stderr, "ERROR: comp_fail gate failed to reject simulated failure\n");
    return 0;
}

static int cmd_self_test_wait_mask_gate() {
    std::string reason;
    bool ok0 = check_wait_mask_rate_gate(200, 0, &reason);
    bool ok12 = check_wait_mask_rate_gate(200, 12, &reason);
    bool fail13 = !check_wait_mask_rate_gate(200, 13, &reason);
    bool failZeroTrials = !check_wait_mask_rate_gate(0, 0, &reason);
    if (ok0 && ok12 && fail13 && failZeroTrials) {
        std::printf("VSERIAL_WAIT_MASK_GATE_SELF_TEST_OK (boundary 12/200=pass, 13/200=fail)\n");
        return 0;
    }
    std::fprintf(stderr, "ERROR: wait_mask gate self-test failed (ok0=%d ok12=%d fail13=%d failZero=%d)\n",
                 ok0 ? 1 : 0, ok12 ? 1 : 0, fail13 ? 1 : 0, failZeroTrials ? 1 : 0);
    return 1;
}

static bool has_pl_vusb_ancestor(DEVINST startInst) {
    DEVINST cur = startInst;
    for (int depth = 0; depth < 4; ++depth) {
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) break;
        wchar_t pbuf[MAX_DEVICE_ID_LEN] = {};
        if (CM_Get_Device_IDW(parent, pbuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
            std::wstring pidStr(pbuf);
            if (icontains_w(pidStr, L"ROOT\\PERIPHERALLINK_VUSBCONTROLLER\\")) {
                return true;
            }
        }
        cur = parent;
    }
    return false;
}

static int cmd_bind_winusb_compat(const wchar_t* compatId, const wchar_t* infPath) {
    if (!compatId || !*compatId || !infPath || !*infPath) {
        std::printf("{\"ok\":false,\"error\":\"missing_compat_or_inf\"}\n");
        return 2;
    }
    HDEVINFO hInfo = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (hInfo == INVALID_HANDLE_VALUE) {
        std::printf("{\"ok\":false,\"error\":\"setupdi_enum_failed\",\"win32\":%lu}\n", GetLastError());
        return 1;
    }

    SP_DEVINFO_DATA did{};
    did.cbSize = sizeof(did);
    bool matched = false;
    DWORD idx = 0;
    for (;; ++idx) {
        SP_DEVINFO_DATA curDid{};
        curDid.cbSize = sizeof(curDid);
        if (!SetupDiEnumDeviceInfo(hInfo, idx, &curDid)) break;
        DWORD regType = 0;
        DWORD need = 0;
        SetupDiGetDeviceRegistryPropertyW(hInfo, &curDid, SPDRP_COMPATIBLEIDS, &regType, nullptr, 0, &need);
        if (need == 0 || need > 16384u) continue;
        std::vector<wchar_t> buf(need / sizeof(wchar_t) + 2u, L'\0');
        if (!SetupDiGetDeviceRegistryPropertyW(
                hInfo, &curDid, SPDRP_COMPATIBLEIDS, &regType,
                reinterpret_cast<PBYTE>(buf.data()), need, nullptr)) {
            continue;
        }
        const wchar_t* p = buf.data();
        bool idMatch = false;
        while (*p) {
            if (iequals_w(p, compatId)) {
                idMatch = true;
                break;
            }
            p += std::wcslen(p) + 1u;
        }
        if (idMatch) {
            did = curDid;
            matched = true;
            break;
        }
    }

    if (!matched) {
        SetupDiDestroyDeviceInfoList(hInfo);
        std::printf("{\"ok\":false,\"error\":\"compat_device_not_found\"}\n");
        return 1;
    }

    if (has_pl_vusb_ancestor(did.DevInst)) {
        SetupDiDestroyDeviceInfoList(hInfo);
        std::printf("{\"ok\":false,\"parent_is_pl_vusb\":true,\"error\":\"matched_devnode_under_pl_vusb\"}\n");
        return 1;
    }

    BOOL rebootReq = FALSE;
    BOOL diOk = FALSE;
    DWORD diErr = 0;
    SP_DEVINSTALL_PARAMS_W ip{};
    ip.cbSize = sizeof(ip);
    if (SetupDiGetDeviceInstallParamsW(hInfo, &did, &ip)) {
        ip.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
        wcsncpy_s(ip.DriverPath, MAX_PATH, infPath, _TRUNCATE);
        if (SetupDiSetDeviceInstallParamsW(hInfo, &did, &ip)) {
            if (SetupDiBuildDriverInfoList(hInfo, &did, SPDIT_COMPATDRIVER)) {
                SP_DRVINFO_DATA_W drv{};
                drv.cbSize = sizeof(drv);
                if (SetupDiEnumDriverInfoW(hInfo, &did, SPDIT_COMPATDRIVER, 0, &drv)) {
                    diOk = DiInstallDevice(nullptr, hInfo, &did, &drv, 0, &rebootReq);
                    diErr = diOk ? ERROR_SUCCESS : GetLastError();
                } else {
                    diErr = GetLastError();
                }
                SetupDiDestroyDriverInfoList(hInfo, &did, SPDIT_COMPATDRIVER);
            } else {
                diErr = GetLastError();
            }
        } else {
            diErr = GetLastError();
        }
    } else {
        diErr = GetLastError();
    }

    BOOL updOk = FALSE;
    DWORD updErr = 0;
    if (!diOk) {
        updOk = UpdateDriverForPlugAndPlayDevicesW(nullptr, compatId, infPath, INSTALLFLAG_FORCE, &rebootReq);
        updErr = updOk ? ERROR_SUCCESS : GetLastError();
    }

    ULONG dnStatus = 0;
    ULONG dnProblem = 0xFFFFFFFFu;
    std::wstring svcW;
    bool boundOk = false;
    for (int t = 0; t < 20; ++t) {
        CONFIGRET cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
        wchar_t sbuf[256] = {};
        DWORD stype = 0;
        DWORD sneed = 0;
        if (SetupDiGetDeviceRegistryPropertyW(
                hInfo, &did, SPDRP_SERVICE, &stype,
                reinterpret_cast<PBYTE>(sbuf), static_cast<DWORD>(sizeof(sbuf) - sizeof(wchar_t)), &sneed)) {
            svcW = sbuf;
        }
        if (cr == CR_SUCCESS && dnProblem == 0u && iequals_w(svcW.c_str(), L"winusb")) {
            boundOk = true;
            break;
        }
        Sleep(500);
    }

    SetupDiDestroyDeviceInfoList(hInfo);
    std::string svcUtf8 = utf8_from_wide(svcW.c_str());
    if (boundOk) {
        std::printf("{\"ok\":true,\"service\":\"%s\",\"problem\":0,\"parent_is_pl_vusb\":false,\"reboot_required\":%s,\"di_ok\":%s,\"upd_ok\":%s}\n",
                    json_escape(svcUtf8).c_str(),
                    rebootReq ? "true" : "false",
                    diOk ? "true" : "false",
                    updOk ? "true" : "false");
        return 0;
    }
    std::printf("{\"ok\":false,\"service\":\"%s\",\"problem\":%lu,\"parent_is_pl_vusb\":false,\"reboot_required\":%s,\"di_ok\":%s,\"di_err\":%lu,\"upd_ok\":%s,\"upd_err\":%lu}\n",
                json_escape(svcUtf8).c_str(),
                dnProblem,
                rebootReq ? "true" : "false",
                diOk ? "true" : "false",
                diErr,
                updOk ? "true" : "false",
                updErr);
    return 1;
}

static int cmd_remove(const DriverSpec& spec) {
    trace_log(std::string("remove_enter:") + spec.name);
    int removedCount = 0;
    bool allRemoved = true;
    for (int iter = 0; iter < 16; ++iter) {
        HDEVINFO hInfo = INVALID_HANDLE_VALUE;
        SP_DEVINFO_DATA did{};
        std::wstring instIdW;
        if (!find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW)) {
            trace_log("remove_no_more_devnode");
            break;
        }
        trace_log("remove_di_uninstall_call:" + utf8_from_wide(instIdW.c_str()));
        BOOL needReboot = FALSE;
        bool removed = DiUninstallDevice(nullptr, hInfo, &did, 0, &needReboot) ||
                       SetupDiCallClassInstaller(DIF_REMOVE, hInfo, &did);
        trace_log(std::string("remove_di_uninstall_ret=") + (removed ? "true" : "false"));
        SetupDiDestroyDeviceInfoList(hInfo);
        if (removed) {
            removedCount++;
        } else {
            allRemoved = false;
            break;
        }
    }
    trace_log("remove_exit");
    std::printf("{\"mode\":\"remove\",\"driver\":\"%s\",\"removed_count\":%d,\"ok\":%s}\n",
                spec.name, removedCount, allRemoved ? "true" : "false");
    return allRemoved ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    g_traceStartTick = GetTickCount64();
    const wchar_t* mode = nullptr;
    const wchar_t* driverName = nullptr;
    const wchar_t* infPath = nullptr;
    const wchar_t* compatId = nullptr;
    const wchar_t* riTriggerFile = nullptr;
    const wchar_t* stopFile = nullptr;
    const wchar_t* guestIpW = nullptr;
    const wchar_t* macW = nullptr;
    const wchar_t* wireHostW = nullptr;
    uint16_t wirePort = 0u;
    DWORD durationMs = 20000u;
    bool keepIp = false;
    for (int i = 1; i < argc; ++i) {
        if (iequals_w(argv[i], L"--self-test-comp-fail")) {
            return cmd_self_test_comp_fail();
        }
        if (iequals_w(argv[i], L"--self-test-wait-mask-gate")) {
            return cmd_self_test_wait_mask_gate();
        }
        if (iequals_w(argv[i], L"--bind-winusb-compat") && i + 1 < argc) {
            mode = argv[i];
            compatId = argv[++i];
        } else if (iequals_w(argv[i], L"--install-and-test") ||
            iequals_w(argv[i], L"--install-only") ||
            iequals_w(argv[i], L"--install-extra") ||
            iequals_w(argv[i], L"--test-only") ||
            iequals_w(argv[i], L"--remove") ||
            iequals_w(argv[i], L"--vserial-bridge") ||
            iequals_w(argv[i], L"--vserial-nullmodem") ||
            iequals_w(argv[i], L"--vnet-bridge") ||
            iequals_w(argv[i], L"--vnet-wire-bridge")) {
            mode = argv[i];
        } else if (iequals_w(argv[i], L"--driver") && i + 1 < argc) {
            driverName = argv[++i];
        } else if (iequals_w(argv[i], L"--inf") && i + 1 < argc) {
            infPath = argv[++i];
        } else if (iequals_w(argv[i], L"--trace-file") && i + 1 < argc) {
            g_traceFilePath = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-test") && i + 1 < argc) {
            g_winUsbTestExe = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-json") && i + 1 < argc) {
            g_winUsbJsonOut = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-run-id") && i + 1 < argc) {
            g_winUsbRunId = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-lab-commit") && i + 1 < argc) {
            g_winUsbLabCommit = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-sdk-commit") && i + 1 < argc) {
            g_winUsbSdkCommit = argv[++i];
        } else if (iequals_w(argv[i], L"--winusb-rig") && i + 1 < argc) {
            g_winUsbRig = argv[++i];
        } else if (iequals_w(argv[i], L"--ri-trigger-file") && i + 1 < argc) {
            riTriggerFile = argv[++i];
        } else if (iequals_w(argv[i], L"--stop-file") && i + 1 < argc) {
            stopFile = argv[++i];
        } else if (iequals_w(argv[i], L"--keep-ip")) {
            keepIp = true;
        } else if (iequals_w(argv[i], L"--guest-ip") && i + 1 < argc) {
            guestIpW = argv[++i];
        } else if (iequals_w(argv[i], L"--mac") && i + 1 < argc) {
            macW = argv[++i];
        } else if (iequals_w(argv[i], L"--wire-host") && i + 1 < argc) {
            wireHostW = argv[++i];
        } else if (iequals_w(argv[i], L"--wire-port") && i + 1 < argc) {
            unsigned long vp = std::wcstoul(argv[++i], nullptr, 10);
            if (vp >= 1u && vp <= 65535u) wirePort = static_cast<uint16_t>(vp);
        } else if (iequals_w(argv[i], L"--duration-ms") && i + 1 < argc) {
            const wchar_t* raw = argv[++i];
            wchar_t* endp = nullptr;
            errno = 0;
            unsigned long v = std::wcstoul(raw, &endp, 10);
            if (!raw[0] || !endp || *endp != L'\0' || errno == ERANGE || v == 0u || v > 3600000u) {
                std::fwprintf(stderr, L"Invalid --duration-ms '%ls' (expected 1..3600000)\n", raw);
                return 2;
            }
            durationMs = static_cast<DWORD>(v);
        }
    }
    if (mode && iequals_w(mode, L"--bind-winusb-compat")) {
        return cmd_bind_winusb_compat(compatId, infPath);
    }
    if (!mode || !driverName) {
        std::fwprintf(stderr, L"Usage:\n  hosted_driver_load.exe --install-and-test --driver <name> --inf <path>\n  hosted_driver_load.exe --test-only --driver <name>\n  hosted_driver_load.exe --remove --driver <name>\n");
        return 2;
    }
    const DriverSpec* spec = find_spec(driverName);
    if (!spec) {
        std::fwprintf(stderr, L"Unknown driver: %ls\n", driverName);
        return 2;
    }
    if (iequals_w(mode, L"--install-and-test") || iequals_w(mode, L"--install-only") || iequals_w(mode, L"--install-extra")) {
        if (!infPath) {
            std::fwprintf(stderr, L"--inf is required with %ls\n", mode);
            return 2;
        }
        return cmd_install_and_test(*spec, infPath, iequals_w(mode, L"--install-and-test"), iequals_w(mode, L"--install-extra"));
    }
    if (iequals_w(mode, L"--test-only")) {
        return cmd_test_only(*spec);
    }
    if (iequals_w(mode, L"--remove")) {
        return cmd_remove(*spec);
    }
    if (iequals_w(mode, L"--vserial-bridge")) {
        return cmd_vserial_bridge(*spec, durationMs);
    }
    if (iequals_w(mode, L"--vserial-nullmodem")) {
        return cmd_vserial_nullmodem(*spec, durationMs, riTriggerFile);
    }
    if (iequals_w(mode, L"--vnet-bridge")) {
        return cmd_vnet_bridge(*spec, durationMs, stopFile);
    }
    if (iequals_w(mode, L"--vnet-wire-bridge")) {
        return cmd_vnet_wire_bridge(*spec, guestIpW, macW, wireHostW, wirePort, durationMs, stopFile, keepIp);
    }
    return 2;
}
