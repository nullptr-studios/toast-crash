#ifndef _WIN32

#include "crash_handler.hpp"

#include <toast/log.hpp>
#include <toast/types.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <exception>
#include <execinfo.h>
#include <fcntl.h>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace crash {

namespace {

constexpr std::array<int, 5> k_signals {SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE};
constexpr usize k_alt_stack_size = 128 * 1024;
constexpr int k_wait_milliseconds = 1000;

struct CrashInfo {
	int signal = 0;
	void* address = nullptr;
};

CrashInfo g_info;
std::array<char, 320> g_terminate_message {};
std::array<struct sigaction, k_signals.size()> g_previous {};
std::array<char, k_alt_stack_size> g_alt_stack {};
std::array<int, 2> g_wake_pipe {-1, -1};
std::atomic_bool g_installed {false};
std::atomic_bool g_claimed {false};
std::atomic_bool g_done {false};
std::atomic_bool g_stop {false};
std::terminate_handler g_previous_terminate = nullptr;
std::thread g_helper;

auto slotOf(int signal) noexcept -> int {
	for (usize i = 0; i < k_signals.size(); ++i) {
		if (k_signals[i] == signal) {
			return static_cast<int>(i);
		}
	}
	return -1;
}

auto signalName(int signal) noexcept -> const char* {
	switch (signal) {
		case SIGABRT: return "SIGABRT";
		case SIGSEGV: return "SIGSEGV";
		case SIGBUS: return "SIGBUS";
		case SIGILL: return "SIGILL";
		case SIGFPE: return "SIGFPE";
		default: return "signal";
	}
}

auto isForeignImage(const char* path) noexcept -> bool {
	constexpr std::array<const char*, 7> needles {
	  "libcoreclr", "libclrjit", "libclrgc", "libhostfxr", "libhostpolicy", "libSystem.", ".dll"
	};
	for (const char* needle : needles) {
		if (std::strstr(path, needle) != nullptr) {
			return true;
		}
	}
	return false;
}

auto faultIsNative() noexcept -> bool {
	std::array<void*, 6> frames {};
	const int count = backtrace(frames.data(), static_cast<int>(frames.size()));
	for (int i = 1; i <= 3 && i < count; ++i) {
		Dl_info module {};
		if (dladdr(frames[static_cast<usize>(i)], &module) != 0 && module.dli_fname != nullptr) {
			return !isForeignImage(module.dli_fname);
		}
	}
	return false;
}

auto hasPreviousHandler(int slot) noexcept -> bool {
	const struct sigaction& previous = g_previous[static_cast<usize>(slot)];
	if ((previous.sa_flags & SA_SIGINFO) != 0) {
		return previous.sa_sigaction != nullptr;
	}
	return previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN;
}

void callPrevious(int slot, int signal, siginfo_t* info, void* context) noexcept {
	const struct sigaction& previous = g_previous[static_cast<usize>(slot)];
	if ((previous.sa_flags & SA_SIGINFO) != 0) {
		previous.sa_sigaction(signal, info, context);
	} else {
		previous.sa_handler(signal);
	}
}

void waitForFlush() noexcept {
	timespec pause {};
	pause.tv_sec = 0;
	pause.tv_nsec = 1'000'000;
	for (int waited = 0; waited < k_wait_milliseconds && !g_done.load(std::memory_order_acquire); ++waited) {
		nanosleep(&pause, nullptr);
	}
}

void requestFlush(int signal, void* address) noexcept {
	if (!g_claimed.exchange(true)) {
		g_info.signal = signal;
		g_info.address = address;
		const char byte = 1;
		[[maybe_unused]]
		const ssize_t written = write(g_wake_pipe[1], &byte, 1);
	}
	waitForFlush();
}

void helperMain() noexcept {
	char byte = 0;
	ssize_t got = 0;
	do {
		got = read(g_wake_pipe[0], &byte, 1);
	} while (got < 0 && errno == EINTR);
	if (got != 1 || g_stop.load(std::memory_order_acquire)) {
		return;
	}

	std::array<char, 320> reason {};
	if (g_info.signal == 0) {
		std::snprintf(reason.data(), reason.size(), "%s", g_terminate_message.data());
	} else if (g_info.signal == SIGABRT) {
		std::snprintf(reason.data(), reason.size(), "Engine crashed: SIGABRT (abort() was called)");
	} else {
		std::snprintf(reason.data(), reason.size(), "Engine crashed: %s at %p", signalName(g_info.signal), g_info.address);
	}
	TOAST_ERROR("Crash", "{}", reason.data());
	logging::flush();
	g_done.store(true, std::memory_order_release);
}

void dieWithSignal(int signal) noexcept {
	std::signal(signal, SIG_DFL);
	raise(signal);
}

void onFatalSignal(int signal, siginfo_t* info, void* context) {
	const int saved_errno = errno;
	const int slot = slotOf(signal);

	// the debugger has the original fault
	if (logging::_detail::debuggerAttached()) {
		if (slot >= 0 && hasPreviousHandler(slot)) {
			callPrevious(slot, signal, info, context);
		} else {
			dieWithSignal(signal);
		}
		errno = saved_errno;
		return;
	}

	if (signal != SIGABRT && slot >= 0 && hasPreviousHandler(slot) && !faultIsNative()) {
		callPrevious(slot, signal, info, context);
		errno = saved_errno;
		return;
	}

	requestFlush(signal, info != nullptr ? info->si_addr : nullptr);
	dieWithSignal(signal);
	errno = saved_errno;
}

[[noreturn]]
void onTerminate() noexcept {
	// not a signal context so this may allocate
	if (const std::exception_ptr current = std::current_exception()) {
		try {
			std::rethrow_exception(current);
		} catch (const std::exception& e) {
			std::snprintf(
			    g_terminate_message.data(), g_terminate_message.size(), "Engine crashed: unhandled C++ exception: %s", e.what()
			);
		} catch (...) {
			std::snprintf(
			    g_terminate_message.data(), g_terminate_message.size(), "Engine crashed: unhandled C++ exception of an unknown type"
			);
		}
	} else {
		std::snprintf(
		    g_terminate_message.data(),
		    g_terminate_message.size(),
		    "Engine crashed: std::terminate() was called without an active exception"
		);
	}

	requestFlush(0, nullptr);
	// abort raises SIGABRT and the handler finds the crash reported
	std::abort();
}

}

