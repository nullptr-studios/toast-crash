/**
 * @file crash_handler.hpp
 * @author dario
 * @date 14 Sep 2026
 */

#pragma once

#include <filesystem>

namespace crash {

struct HandlerConfig {
	std::filesystem::path dump_directory;
	std::filesystem::path install_bin;
	bool open_reporter = true;
};

struct InstallResult {
	bool installed = false;
	bool reporter = false;
};

auto install(const HandlerConfig& config) noexcept -> InstallResult;

void uninstall() noexcept;

[[nodiscard]]
auto reporterStandby() noexcept -> bool;

}
