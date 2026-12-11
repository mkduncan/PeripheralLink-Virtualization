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
#include <string>
#include <vector>

#include "pl_contract/pl_contract_wire.h"
#include "pl_contract/pl_contract_ioctl.h"

// {7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E02}
DEFINE_GUID(GUID_DEVINTERFACE_PL_VSERIAL_CTL,
            0x7A4E2F10u, 0x9C3Bu, 0x4D8Eu,
            0xA5u, 0x12u, 0x6Fu, 0x8Bu, 0x1Cu, 0x4Du, 0x9Eu, 0x02u);

// {86E0D1E0-8089-11D0-9CE4-08003E301F73} GUID_DEVINTERFACE_COMPORT
DEFINE_GUID(PL_GUID_DEVINTERFACE_COMPORT,
            0x86E0D1E0u, 0x8089u, 0x11D0u,
            0x9Cu, 0xE4u, 0x08u, 0x00u, 0x3Eu, 0x30u, 0x1Fu, 0x73u);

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

static bool ends_with_control(const std::string& s) {
    const std::string suffix = "\\control";
    if (s.size() < suffix.size()) return false;
    size_t offset = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[offset + i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (static_cast<char>(c) != suffix[i]) return false;
    }
    return true;
}

static std::string find_device_interface_for_instance(const GUID& ifaceGuid, const wchar_t* deviceInstanceId) {
    if (!deviceInstanceId || !*deviceInstanceId) return {};
    ULONG listLen = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &listLen,
        const_cast<LPGUID>(&ifaceGuid),
        const_cast<DEVINSTID_W>(deviceInstanceId),
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || listLen <= 1) return {};

    std::vector<wchar_t> listBuf(listLen, L'\0');
    cr = CM_Get_Device_Interface_ListW(
        const_cast<LPGUID>(&ifaceGuid),
        const_cast<DEVINSTID_W>(deviceInstanceId),
        listBuf.data(),
        listLen,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || listBuf[0] == L'\0') return {};
    return utf8_from_wide(listBuf.data());
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::fwprintf(stderr, L"Usage: umdf_probe.exe <full-path-to-pl_vserial.inf>\n");
        return 2;
    }
    const wchar_t* infPath = argv[1];
    const wchar_t* hwId = L"ROOT\\PeripheralLink_VSerial";
    const wchar_t hwIdMulti[] = L"ROOT\\PeripheralLink_VSerial\0";

    HDEVINFO hDevInfo = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_PORTS, nullptr);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        std::printf("{\"created\":false,\"error\":%lu}\n", GetLastError());
        return 1;
    }

    SP_DEVINFO_DATA devInfoData{};
    devInfoData.cbSize = sizeof(devInfoData);
    if (!SetupDiCreateDeviceInfoW(
            hDevInfo,
            L"PeripheralLink_VSerial",
            &GUID_DEVCLASS_PORTS,
            L"PeripheralLink Virtual Serial Port (UMDF 2)",
            nullptr,
            DICD_GENERATE_ID,
            &devInfoData)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(hDevInfo);
        std::printf("{\"created\":false,\"step\":\"SetupDiCreateDeviceInfoW\",\"error\":%lu}\n", err);
        return 1;
    }

    if (!SetupDiSetDeviceRegistryPropertyW(
            hDevInfo,
            &devInfoData,
            SPDRP_HARDWAREID,
            reinterpret_cast<const BYTE*>(hwIdMulti),
            static_cast<DWORD>(sizeof(hwIdMulti)))) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(hDevInfo);
        std::printf("{\"created\":false,\"step\":\"SPDRP_HARDWAREID\",\"error\":%lu}\n", err);
        return 1;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, hDevInfo, &devInfoData)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(hDevInfo);
        std::printf("{\"created\":false,\"step\":\"DIF_REGISTERDEVICE\",\"error\":%lu}\n", err);
        return 1;
    }

    BOOL rebootRequired = FALSE;
    BOOL updated = UpdateDriverForPlugAndPlayDevicesW(
        nullptr, hwId, infPath, INSTALLFLAG_FORCE, &rebootRequired);
    DWORD updateErr = updated ? ERROR_SUCCESS : GetLastError();

    BOOL diInstallOk = FALSE;
    DWORD diInstallErr = 0;
    BOOL diReboot = FALSE;
    if (!updated) {
        diInstallOk = DiInstallDevice(nullptr, hDevInfo, &devInfoData, nullptr, 0, &diReboot);
        diInstallErr = diInstallOk ? ERROR_SUCCESS : GetLastError();
        if (diReboot) {
            rebootRequired = TRUE;
        }
    }

    if (updated || diInstallOk) {
        Sleep(1000);
    }

    ULONG dnStatus = 0;
    ULONG dnProblem = 0;
    CONFIGRET cr = CM_Get_DevNode_Status(&dnStatus, &dnProblem, devInfoData.DevInst, 0);

    wchar_t instIdW[MAX_DEVICE_ID_LEN] = {};
    CM_Get_Device_IDW(devInfoData.DevInst, instIdW, MAX_DEVICE_ID_LEN, 0);
    std::string instId = utf8_from_wide(instIdW);

    std::string ctlPath = find_device_interface_for_instance(GUID_DEVINTERFACE_PL_VSERIAL_CTL, instIdW);
    std::string comportPath = find_device_interface_for_instance(PL_GUID_DEVINTERFACE_COMPORT, instIdW);
    bool helloOk = false;
    DWORD helloErr = 0;

    if (!ctlPath.empty()) {
        std::string fullCtl = ends_with_control(ctlPath) ? ctlPath : (ctlPath + "\\Control");
        int wlen = MultiByteToWideChar(CP_UTF8, 0, fullCtl.c_str(), -1, nullptr, 0);
        std::wstring fullCtlW(static_cast<size_t>(wlen), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, fullCtl.c_str(), -1, fullCtlW.data(), wlen);

        HANDLE hFile = CreateFileW(
            fullCtlW.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            helloErr = GetLastError();
        } else {
            PlHelloPayload hp{};
            hp.min_major = PL_CONTRACT_VERSION_MAJOR;
            hp.max_major = PL_CONTRACT_VERSION_MAJOR;
            hp.preferred_minor = PL_CONTRACT_VERSION_MINOR;
            hp.max_payload_bytes = PL_CONTRACT_MAX_PAYLOAD;
            hp.fidelity_level = 3;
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
                hFile,
                IOCTL_PL_TRANSACT,
                reqBuf,
                static_cast<DWORD>(reqWritten),
                respBuf,
                sizeof(respBuf),
                &bytesReturned,
                nullptr);
            if (ioOk && bytesReturned >= PL_CONTRACT_HEADER_SIZE) {
                PlContractHeader respHdr{};
                const uint8_t* respPayload = nullptr;
                size_t respPayloadLen = 0;
                if (pl_contract_validate_frame(respBuf, bytesReturned, &respHdr, &respPayload, &respPayloadLen) == PL_CSTATUS_OK &&
                    respHdr.status == PL_CSTATUS_OK) {
                    helloOk = true;
                } else {
                    helloErr = ERROR_INVALID_DATA;
                }
            } else {
                helloErr = GetLastError();
            }
            CloseHandle(hFile);
        }
    }

    // Always remove the test devnode before exiting
    BOOL needRebootUninstall = FALSE;
    if (!DiUninstallDevice(nullptr, hDevInfo, &devInfoData, 0, &needRebootUninstall)) {
        SetupDiCallClassInstaller(DIF_REMOVE, hDevInfo, &devInfoData);
    }
    SetupDiDestroyDeviceInfoList(hDevInfo);

    std::printf(
        "{\"created\":true,\"instance_id\":\"%s\",\"update_driver_ok\":%s,\"update_driver_err\":%lu,"
        "\"di_install_ok\":%s,\"di_install_err\":%lu,"
        "\"reboot_required\":%s,\"cm_ret\":%lu,\"devnode_status\":%lu,\"problem_number\":%lu,"
        "\"ctl_interface_found\":%s,\"comport_interface_found\":%s,"
        "\"ctl_path\":\"%s\",\"comport_path\":\"%s\","
        "\"hello_ok\":%s,\"hello_err\":%lu}\n",
        json_escape(instId).c_str(),
        updated ? "true" : "false",
        updateErr,
        diInstallOk ? "true" : "false",
        diInstallErr,
        rebootRequired ? "true" : "false",
        static_cast<unsigned long>(cr),
        static_cast<unsigned long>(dnStatus),
        static_cast<unsigned long>(dnProblem),
        ctlPath.empty() ? "false" : "true",
        comportPath.empty() ? "false" : "true",
        json_escape(ctlPath).c_str(),
        json_escape(comportPath).c_str(),
        helloOk ? "true" : "false",
        helloErr);
    return 0;
}
