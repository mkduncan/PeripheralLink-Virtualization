#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <winioctl.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <initguid.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"
#include "pl_vhid.h"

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
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) {
        *outErr = GetLastError();
        return false;
    }
    BOOL ok = DeviceIoControl(
        h, ioctlCode, const_cast<void*>(inBuf), inSize, outBuf, outSize, outBytes, &ov);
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
            GetOverlappedResult(h, &ov, outBytes, TRUE);
            *outErr = (w == WAIT_TIMEOUT) ? ERROR_TIMEOUT : GetLastError();
            CloseHandle(ov.hEvent);
            return false;
        }
        if (!GetOverlappedResult(h, &ov, outBytes, FALSE)) {
            *outErr = GetLastError();
            CloseHandle(ov.hEvent);
            return false;
        }
    }
    CloseHandle(ov.hEvent);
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

static bool send_contract_frame(HANDLE h,
                                uint16_t familyId,
                                uint16_t opCode,
                                uint32_t reqId,
                                const uint8_t* payload,
                                size_t payloadLen,
                                PlContractHeader* outRespHdr,
                                std::vector<uint8_t>* outPayload,
                                DWORD* outErr) {
    return send_contract_frame_ex(
        h, false, 1u, familyId, opCode, reqId, payload, payloadLen, outRespHdr, outPayload, outErr);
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
                SetupDiDestroyDeviceInfoList(hInfo);
                return true;
            }
            if (!toggledDisable && (dnProblem != 0u || (attempt >= 6 && (dnStatus & 0x08u) == 0u))) {
                SP_PROPCHANGE_PARAMS pcp{};
                pcp.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
                pcp.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
                pcp.StateChange = DICS_DISABLE;
                pcp.Scope = DICS_FLAG_GLOBAL;
                if (SetupDiSetClassInstallParamsW(hInfo, &did, &pcp.ClassInstallHeader, sizeof(pcp))) {
                    SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, hInfo, &did);
                }
                Sleep(250);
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

    /* 1. PING round-trip */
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
            *outDetail = "vhid_ping_failed_err=" + std::to_string(pingErr);
            return false;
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

    std::string firstHidPath;
    for (const auto& ps : personalities) {
        DWORD opErr = 0;
        PlContractHeader pResp{};
        std::vector<uint8_t> pPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_PERSONALITY, nextReq++,
                &ps.id, 1u, &pResp, &pPay, &opErr) ||
            pPay.size() != 6u || pl_le16_read(pPay.data() + 3u) != ps.pid) {
            *outDetail = std::string("set_personality_failed_") + ps.label + "_err=" + std::to_string(opErr);
            return false;
        }

        std::vector<uint8_t> descPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
                nullptr, 0u, &pResp, &descPay, &opErr) || descPay.size() < 6u) {
            *outDetail = std::string("get_desc_failed_") + ps.label;
            return false;
        }

        std::wstring hidPath = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, ps.pid, 10000);
        if (hidPath.empty()) {
            *outDetail = std::string("hid_interface_missing_") + ps.label;
            return false;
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
            *outDetail = std::string("open_hidclass_failed_") + ps.label + "_err=" + std::to_string(e);
            return false;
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
            *outDetail = std::string("hid_caps_mismatch_") + ps.label +
                         "_got=" + std::to_string(caps.InputReportByteLength) + "/" +
                         std::to_string(caps.OutputReportByteLength) + "/" +
                         std::to_string(caps.FeatureReportByteLength);
            return false;
        }
        HidD_FlushQueue(hHidSync);

        /* 2a. Input report round-trip: OVERLAPPED ReadFile + PL_VHID_OP_SUBMIT_INPUT + HidD_GetInputReport */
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
            *outDetail = std::string("hid_readfile_start_failed_") + ps.label + "_err=" + std::to_string(rfErr);
            return false;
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
            *outDetail = std::string("submit_input_failed_") + ps.label + "_err=" + std::to_string(opErr);
            return false;
        }
        DWORD waitIn = WaitForSingleObject(ovIn.hEvent, 5000);
        BOOL resIn = (waitIn == WAIT_OBJECT_0) && GetOverlappedResult(hHidAsync, &ovIn, &inBytesRead, FALSE);
        CloseHandle(ovIn.hEvent);
        if (!resIn || inBytesRead != ps.inBytes || inGot != inExpected) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hid_input_roundtrip_mismatch_") + ps.label;
            return false;
        }

        std::vector<uint8_t> getInBuf(ps.inBytes, 0u);
        getInBuf[0] = ps.reportId;
        if (!HidD_GetInputReport(hHidSync, getInBuf.data(), static_cast<ULONG>(getInBuf.size())) ||
            getInBuf != inExpected) {
            DWORD e = GetLastError();
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hidd_get_input_failed_") + ps.label + "_err=" + std::to_string(e);
            return false;
        }

        /* 2b. Output report round-trip: OVERLAPPED IOCTL_PL_POLL_EVENT + OVERLAPPED WriteFile + synchronous WriteFile + READ_OUTPUT */
        uint64_t pollReqId = nextReq++;
        uint8_t pollReqFrame[PL_CONTRACT_HEADER_SIZE]{};
        size_t pollReqLen = 0;
        PlContractHeader pollHdr{};
        pl_contract_header_init(&pollHdr, PL_FAMILY_CONTROL, PL_OP_QUERY_CAPS, pollReqId, 1u, 1u);
        pl_contract_encode_frame(&pollHdr, nullptr, 0u, pollReqFrame, sizeof(pollReqFrame), &pollReqLen);

        uint8_t pollOutFrame[256]{};
        DWORD pollBytes = 0;
        OVERLAPPED ovPoll{};
        ovPoll.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL pollStarted = DeviceIoControl(
            hCtl, IOCTL_PL_POLL_EVENT, pollReqFrame, static_cast<DWORD>(pollReqLen),
            pollOutFrame, sizeof(pollOutFrame), &pollBytes, &ovPoll);
        DWORD pollStartErr = pollStarted ? ERROR_SUCCESS : GetLastError();
        if (!pollStarted && pollStartErr != ERROR_IO_PENDING) {
            CloseHandle(ovPoll.hEvent);
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("poll_start_output_failed_") + ps.label + "_err=" + std::to_string(pollStartErr);
            return false;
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
            CancelIoEx(hCtl, &ovPoll);
            WaitForSingleObject(ovPoll.hEvent, 1000);
            CloseHandle(ovPoll.hEvent);
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hid_writefile_failed_") + ps.label;
            return false;
        }

        DWORD waitPollOut = WaitForSingleObject(ovPoll.hEvent, 5000);
        BOOL resPollOut = (waitPollOut == WAIT_OBJECT_0) &&
                          GetOverlappedResult(hCtl, &ovPoll, &pollBytes, FALSE);
        CloseHandle(ovPoll.hEvent);
        PlContractHeader evHdr{};
        const uint8_t* evPay = nullptr;
        size_t evPayLen = 0;
        if (!resPollOut ||
            pl_contract_validate_frame(pollOutFrame, pollBytes, &evHdr, &evPay, &evPayLen) != PL_CSTATUS_OK ||
            (evHdr.flags & PL_CFLAG_EVENT) == 0u ||
            evHdr.family_id != PL_VHID_FAMILY_ID ||
            evHdr.op_code != PL_VHID_OP_WRITE_OUTPUT ||
            evPayLen != outExpected1.size() ||
            std::memcmp(evPay, outExpected1.data(), outExpected1.size()) != 0) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("poll_output_event_mismatch_") + ps.label;
            return false;
        }

        std::vector<uint8_t> readOutPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_OUTPUT, nextReq++,
                nullptr, 0u, &pResp, &readOutPay, &opErr) ||
            readOutPay != outExpected1) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("read_output_mismatch_1_") + ps.label;
            return false;
        }

        std::vector<uint8_t> outExpected2(ps.outBytes, 0u);
        outExpected2[0] = ps.reportId;
        for (size_t i = 1; i < outExpected2.size(); ++i) {
            outExpected2[i] = static_cast<uint8_t>(0x55u ^ static_cast<uint8_t>(i + ps.id));
        }
        DWORD outWritten2 = 0;
        BOOL wf2Ok = WriteFile(
            hHidSync, outExpected2.data(), static_cast<DWORD>(outExpected2.size()), &outWritten2, nullptr);
        if (!wf2Ok || outWritten2 != ps.outBytes) {
            DWORD e = GetLastError();
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hid_sync_writefile_failed_") + ps.label + "_err=" + std::to_string(e);
            return false;
        }
        /* Pop event generated by synchronous WriteFile */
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
            *outDetail = std::string("poll_sync_output_event_failed_") + ps.label;
            return false;
        }
        readOutPay.clear();
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_READ_OUTPUT, nextReq++,
                nullptr, 0u, &pResp, &readOutPay, &opErr) ||
            readOutPay != outExpected2) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("read_output_mismatch_2_") + ps.label;
            return false;
        }

        /* 2c. Feature report round-trip (both directions) */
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
            *outDetail = std::string("ctl_set_feature_failed_") + ps.label;
            return false;
        }
        std::vector<uint8_t> featGot(ps.featBytes, 0u);
        featGot[0] = ps.reportId;
        if (!HidD_GetFeature(hHidSync, featGot.data(), static_cast<ULONG>(featGot.size())) ||
            featGot != featExpected1) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hidd_get_feature_mismatch_") + ps.label;
            return false;
        }

        std::vector<uint8_t> featExpected2(ps.featBytes, 0u);
        featExpected2[0] = ps.reportId;
        for (size_t i = 1; i < featExpected2.size(); ++i) {
            featExpected2[i] = static_cast<uint8_t>(0x91u ^ static_cast<uint8_t>(i * 3u));
        }
        if (!HidD_SetFeature(hHidSync, featExpected2.data(), static_cast<ULONG>(featExpected2.size()))) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("hidd_set_feature_failed_") + ps.label;
            return false;
        }
        DWORD featEvBytes = 0, featEvErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_POLL_EVENT, nullptr, 0u, pollOutFrame, sizeof(pollOutFrame), &featEvBytes, &featEvErr) ||
            pl_contract_validate_frame(pollOutFrame, featEvBytes, &evHdr, &evPay, &evPayLen) != PL_CSTATUS_OK ||
            evHdr.op_code != PL_VHID_OP_SET_FEATURE ||
            evPayLen != featExpected2.size() ||
            std::memcmp(evPay, featExpected2.data(), featExpected2.size()) != 0) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("poll_set_feature_mismatch_") + ps.label;
            return false;
        }
        std::vector<uint8_t> featGetPay;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_FEATURE, nextReq++,
                &ps.reportId, 1u, &pResp, &featGetPay, &opErr) ||
            featGetPay != featExpected2) {
            CloseHandle(hHidAsync);
            CloseHandle(hHidSync);
            *outDetail = std::string("ctl_get_feature_mismatch_") + ps.label;
            return false;
        }

        CloseHandle(hHidAsync);
        CloseHandle(hHidSync);
    }

    /* Restore default personality 1 (0x1209:0x0006) */
    {
        uint8_t defId = static_cast<uint8_t>(PL_VHID_PERSONALITY_VENDOR_8B);
        PlContractHeader pResp{};
        DWORD opErr = 0;
        send_contract_frame_ex(
            hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_SET_PERSONALITY, nextReq++,
            &defId, 1u, &pResp, nullptr, &opErr);
        std::wstring defHid = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, PL_VHID_PID_VENDOR_8B, 5000);
        if (!defHid.empty()) {
            *classIfacePath = defHid;
        }
    }

    /* 3. Fault injection one-shot check */
    {
        PlFaultInjectPayload fi{1u, 1000000u, 0u, 0u, 1u, 1u};
        uint8_t fiRaw[PL_FAULT_INJECT_SIZE]{};
        pl_fault_inject_encode(&fi, fiRaw, sizeof(fiRaw));
        PlContractHeader pResp{};
        DWORD opErr = 0;
        if (!send_contract_frame_ex(
                hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_FAULT_INJECT, nextReq++,
                fiRaw, sizeof(fiRaw), &pResp, nullptr, &opErr)) {
            *outDetail = "fault_inject_set_failed";
            return false;
        }
        std::vector<uint8_t> dummy;
        bool injOk = !send_contract_frame_ex(
            hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
            nullptr, 0u, &pResp, &dummy, &opErr) && (pResp.status == PL_CSTATUS_IO_ERROR);
        if (!injOk || !send_contract_frame_ex(
                hCtl, true, 1u, PL_VHID_FAMILY_ID, PL_VHID_OP_GET_DESC, nextReq++,
                nullptr, 0u, &pResp, &dummy, &opErr)) {
            *outDetail = "fault_inject_verify_failed";
            return false;
        }
    }

    /* 4. Cancellation tests: CancelIoEx, IOCTL_PL_CANCEL_ALL, PL_OP_CANCEL, and EvtFileCleanup */
    auto pend_poll = [&](HANDLE targetH, uint64_t sess, uint64_t rId, uint8_t* outBuf, OVERLAPPED* ov) -> bool {
        uint8_t rf[PL_CONTRACT_HEADER_SIZE]{};
        size_t rfLen = 0;
        PlContractHeader hReq{};
        pl_contract_header_init(&hReq, PL_FAMILY_CONTROL, PL_OP_QUERY_CAPS, rId, sess, 1u);
        pl_contract_encode_frame(&hReq, nullptr, 0u, rf, sizeof(rf), &rfLen);
        DWORD br = 0;
        BOOL ok = DeviceIoControl(
            targetH, IOCTL_PL_POLL_EVENT, rf, static_cast<DWORD>(rfLen),
            outBuf, 256u, &br, ov);
        return (!ok && GetLastError() == ERROR_IO_PENDING);
    };

    /* 4a. CancelIoEx */
    {
        uint8_t buf[256]{};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!pend_poll(hCtl, 1u, 5001u, buf, &ov)) {
            CloseHandle(ov.hEvent);
            *outDetail = "cancelioex_pend_failed";
            return false;
        }
        Sleep(50);
        CancelIoEx(hCtl, &ov);
        DWORD br = 0;
        BOOL gok = GetOverlappedResult(hCtl, &ov, &br, TRUE);
        DWORD gerr = gok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(ov.hEvent);
        if (gok || gerr != ERROR_OPERATION_ABORTED) {
            *outDetail = "cancelioex_unexpected_status=" + std::to_string(gerr);
            return false;
        }
    }

    /* 4b. IOCTL_PL_CANCEL_ALL */
    {
        uint8_t buf[256]{};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!pend_poll(hCtl, 1u, 5002u, buf, &ov)) {
            CloseHandle(ov.hEvent);
            *outDetail = "cancel_all_pend_failed";
            return false;
        }
        Sleep(50);
        uint8_t caIn[PL_CONTRACT_HEADER_SIZE]{}, caOut[256]{};
        size_t caInLen = 0;
        PlContractHeader caHdr{};
        pl_contract_header_init(&caHdr, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, 1u, 1u);
        pl_contract_encode_frame(&caHdr, nullptr, 0u, caIn, sizeof(caIn), &caInLen);
        DWORD caOutBytes = 0, caErr = 0;
        if (!send_ioctl_sync_ov(hCtl, IOCTL_PL_CANCEL_ALL, caIn, static_cast<DWORD>(caInLen), caOut, sizeof(caOut), &caOutBytes, &caErr)) {
            CancelIoEx(hCtl, &ov);
            CloseHandle(ov.hEvent);
            *outDetail = "cancel_all_ioctl_failed_err=" + std::to_string(caErr);
            return false;
        }
        PlContractHeader caResp{};
        const uint8_t* caPay = nullptr;
        size_t caPayLen = 0;
        if (pl_contract_validate_frame(caOut, caOutBytes, &caResp, &caPay, &caPayLen) != PL_CSTATUS_OK ||
            caPayLen != 4u || pl_le32_read(caPay) < 1u) {
            CancelIoEx(hCtl, &ov);
            CloseHandle(ov.hEvent);
            *outDetail = "cancel_all_count_mismatch";
            return false;
        }
        DWORD br = 0;
        BOOL gok = GetOverlappedResult(hCtl, &ov, &br, TRUE);
        DWORD gerr = gok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(ov.hEvent);
        if (gok || gerr != ERROR_OPERATION_ABORTED) {
            *outDetail = "cancel_all_poll_unexpected_status=" + std::to_string(gerr);
            return false;
        }
    }

    /* 4c. PL_OP_CANCEL targeted request_id */
    {
        uint8_t buf[256]{};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!pend_poll(hCtl, 1u, 5003u, buf, &ov)) {
            CloseHandle(ov.hEvent);
            *outDetail = "pl_op_cancel_pend_failed";
            return false;
        }
        Sleep(50);
        PlCancelPayload cp{5003u};
        uint8_t cpRaw[PL_CANCEL_PAYLOAD_SIZE]{};
        pl_cancel_encode(&cp, cpRaw, sizeof(cpRaw));
        PlContractHeader cResp{};
        DWORD cErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_CANCEL, nextReq++, cpRaw, sizeof(cpRaw), &cResp, nullptr, &cErr)) {
            CancelIoEx(hCtl, &ov);
            CloseHandle(ov.hEvent);
            *outDetail = "pl_op_cancel_failed_err=" + std::to_string(cErr);
            return false;
        }
        DWORD br = 0;
        BOOL gok = GetOverlappedResult(hCtl, &ov, &br, TRUE);
        DWORD gerr = gok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(ov.hEvent);
        if (gok || gerr != ERROR_OPERATION_ABORTED) {
            *outDetail = "pl_op_cancel_poll_unexpected=" + std::to_string(gerr);
            return false;
        }
    }

    /* 4d. EvtFileCleanup session purge on secondary handle close */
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
            *outDetail = "open_ctl2_failed_err=" + std::to_string(GetLastError());
            return false;
        }
        uint8_t buf[256]{};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool pended2 = pend_poll(hCtl2, 2u, 5004u, buf, &ov);
        if (pended2) {
            Sleep(50);
        }
        CloseHandle(hCtl2);
        if (pended2) {
            WaitForSingleObject(ov.hEvent, 3000);
        }
        CloseHandle(ov.hEvent);

        PlContractHeader pingResp{};
        DWORD pErr = 0;
        if (!send_contract_frame_ex(hCtl, true, 1u, PL_FAMILY_CONTROL, PL_OP_PING, nextReq++, nullptr, 0u, &pingResp, nullptr, &pErr)) {
            *outDetail = "post_cleanup_ping_failed_err=" + std::to_string(pErr);
            return false;
        }
    }

    /* 5. Real PnP surprise removal via PL_OP_DEVICE_REMOVE (PL_DEVICE_REMOVE_FLAG_SURPRISE) + clean recovery */
    {
        uint8_t buf[256]{};
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool pendedRem = pend_poll(hCtl, 1u, 5005u, buf, &ov);
        if (!pendedRem) {
            CloseHandle(ov.hEvent);
            *outDetail = "surprise_poll_pend_failed";
            return false;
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
            CancelIoEx(hCtl, &ov);
            CloseHandle(ov.hEvent);
            *outDetail = "device_remove_ioctl_failed_err=" + std::to_string(remErr);
            return false;
        }
        DWORD waitRem = WaitForSingleObject(ov.hEvent, 5000);
        CloseHandle(ov.hEvent);
        if (waitRem != WAIT_OBJECT_0) {
            CloseHandle(hCtl);
            *ioHandle = INVALID_HANDLE_VALUE;
            *outDetail = "surprise_poll_did_not_complete";
            return false;
        }

        /*
         * While hCtl remains open, PnP processes IRP_MN_SURPRISE_REMOVAL (EvtDeviceSurpriseRemoval),
         * tearing down the VHF HID interface while holding IRP_MN_REMOVE_DEVICE until handle close.
         */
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
                    *outDetail = "stale_gen_unexpectedly_succeeded_after_surprise_remove";
                    return false;
                }
            }
        }

        bool hidGone = false;
        for (int attempt = 0; attempt < 34; ++attempt) {
            if (!has_any_synthetic_hid_interface()) {
                hidGone = true;
                break;
            }
            Sleep(150);
        }
        CloseHandle(hCtl);
        *ioHandle = INVALID_HANDLE_VALUE;
        if (!hidGone) {
            *outDetail = "hid_interface_still_present_after_surprise_removal";
            return false;
        }
        Sleep(300);

        if (!restart_devnode_if_needed(spec.hwId, 15000)) {
            *outDetail = "post_surprise_restart_failed";
            return false;
        }

        std::wstring restartedHid = find_hid_interface_for_ids(PL_VHID_VID_SYNTHETIC, PL_VHID_PID_VENDOR_8B, 10000);
        if (restartedHid.empty()) {
            *outDetail = "post_surprise_hid_interface_missing";
            return false;
        }
        *classIfacePath = restartedHid;

        std::wstring newCtlPath;
        for (int attempt = 0; attempt < 20 && newCtlPath.empty(); ++attempt) {
            newCtlPath = find_interface_for_instance(*spec.ctlIfaceGuid, instIdW.c_str());
            if (newCtlPath.empty()) Sleep(200);
        }
        if (newCtlPath.empty()) {
            *outDetail = "post_surprise_ctl_missing";
            return false;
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
            *outDetail = "post_surprise_open_ctl_failed_err=" + std::to_string(GetLastError());
            return false;
        }
        *ioHandle = hNew;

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
            *outDetail = "post_surprise_hello_failed_err=" + std::to_string(h2Err);
            return false;
        }
    }

    *outDetail = "all_3_personalities_hid_roundtrip_poll_cancel_cleanup_surprise_remove_ok";
    return true;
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

    const bool isVHid = (std::strcmp(spec.name, "pl_vhid") == 0);
    HANDLE h = CreateFileW(
        outCtlPath->c_str(),
        GENERIC_READ | GENERIC_WRITE,
        isVHid ? (FILE_SHARE_READ | FILE_SHARE_WRITE) : 0u,
        nullptr,
        OPEN_EXISTING,
        isVHid ? FILE_FLAG_OVERLAPPED : FILE_ATTRIBUTE_NORMAL,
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
        : PL_CCAP_EXTENSIONS;

    uint8_t helloBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, helloBody, sizeof(helloBody));

    PlContractHeader respHdr{};
    std::vector<uint8_t> respPayload;
    *outHelloOk = send_contract_frame_ex(
        h, isVHid, 1u, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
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
    } else if (std::strcmp(spec.name, "pl_vserial") == 0) {
        const uint8_t pingMsg[] = "pl-vserial";
        DWORD pingErr = 0;
        PlContractHeader pingResp{};
        std::vector<uint8_t> pingPay;
        bool pingOk = send_contract_frame(
            h, PL_FAMILY_CONTROL, PL_OP_PING, 2u,
            pingMsg, 10u, &pingResp, &pingPay, &pingErr);
        bool echoMatch = pingOk && pingPay.size() == 10u && std::memcmp(pingPay.data(), pingMsg, 10u) == 0;
        *outExtraOk = echoMatch;
        *outExtraDetail = echoMatch ? "ping_ok" : ("ping_err=" + std::to_string(pingErr));
    } else if (std::strcmp(spec.name, "pl_vnet") == 0) {
        uint8_t linkUp[12]{};
        linkUp[0] = 1u;
        pl_le32_write(linkUp + 4u, 1500u);
        pl_le32_write(linkUp + 8u, 1000u);
        DWORD netErr = 0;
        PlContractHeader netResp{};
        bool netOk = send_contract_frame(
            h, PL_FAMILY_NETWORK, PL_NET_OP_SET_LINK_STATE, 2u,
            linkUp, sizeof(linkUp), &netResp, nullptr, &netErr);
        *outExtraOk = netOk;
        *outExtraDetail = netOk ? "set_link_state_ok" : ("set_link_state_err=" + std::to_string(netErr));
    } else if (std::strcmp(spec.name, "pl_vusb") == 0) {
        const uint8_t pingMsg[] = "pl-vusb";
        DWORD pingErr = 0;
        PlContractHeader pingResp{};
        std::vector<uint8_t> pingPay;
        bool pingOk = send_contract_frame(
            h, PL_FAMILY_CONTROL, PL_OP_PING, 2u,
            pingMsg, 7u, &pingResp, &pingPay, &pingErr);
        bool echoMatch = pingOk && pingPay.size() == 7u && std::memcmp(pingPay.data(), pingMsg, 7u) == 0;
        *outExtraOk = echoMatch;
        *outExtraDetail = echoMatch ? "ping_ok" : ("ping_err=" + std::to_string(pingErr));
    } else {
        *outExtraOk = true;
        *outExtraDetail = "none";
    }

    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    return *outHelloOk && *outExtraOk;
}

