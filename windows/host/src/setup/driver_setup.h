// Shared root-enumerated PnP driver setup helpers (used for both VDD and VAD).
#pragma once

#include <windows.h>
#include <setupapi.h>

#include <filesystem>
#include <string>

#include "setup/vdd_setup.h"

namespace dm::setup::detail {

// Calls `fn(set, info)` for every device (present or not) whose hardware IDs match `hardware_id`.
template <typename Fn>
int for_each_device(const wchar_t* hardware_id, Fn fn, bool present_only = false) {
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | (present_only ? DIGCF_PRESENT : 0));
    if (set == INVALID_HANDLE_VALUE) return 0;
    int count = 0;
    SP_DEVINFO_DATA info{sizeof info};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &info); ++i) {
        wchar_t ids[1024] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_HARDWAREID, nullptr, reinterpret_cast<BYTE*>(ids),
                                               sizeof ids - sizeof(wchar_t), nullptr))
            continue;
        for (const wchar_t* id = ids; *id; id += wcslen(id) + 1) {
            if (_wcsicmp(id, hardware_id) == 0) {
                fn(set, info);
                ++count;
                break;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return count;
}

int install_root_driver(const wchar_t* label, const wchar_t* hardware_id, const std::filesystem::path& inf);
int uninstall_root_driver(const wchar_t* label, const wchar_t* hardware_id, const char* inf_needle_lower);
VddState device_state(const wchar_t* hardware_id);
bool set_device_enabled(const wchar_t* label, const wchar_t* hardware_id, bool on);
bool restart_device(const wchar_t* label, const wchar_t* hardware_id);
bool installed_flag(const wchar_t* reg_value);

}  // namespace dm::setup::detail
