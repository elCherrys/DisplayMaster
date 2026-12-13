#include "setup/vdd_setup.h"

#include <windows.h>

#include "setup/driver_setup.h"

namespace dm::setup {
namespace {

constexpr wchar_t kHardwareId[] = L"Root\\MttVDD";

}  // namespace

std::filesystem::path vdd_settings_dir() {
    wchar_t path[MAX_PATH] = {};
    DWORD size = sizeof path;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\MikeTheTech\\VirtualDisplayDriver", L"VDDPATH", RRF_RT_REG_SZ,
                     nullptr, path, &size) == ERROR_SUCCESS &&
        path[0])
        return path;
    return L"C:\\VirtualDisplayDriver";
}

int install_vdd(const std::filesystem::path& package_dir) {
    const auto inf = package_dir / L"MttVDD.inf";
    std::error_code ec;
    if (std::filesystem::exists(inf, ec)) {
        // The driver reads its settings from here; keep an existing configuration.
        const auto settings_dir = vdd_settings_dir();
        std::filesystem::create_directories(settings_dir, ec);
        const auto settings = settings_dir / L"vdd_settings.xml";
        if (!std::filesystem::exists(settings, ec))
            std::filesystem::copy_file(package_dir / L"vdd_settings.xml", settings, ec);
    }
    return detail::install_root_driver(L"VDD", kHardwareId, inf);
}

VddState vdd_state() {
    return detail::device_state(kHardwareId);
}

bool set_vdd_enabled(bool on) {
    return detail::set_device_enabled(L"VDD", kHardwareId, on);
}

bool restart_vdd() {
    return detail::restart_device(L"VDD", kHardwareId);
}

bool vdd_installed_by_us() {
    return detail::installed_flag(L"InstalledVdd");
}

int uninstall_vdd() {
    return detail::uninstall_root_driver(L"VDD", kHardwareId, "root\\mttvdd");
}

}  // namespace dm::setup
