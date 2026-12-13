#include "setup/vad_setup.h"

#include <windows.h>

#include "core/log.h"
#include "setup/driver_setup.h"

namespace dm::setup {
namespace {

constexpr wchar_t kHardwareId[] = L"ROOT\\VirtualAudioDriver";

}  // namespace

bool is_secure_boot_enabled() {
    DWORD val = 0, size = sizeof val;
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\State",
                        L"UEFISecureBootEnabled", RRF_RT_REG_DWORD, nullptr, &val, &size) == ERROR_SUCCESS &&
           val == 1;
}

int install_vad(const std::filesystem::path& package_dir) {
    if (is_secure_boot_enabled()) {
        DM_LOGW("VAD setup: Secure Boot is enabled; skipping unsigned VirtualAudioDriver install");
        return 0;
    }
    return detail::install_root_driver(L"VAD", kHardwareId, package_dir / L"VirtualAudioDriver.inf");
}

VddState vad_state() {
    return detail::device_state(kHardwareId);
}

std::string vad_state_name() {
    switch (vad_state()) {
        case VddState::Enabled: return "enabled";
        case VddState::Disabled: return "disabled";
        case VddState::Failed: return is_secure_boot_enabled() ? "blocked_secure_boot" : "failed";
        case VddState::NotInstalled: return "not_installed";
    }
    return "not_installed";
}

bool set_vad_enabled(bool on) {
    return detail::set_device_enabled(L"VAD", kHardwareId, on);
}

bool restart_vad() {
    return detail::restart_device(L"VAD", kHardwareId);
}

bool vad_installed_by_us() {
    return detail::installed_flag(L"InstalledVad");
}

int uninstall_vad() {
    return detail::uninstall_root_driver(L"VAD", kHardwareId, "root\\virtualaudiodriver");
}

}  // namespace dm::setup
