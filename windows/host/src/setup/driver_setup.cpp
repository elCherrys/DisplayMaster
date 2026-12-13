#include "setup/driver_setup.h"

#include <cfgmgr32.h>
#include <newdev.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <vector>

#include "core/log.h"
#include "core/win.h"

namespace dm::setup::detail {
namespace {

std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
    return s;
}

bool create_device_node(const wchar_t* label, const wchar_t* hardware_id, const std::wstring& inf) {
    GUID class_guid;
    wchar_t class_name[MAX_CLASS_NAME_LEN];
    if (!SetupDiGetINFClassW(inf.c_str(), &class_guid, class_name, MAX_CLASS_NAME_LEN, nullptr)) {
        DM_LOGE("%s setup: can't read %s (%lu)", label, to_utf8(inf).c_str(), GetLastError());
        return false;
    }
    HDEVINFO set = SetupDiCreateDeviceInfoList(&class_guid, nullptr);
    if (set == INVALID_HANDLE_VALUE) return false;
    SP_DEVINFO_DATA info{sizeof info};
    bool ok = SetupDiCreateDeviceInfoW(set, class_name, &class_guid, nullptr, nullptr, DICD_GENERATE_ID, &info);
    // REG_MULTI_SZ: the ID followed by an extra terminator.
    std::wstring ids = std::wstring(hardware_id) + L'\0' + L'\0';
    ok = ok && SetupDiSetDeviceRegistryPropertyW(set, &info, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(ids.data()),
                                                 static_cast<DWORD>(ids.size() * sizeof(wchar_t)));
    ok = ok && SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &info);
    if (!ok) DM_LOGE("%s setup: creating the device failed (%lu)", label, GetLastError());
    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

}  // namespace

int install_root_driver(const wchar_t* label_w, const wchar_t* hardware_id, const std::filesystem::path& inf) {
    const std::string label = to_utf8(label_w);
    std::error_code ec;
    if (!std::filesystem::exists(inf, ec)) {
        DM_LOGE("%s setup: %s not found", label.c_str(), to_utf8(inf.wstring()).c_str());
        return 2;
    }
    const int existing = for_each_device(hardware_id, [](HDEVINFO, SP_DEVINFO_DATA&) {});
    if (existing == 0) {
        DM_LOGI("%s setup: creating device %s", label.c_str(), to_utf8(hardware_id).c_str());
        if (!create_device_node(label.c_str(), hardware_id, inf.wstring())) return 3;
    }
    // Installs (or updates) the driver package and binds it to the device.
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, hardware_id, inf.c_str(), INSTALLFLAG_FORCE, &reboot)) {
        const DWORD err = GetLastError();
        DM_LOGE("%s setup: driver installation failed (0x%08lX)%s", label.c_str(), err,
                err == ERROR_AUTHENTICODE_TRUST_NOT_ESTABLISHED || err == ERROR_CANCELLED
                    ? " - the driver publisher was not trusted"
                    : "");
        return 4;
    }
    DM_LOGI("%s setup: driver installed%s", label.c_str(), reboot ? " (restart required)" : "");
    return reboot ? 1 : 0;
}

