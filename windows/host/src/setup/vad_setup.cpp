#include "setup/vad_setup.h"

#include "setup/driver_setup.h"

namespace dm::setup {
namespace {

constexpr wchar_t kHardwareId[] = L"ROOT\\VirtualAudioDriver";

}  // namespace

int install_vad(const std::filesystem::path& package_dir) {
    return detail::install_root_driver(L"VAD", kHardwareId, package_dir / L"VirtualAudioDriver.inf");
}

VddState vad_state() {
    return detail::device_state(kHardwareId);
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
