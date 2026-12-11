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

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E05}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VHID_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x05u);

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E03}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VUSB_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x03u);

struct DriverSpec {
    const char*    name;
    const wchar_t* className;
    const GUID*    classGuid;
    const wchar_t* hwId;
    const wchar_t* desc;
    const wchar_t* infRel;
    const GUID*    ctlIfaceGuid;
    const wchar_t* ctlSymlink;
    uint32_t       expectedFidelity;
};

static const DriverSpec kKmdfDrivers[] = {
    {
        "pl_vhid",
        L"HIDClass",
        &GUID_DEVCLASS_HIDCLASS,
        L"ROOT\\PeripheralLink_VHid",
        L"PeripheralLink Virtual HID Device (KMDF VHF - V3)",
        L"pl_vhid\\pl_vhid.inf",
        &GUID_DEVINTERFACE_PL_VHID_CTL,
        nullptr,
        3u
    },
    {
        "pl_vnet",
        L"Net",
        &GUID_DEVCLASS_NET,
        L"ROOT\\PeripheralLink_VNet",
        L"PeripheralLink Virtual Network Adapter (NetAdapterCx)",
        L"pl_vnet\\pl_vnet.inf",
        nullptr,
        L"\\\\.\\PeripheralLinkNetCtl",
        3u
    },
    {
        "pl_vusb",
        L"USB",
        &GUID_DEVCLASS_USB,
        L"ROOT\\PeripheralLink_VUsbController",
        L"PeripheralLink Virtual USB Host Controller (KMDF UdeCx)",
        L"pl_vusb\\pl_vusb.inf",
        &GUID_DEVINTERFACE_PL_VUSB_CTL,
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

static bool probe_hello_ioctl(const std::wstring& devPath, uint32_t expectedFidelity, DWORD* outErr, uint32_t* outFidelity) {
    *outErr = 0;
    *outFidelity = 0;
    HANDLE h = CreateFileW(
        devPath.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *outErr = GetLastError();
        return false;
    }

    PlHelloPayload hp{};
    hp.min_major = PL_CONTRACT_VERSION_MAJOR;
    hp.max_major = PL_CONTRACT_VERSION_MAJOR;
    hp.preferred_minor = PL_CONTRACT_VERSION_MINOR;
    hp.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
    hp.fidelity_level = expectedFidelity;
    hp.capability_mask = PL_CCAP_EXTENSIONS;

    uint8_t helloBody[PL_HELLO_PAYLOAD_SIZE]{};
    pl_hello_encode(&hp, helloBody, sizeof(helloBody));

    PlContractHeader hdr{};
    pl_contract_header_init(&hdr, PL_FAMILY_CONTROL, PL_OP_HELLO, 1u, 1u, 1u);
    uint8_t reqBuf[PL_CONTRACT_HEADER_SIZE + PL_HELLO_PAYLOAD_SIZE]{};
    size_t reqWritten = 0;
    pl_contract_encode_frame(&hdr, helloBody, sizeof(helloBody), reqBuf, sizeof(reqBuf), &reqWritten);

    uint8_t respBuf[256]{};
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
    bool ok = false;
    if (!ioOk) {
        *outErr = GetLastError();
    } else if (bytesReturned < PL_CONTRACT_HEADER_SIZE) {
        *outErr = ERROR_INVALID_DATA;
    } else {
        PlContractHeader respHdr{};
        const uint8_t* respPayload = nullptr;
        size_t respPayloadLen = 0;
        if (pl_contract_validate_frame(respBuf, bytesReturned, &respHdr, &respPayload, &respPayloadLen) == PL_CSTATUS_OK &&
            respHdr.status == PL_CSTATUS_OK) {
            PlHelloPayload neg{};
            if (pl_hello_decode(respPayload, respPayloadLen, &neg) == PL_CSTATUS_OK) {
                *outFidelity = neg.fidelity_level;
            }
            ok = true;
        } else {
            *outErr = static_cast<DWORD>(respHdr.status != 0 ? respHdr.status : ERROR_INVALID_DATA);
        }
    }
    CloseHandle(h);
    return ok;
}

static bool remove_devnode_handle(HDEVINFO hDevInfo, SP_DEVINFO_DATA* devData) {
    BOOL needReboot = FALSE;
    if (DiUninstallDevice(nullptr, hDevInfo, devData, 0, &needReboot)) {
        return true;
    }
    return SetupDiCallClassInstaller(DIF_REMOVE, hDevInfo, devData) ? true : false;
}

static int run_install_all(const wchar_t* baseDir) {
    int overallFail = 0;
    std::printf("{\"mode\":\"install-all\",\"drivers\":[");
    for (size_t i = 0; i < sizeof(kKmdfDrivers) / sizeof(kKmdfDrivers[0]); ++i) {
        const DriverSpec& d = kKmdfDrivers[i];
        if (i > 0) std::printf(",");

        std::wstring infPath = std::wstring(baseDir) + L"\\" + d.infRel;
        HDEVINFO hInfo = INVALID_HANDLE_VALUE;
        SP_DEVINFO_DATA did{};
        std::wstring instIdW;
        bool foundExisting = find_existing_devnode(d.hwId, &hInfo, &did, &instIdW);

        DWORD createErr = 0;
        if (!foundExisting) {
            hInfo = SetupDiCreateDeviceInfoList(d.classGuid, nullptr);
            if (hInfo == INVALID_HANDLE_VALUE) {
                createErr = GetLastError();
            } else {
                did.cbSize = sizeof(did);
                if (!SetupDiCreateDeviceInfoW(
                        hInfo, d.hwId + 5, d.classGuid, d.desc, nullptr, DICD_GENERATE_ID, &did)) {
                    createErr = GetLastError();
                } else {
                    std::vector<wchar_t> multi(std::wcslen(d.hwId) + 2, L'\0');
                    std::memcpy(multi.data(), d.hwId, std::wcslen(d.hwId) * sizeof(wchar_t));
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
            updated = UpdateDriverForPlugAndPlayDevicesW(
                nullptr, d.hwId, infPath.c_str(), INSTALLFLAG_FORCE, &rebootReq);
            updateErr = updated ? ERROR_SUCCESS : GetLastError();
            if (!updated) {
                BOOL diReboot = FALSE;
                diOk = DiInstallDevice(nullptr, hInfo, &did, nullptr, 0, &diReboot);
                diErr = diOk ? ERROR_SUCCESS : GetLastError();
                if (diReboot) rebootReq = TRUE;
            }
            for (int t = 0; t < 20; ++t) {
                cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
                if (cr == CR_SUCCESS && (dnStatus & 0x0Au) == 0x0Au && dnProblem == 0u) {
                    break;
                }
                Sleep(500);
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
        if (!started) overallFail++;

        std::printf(
            "{\"name\":\"%s\",\"instance_id\":\"%s\",\"create_err\":%lu,"
            "\"update_ok\":%s,\"update_err\":%lu,\"di_ok\":%s,\"di_err\":%lu,"
            "\"reboot_required\":%s,\"devnode_status\":%lu,\"problem_number\":%lu,\"started\":%s}",
            d.name,
            json_escape(utf8_from_wide(instIdW.c_str())).c_str(),
            createErr,
            updated ? "true" : "false", updateErr,
            diOk ? "true" : "false", diErr,
            rebootReq ? "true" : "false",
            static_cast<unsigned long>(dnStatus),
            static_cast<unsigned long>(dnProblem),
            started ? "true" : "false");
    }
    std::printf("],\"ok\":%s}\n", overallFail == 0 ? "true" : "false");
    return overallFail == 0 ? 0 : 1;
}

static int run_verify_and_remove() {
    int overallFail = 0;
    std::printf("{\"mode\":\"verify-and-remove\",\"drivers\":[");
    for (size_t i = 0; i < sizeof(kKmdfDrivers) / sizeof(kKmdfDrivers[0]); ++i) {
        const DriverSpec& d = kKmdfDrivers[i];
        if (i > 0) std::printf(",");

        HDEVINFO hInfo = INVALID_HANDLE_VALUE;
        SP_DEVINFO_DATA did{};
        std::wstring instIdW;
        bool found = false;
        ULONG dnStatus = 0;
        ULONG dnProblem = 0;
        CONFIGRET cr = CR_FAILURE;

        for (int attempt = 0; attempt < 20; ++attempt) {
            if (find_existing_devnode(d.hwId, &hInfo, &did, &instIdW)) {
                found = true;
                cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
                if (cr == CR_SUCCESS && (dnStatus & 0x0Au) == 0x0Au && dnProblem == 0u) {
                    break;
                }
                SetupDiDestroyDeviceInfoList(hInfo);
                hInfo = INVALID_HANDLE_VALUE;
            }
            Sleep(500);
        }
        if (hInfo == INVALID_HANDLE_VALUE) {
            found = find_existing_devnode(d.hwId, &hInfo, &did, &instIdW);
            if (found) {
                cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, did.DevInst, 0);
            }
        }

        bool started = found && (cr == CR_SUCCESS) && ((dnStatus & 0x0Au) == 0x0Au) && (dnProblem == 0u);
        std::wstring ctlPath;
        if (found) {
            if (d.ctlSymlink) {
                ctlPath = d.ctlSymlink;
            } else if (d.ctlIfaceGuid) {
                for (int attempt = 0; attempt < 10 && ctlPath.empty(); ++attempt) {
                    ctlPath = find_interface_for_instance(*d.ctlIfaceGuid, instIdW.c_str());
                    if (ctlPath.empty()) Sleep(300);
                }
            }
        }

        bool helloOk = false;
        DWORD helloErr = 0;
        uint32_t negFidelity = 0;
        if (started && !ctlPath.empty()) {
            helloOk = probe_hello_ioctl(ctlPath, d.expectedFidelity, &helloErr, &negFidelity);
        }

        bool removed = false;
        if (found && hInfo != INVALID_HANDLE_VALUE) {
            removed = remove_devnode_handle(hInfo, &did);
            SetupDiDestroyDeviceInfoList(hInfo);
            hInfo = INVALID_HANDLE_VALUE;
        }

        bool ok = found && started && helloOk && removed;
        if (!ok) overallFail++;

        std::printf(
            "{\"name\":\"%s\",\"found\":%s,\"instance_id\":\"%s\","
            "\"started\":%s,\"devnode_status\":%lu,\"problem_number\":%lu,"
            "\"ctl_path\":\"%s\",\"hello_ok\":%s,\"hello_err\":%lu,"
            "\"negotiated_fidelity\":%lu,\"removed\":%s,\"ok\":%s}",
            d.name,
            found ? "true" : "false",
            json_escape(utf8_from_wide(instIdW.c_str())).c_str(),
            started ? "true" : "false",
            static_cast<unsigned long>(dnStatus),
            static_cast<unsigned long>(dnProblem),
            json_escape(utf8_from_wide(ctlPath.c_str())).c_str(),
            helloOk ? "true" : "false",
            helloErr,
            static_cast<unsigned long>(negFidelity),
            removed ? "true" : "false",
            ok ? "true" : "false");
    }
    std::printf("],\"ok\":%s}\n", overallFail == 0 ? "true" : "false");
    return overallFail == 0 ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && iequals_w(argv[1], L"--install-all")) {
        return run_install_all(argv[2]);
    }
    if (argc == 2 && iequals_w(argv[1], L"--verify-and-remove")) {
        return run_verify_and_remove();
    }
    std::fwprintf(stderr, L"Usage:\n  guest_driver_test.exe --install-all <drivers_dir>\n  guest_driver_test.exe --verify-and-remove\n");
    return 2;
}
