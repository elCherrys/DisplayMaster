// Installs / removes the Virtual Audio Driver (root-enumerated device "ROOT\VirtualAudioDriver").
#pragma once

#include <filesystem>

#include "setup/vdd_setup.h"

namespace dm::setup {

// `package_dir` holds VirtualAudioDriver.inf / .cat / .sys. Requires elevation.
int install_vad(const std::filesystem::path& package_dir);
int uninstall_vad();

VddState vad_state();
bool set_vad_enabled(bool on);
bool restart_vad();
bool vad_installed_by_us();

}  // namespace dm::setup