static int cmd_install_and_test(const DriverSpec& spec, const wchar_t* infPath) {
    HDEVINFO hInfo = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA did{};
    std::wstring instIdW;
    bool foundExisting = find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW);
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

    run_driver_tests(
        spec, instIdW, started,
        &ctlPath, &classIfacePath, &helloOk, &helloErr, &negFidelity, &extraOk, &extraDetail);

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

static int cmd_remove(const DriverSpec& spec) {
    int removedCount = 0;
    bool allRemoved = true;
    for (int iter = 0; iter < 16; ++iter) {
        HDEVINFO hInfo = INVALID_HANDLE_VALUE;
        SP_DEVINFO_DATA did{};
        std::wstring instIdW;
        if (!find_existing_devnode(spec.hwId, &hInfo, &did, &instIdW)) {
            break;
        }
        BOOL needReboot = FALSE;
        bool removed = DiUninstallDevice(nullptr, hInfo, &did, 0, &needReboot) ||
                       SetupDiCallClassInstaller(DIF_REMOVE, hInfo, &did);
        SetupDiDestroyDeviceInfoList(hInfo);
        if (removed) {
            removedCount++;
        } else {
            allRemoved = false;
            break;
        }
    }
    std::printf("{\"mode\":\"remove\",\"driver\":\"%s\",\"removed_count\":%d,\"ok\":%s}\n",
                spec.name, removedCount, allRemoved ? "true" : "false");
    return allRemoved ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    const wchar_t* mode = nullptr;
    const wchar_t* driverName = nullptr;
    const wchar_t* infPath = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (iequals_w(argv[i], L"--install-and-test") ||
            iequals_w(argv[i], L"--test-only") ||
            iequals_w(argv[i], L"--remove")) {
            mode = argv[i];
        } else if (iequals_w(argv[i], L"--driver") && i + 1 < argc) {
            driverName = argv[++i];
        } else if (iequals_w(argv[i], L"--inf") && i + 1 < argc) {
            infPath = argv[++i];
        }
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
    if (iequals_w(mode, L"--install-and-test")) {
        if (!infPath) {
            std::fwprintf(stderr, L"--inf is required with --install-and-test\n");
            return 2;
        }
        return cmd_install_and_test(*spec, infPath);
    }
    if (iequals_w(mode, L"--test-only")) {
        return cmd_test_only(*spec);
    }
    if (iequals_w(mode, L"--remove")) {
        return cmd_remove(*spec);
    }
    return 2;
}
