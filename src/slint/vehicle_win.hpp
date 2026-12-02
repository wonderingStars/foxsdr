// vehicle_win.hpp - "START WITH WINDOWS": the current user's Run entry (vehicle_logic.hpp Autostart), and this program's own path. Windows only; elsewhere the
// entry is reported as not supported and the vehicle screen's key is greyed with the reason.
//
// It writes ONE value under HKCU, kRunValueName, and removes only that value. No installer change is needed to write it; removing it at uninstall is one
// [Registry] line in the installer, which this lane does not edit (REPORT-CV1c.md says what it needs).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <memory>
#include <string>

#include "vehicle_logic.hpp"

namespace foxsdr::slintvehicle {

inline constexpr const char* kRunSubkey = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// The real one, under HKEY_CURRENT_USER\<subkey> (the tests hand it a scratch subkey). Off Windows: supported() is false and nothing happens.
std::unique_ptr<Autostart> makeRunKeyAutostart(const std::string& subkey = kRunSubkey);
// This program's full path, UTF-8; "" when it cannot be had.
std::string executablePath();

}  // namespace foxsdr::slintvehicle
