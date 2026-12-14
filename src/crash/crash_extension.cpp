#include "crash.hpp"
#include "crash_ffi.h"
#include "crash_handler.hpp"

#include <toast/extensions/extension.hpp>
#include <toast/settings/registry.hpp>
#include <toast/log.hpp>
#include <toast/settings/group.hpp>
#include <toast/uri_handler.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>

namespace crash {

namespace {

struct Settings : toast::params::Group<"crash"> {
	bool enabled = param(
	    &enabled,
	    "enabled",
	    true,
	    {.name = "Enabled",
	     .requires_restart = true}
	);
	bool open_reporter = param(
	    &open_reporter,
	    "open_reporter",
	    true,
	    {.name = "Open reporter",
	     .description = "Show the crash reporter window on a crash, if off the crash only appears on the log",
	     .requires_restart = true}
	);
	std::string dump_folder = param(
	    &dump_folder,
	    "dump_folder",
	    std::string {"cache://crashes"},
	    {.name = "Dump folder", .description = "Where the reporter saves the full dump", .requires_restart = true}
	);
};

auto settings() -> Settings& {
	static Settings s;
	// handler installs inside init so read the config groups right away
	static const bool read = [] {
		toast::params::Registry::get().loadFreshGroups();
		return true;
	}();
	(void)read;
	return s;
}

auto enabled() -> bool {
	if (const char* env = std::getenv("TOAST_CRASH_HANDLER"); env != nullptr && (*env == '0' || *env == '1')) {
		return *env == '1';
	}
	return settings().enabled;
}

auto dumpDirectory() -> std::filesystem::path {
	const std::string folder = settings().dump_folder;
	if (folder.empty()) {
		return {};
	}
	if (toast::uri::split(folder)) {
		return toast::uri::resolve(folder).value_or(std::filesystem::path {});
	}
	return std::filesystem::path {folder};
}

class CrashExtension : public toast::Extension {
public:
	void init(toast::ExtensionContext& ctx) override {
		(void)settings();
		if (!enabled()) {
			TOAST_INFO("Crash", "{} is disabled", ctx.manifest().name);
			return;
		}

		const HandlerConfig config {
		  .dump_directory = dumpDirectory(),
		  .install_bin = ctx.installFolder() / "bin",
		  .open_reporter = settings().open_reporter,
		};
		const InstallResult result = install(config);
		if (!result.installed) {
			TOAST_WARN("Crash", "the crash handlers were installed already");
		} else if (config.open_reporter && !result.reporter) {
			TOAST_WARN("Crash", "crash_reporter was not found next to the extension library");
		}
		TOAST_INFO(
		    "Crash",
		    "crash handlers installed ({}), dumps go to {}",
		    result.reporter ? "reporter ready" : "logs only",
		    config.dump_directory.string()
		);
		m_installed = result.installed;
	}

	void load(toast::ExtensionContext& /*ctx*/) override { TOAST_TRACE("Crash", "project open, handlers {}", m_installed ? "active" : "off"); }

	void unload(toast::ExtensionContext& /*ctx*/) override { TOAST_TRACE("Crash", "project closed"); }

	void destroy(toast::ExtensionContext& /*ctx*/) override {
		if (m_installed) {
			uninstall();
			m_installed = false;
			TOAST_INFO("Crash", "crash handlers removed");
		}
	}

private:
	bool m_installed = false;
};

}

}

extern "C" void toast_crash_test(int kind) noexcept {
	crash::triggerTestCrash(static_cast<crash::TestCrash>(kind));
}

TOAST_EXTENSION(crash::CrashExtension)