int uninstall_root_driver(const wchar_t* label_w, const wchar_t* hardware_id, const char* inf_needle_lower) {
    const std::string label = to_utf8(label_w);
    int removed = 0;
    for_each_device(hardware_id, [&](HDEVINFO set, SP_DEVINFO_DATA& info) {
        BOOL reboot = FALSE;
        if (DiUninstallDevice(nullptr, set, &info, 0, &reboot)) ++removed;
    });
    // Remove the driver package from the driver store (oemNN.inf that mentions our hardware ID).
    wchar_t windir[MAX_PATH];
    GetWindowsDirectoryW(windir, MAX_PATH);
    const std::filesystem::path infdir = std::filesystem::path(windir) / L"INF";
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(infdir, ec)) {
        const auto name = lower(entry.path().filename().wstring());
        if (name.rfind(L"oem", 0) != 0 || entry.path().extension() != L".inf") continue;
        std::ifstream f(entry.path(), std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        std::string raw = ss.str();
        // INFs may be UTF-16: drop the zero bytes before searching.
        raw.erase(std::remove(raw.begin(), raw.end(), '\0'), raw.end());
        std::transform(raw.begin(), raw.end(), raw.begin(),
                       [](char c) { return static_cast<char>(::tolower(static_cast<unsigned char>(c))); });
        if (raw.find(inf_needle_lower) == std::string::npos) continue;
        f.close();
        if (SetupUninstallOEMInfW(entry.path().filename().c_str(), SUOI_FORCEDELETE, nullptr))
            DM_LOGI("%s setup: removed driver package %s", label.c_str(),
                    to_utf8(entry.path().filename().wstring()).c_str());
    }
    DM_LOGI("%s setup: removed %d virtual device(s)", label.c_str(), removed);
    return 0;
}

VddState device_state(const wchar_t* hardware_id) {
    auto state = VddState::NotInstalled;
    for_each_device(
        hardware_id,
        [&](HDEVINFO, SP_DEVINFO_DATA& info) {
            ULONG status = 0, problem = 0;
            const bool has_problem = CM_Get_DevNode_Status(&status, &problem, info.DevInst, 0) == CR_SUCCESS &&
                                     (status & DN_HAS_PROBLEM);
            const auto device = !has_problem                ? VddState::Enabled
                                : problem == CM_PROB_DISABLED ? VddState::Disabled
                                                              : VddState::Failed;
            if (state == VddState::NotInstalled || device == VddState::Enabled ||
                (device == VddState::Failed && state == VddState::Disabled))
                state = device;
        },
        true);
    return state;
}

bool set_device_enabled(const wchar_t* label_w, const wchar_t* hardware_id, bool on) {
    const std::string label = to_utf8(label_w);
    bool ok = false;
    for_each_device(
        hardware_id,
        [&](HDEVINFO set, SP_DEVINFO_DATA& info) {
            SP_PROPCHANGE_PARAMS params{};
            params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
            params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
            params.StateChange = on ? DICS_ENABLE : DICS_DISABLE;
            params.Scope = DICS_FLAG_GLOBAL;
            if (SetupDiSetClassInstallParamsW(set, &info, &params.ClassInstallHeader, sizeof params) &&
                SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info))
                ok = true;
            else
                DM_LOGW("%s: %s the device failed (%lu)", label.c_str(), on ? "enabling" : "disabling",
                        GetLastError());
        },
        true);
    return ok;
}

bool restart_device(const wchar_t* label_w, const wchar_t* hardware_id) {
    const std::string label = to_utf8(label_w);
    bool ok = false;
    for_each_device(
        hardware_id,
        [&](HDEVINFO set, SP_DEVINFO_DATA& info) {
            SP_PROPCHANGE_PARAMS params{};
            params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
            params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
            params.StateChange = DICS_PROPCHANGE;  // stop + start
            params.Scope = DICS_FLAG_CONFIGSPECIFIC;
            if (SetupDiSetClassInstallParamsW(set, &info, &params.ClassInstallHeader, sizeof params) &&
                SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info))
                ok = true;
            else
                DM_LOGW("%s: restarting the device failed (%lu)", label.c_str(), GetLastError());
        },
        true);
    if (ok && device_state(hardware_id) == VddState::Failed)
        ok = set_device_enabled(label_w, hardware_id, false) && set_device_enabled(label_w, hardware_id, true);
    return ok;
}

bool installed_flag(const wchar_t* reg_value) {
    DWORD value = 0, size = sizeof value;
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\DisplayMaster", reg_value, RRF_RT_REG_DWORD, nullptr,
                        &value, &size) == ERROR_SUCCESS &&
           value == 1;
}

}  // namespace dm::setup::detail