auto install(const HandlerConfig& config) noexcept -> InstallResult {
	(void)config;    // no reporter window on this platform
	if (g_installed.exchange(true)) {
		return {};
	}

	// first use allocates so do it outside a handler
	[[maybe_unused]]
	const bool attached = logging::_detail::debuggerAttached();
	std::array<void*, 2> warm {};
	backtrace(warm.data(), static_cast<int>(warm.size()));

	g_claimed = false;
	g_done = false;
	g_stop = false;

	if (pipe(g_wake_pipe.data()) != 0) {
		g_installed = false;
		return {};
	}
	for (const int descriptor : g_wake_pipe) {
		fcntl(descriptor, F_SETFD, FD_CLOEXEC);
	}

	try {
		g_helper = std::thread(helperMain);
	} catch (...) {
		close(g_wake_pipe[0]);
		close(g_wake_pipe[1]);
		g_installed = false;
		return {};
	}

	// per thread so this one survives a stack overflow
	stack_t alt_stack {};
	alt_stack.ss_sp = g_alt_stack.data();
	alt_stack.ss_size = g_alt_stack.size();
	sigaltstack(&alt_stack, nullptr);

	for (usize i = 0; i < k_signals.size(); ++i) {
		struct sigaction action {};
		action.sa_sigaction = onFatalSignal;
		sigemptyset(&action.sa_mask);
		action.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigaction(k_signals[i], &action, &g_previous[i]);
	}
	g_previous_terminate = std::set_terminate(onTerminate);
	return {.installed = true, .reporter = false};
}

void uninstall() noexcept {
	if (!g_installed.exchange(false)) {
		return;
	}

	for (usize i = 0; i < k_signals.size(); ++i) {
		struct sigaction active {};
		sigaction(k_signals[i], &g_previous[i], &active);
		if (active.sa_sigaction != onFatalSignal) {
			sigaction(k_signals[i], &active, nullptr);
		}
	}

	const std::terminate_handler terminate = std::set_terminate(g_previous_terminate);
	if (terminate != onTerminate) {
		std::set_terminate(terminate);
	}
	g_previous_terminate = nullptr;

	// wake the helper so it ends before the library unloads
	g_stop.store(true, std::memory_order_release);
	const char byte = 0;
	[[maybe_unused]]
	const ssize_t written = write(g_wake_pipe[1], &byte, 1);
	if (g_helper.joinable()) {
		g_helper.join();
	}
	close(g_wake_pipe[0]);
	close(g_wake_pipe[1]);
	g_wake_pipe = {-1, -1};

	stack_t alt_stack {};
	alt_stack.ss_flags = SS_DISABLE;
	sigaltstack(&alt_stack, nullptr);
}

auto reporterStandby() noexcept -> bool {
	return false;
}

}

#endif
