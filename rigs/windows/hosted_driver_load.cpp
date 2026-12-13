#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <winioctl.h>
#include <initguid.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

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

static const uint16_t kVHidFamilyId = 0x8000u;
static const uint16_t kVHidOpSubmitInput = 0x0001u;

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

static bool send_contract_frame(HANDLE h,
                                uint16_t familyId,
                                uint16_t opCode,
                                uint32_t reqId,
                                const uint8_t* payload,
                                size_t payloadLen,
                                PlContractHeader* outRespHdr,
                                std::vector<uint8_t>* outPayload,
                                DWORD* outErr) {
    *outErr = 0;
    if (outPayload) outPayload->clear();

    uint8_t reqBuf[512]{};
    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, familyId, opCode, reqId, 1u, 1u);
    size_t reqWritten = 0;
    if (pl_contract_encode_frame(&hdr, payload, payloadLen, reqBuf, sizeof(reqBuf), &reqWritten) != PL_CSTATUS_OK) {
        *outErr = ERROR_INVALID_PARAMETER;
        return false;
    }

    uint8_t respBuf[512]{};
    DWORD bytesReturned = 0;
    BOOL ioOk = DeviceIoControl(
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
        for (int attempt = 0; attempt < 20 && outClassIfacePath->empty(); ++attempt) {
            auto hidIfaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, L"HID_DEVICE_SYSTEM_VHF");
            if (hidIfaces.empty()) {
                hidIfaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, L"VID_1209");
            }
            if (!hidIfaces.empty()) {
                *outClassIfacePath = hidIfaces[0];
                break;
            }
            Sleep(250);
        }
    }

    if (outCtlPath->empty()) {
        *outHelloErr = ERROR_FILE_NOT_FOUND;
        *outExtraDetail = "control_interface_missing";
        return false;
    }

    HANDLE h = CreateFileW(
        outCtlPath->c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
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
    hp.capability_mask = PL_CCAP_EXTENSIONS;

    uint8_t helloBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, helloBody, sizeof(helloBody));

    PlContractHeader respHdr{};
    std::vector<uint8_t> respPayload;
    *outHelloOk = send_contract_frame(
        h, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u,
        helloBody, sizeof(helloBody), &respHdr, &respPayload, outHelloErr);
    if (*outHelloOk) {
        PlHelloPayload neg{};
        if (pl_hello_decode(respPayload.data(), respPayload.size(), &neg) == PL_CSTATUS_OK) {
            *outNegFidelity = neg.fidelity_level;
        }
    }

    if (std::strcmp(spec.name, "pl_vhid") == 0) {
        uint8_t reportPayload[9] = { 0x01u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u };
        DWORD subErr = 0;
        PlContractHeader subResp{};
        bool subOk = send_contract_frame(
            h, kVHidFamilyId, kVHidOpSubmitInput, 2u,
            reportPayload, sizeof(reportPayload), &subResp, nullptr, &subErr);
        // Refresh HID interface search once after submitting input report
        if (outClassIfacePath->empty()) {
            Sleep(300);
            auto hidIfaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, L"HID_DEVICE_SYSTEM_VHF");
            if (hidIfaces.empty()) {
                hidIfaces = find_all_present_interfaces_matching(PL_GUID_DEVINTERFACE_HID, L"VID_1209");
            }
            if (!hidIfaces.empty()) *outClassIfacePath = hidIfaces[0];
        }
        *outExtraOk = subOk;
        *outExtraDetail = subOk ? "submit_input_ok" : ("submit_input_err=" + std::to_string(subErr));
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

    CloseHandle(h);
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
