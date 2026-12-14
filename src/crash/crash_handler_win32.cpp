#ifdef _WIN32

#include "crash_handler.hpp"

#include <toast/diagnostics.hpp>
#include <toast/log.hpp>
#include <toast/types.hpp>

#include <array>
#include <atomic>
#include <crtdbg.h>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <string>
#include <windows.h>

namespace crash {

namespace {

enum class Kind : u8 {
	exception = 0,
	crt_report = 1,
	terminate = 2,
	pure_call = 3,
	invalid_parameter = 4,
	abort = 5,
};

constexpr DWORD k_software_crash_code = 0xE0544F53;
constexpr DWORD k_status_heap_corruption = 0xC0000374;

struct SharedState {
	std::array<char, 4096> message {};
	EXCEPTION_RECORD record {};
	CONTEXT context {};
	EXCEPTION_POINTERS pointers {};
};

SharedState g_shared;
Kind g_kind = Kind::exception;
DWORD g_crashed_thread = 0;

struct ReporterHandoff {
	DWORD tid = 0;
	i32 kind = 0;
	u64 pointers = 0;
	u64 message = 0;
	std::array<wchar_t, MAX_PATH> dump_directory {};
};

static_assert(offsetof(ReporterHandoff, dump_directory) == 24);

ReporterHandoff g_handoff;
PROCESS_INFORMATION g_standby {};
HANDLE g_standby_job = nullptr;

std::array<wchar_t, MAX_PATH> g_reporter_path {};
std::array<wchar_t, MAX_PATH> g_dump_directory {};
std::array<wchar_t, 4 * MAX_PATH> g_command_line {};
std::array<char, 4096> g_scratch_message {};

std::atomic_bool g_installed {false};
std::atomic<DWORD> g_reporting_thread {0};
bool g_reporter_ready = false;
std::atomic_bool g_logs_flushed {false};
std::array<char, 320> g_flush_reason {};
toast::diagnostics::Backtrace g_flush_trace {};

LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;
bool g_filter_installed = false;
PVOID g_vectored_handle = nullptr;
std::terminate_handler g_previous_terminate = nullptr;
_purecall_handler g_previous_purecall = nullptr;
_invalid_parameter_handler g_previous_invalid_parameter = nullptr;
void (*g_previous_abort_signal)(int) = SIG_DFL;
bool g_crt_hooks_installed = false;

auto fileExists(const wchar_t* path) noexcept -> bool {
	const DWORD attributes = GetFileAttributesW(path);
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

auto tryReporterIn(const wchar_t* directory) noexcept -> bool {
	std::array<wchar_t, MAX_PATH> candidate {};
	if (swprintf_s(candidate.data(), candidate.size(), L"%ls\\crash_reporter.exe", directory) < 0) {
		return false;
	}
	return GetFullPathNameW(candidate.data(), MAX_PATH, g_reporter_path.data(), nullptr) != 0 && fileExists(g_reporter_path.data());
}

auto moduleDirectory(HMODULE module, std::array<wchar_t, MAX_PATH>& directory) noexcept -> bool {
	const DWORD length = GetModuleFileNameW(module, directory.data(), MAX_PATH);
	if (length == 0 || length >= MAX_PATH) {
		return false;
	}
	if (wchar_t* slash = wcsrchr(directory.data(), L'\\')) {
		*slash = L'\0';
	}
	return true;
}

auto resolveReporter(const std::wstring& install_bin) noexcept -> bool {
	const DWORD override_length = GetEnvironmentVariableW(L"TOAST_CRASH_REPORTER", g_reporter_path.data(), MAX_PATH);
	if (override_length > 0 && override_length < MAX_PATH) {
		return fileExists(g_reporter_path.data());
	}

	if (!install_bin.empty() && tryReporterIn(install_bin.c_str())) {
		return true;
	}

	HMODULE self = nullptr;
	std::array<wchar_t, MAX_PATH> directory {};
	if (GetModuleHandleExW(
	        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	        reinterpret_cast<LPCWSTR>(&g_shared),
	        &self
	    ) &&
	    moduleDirectory(self, directory) && tryReporterIn(directory.data())) {
		return true;
	}

	return moduleDirectory(nullptr, directory) && tryReporterIn(directory.data());
}
auto WINAPI launchReporter(LPVOID) -> DWORD {
	swprintf_s(
	    g_command_line.data(),
	    g_command_line.size(),
	    L"\"%ls\" --pid %lu --tid %lu --pointers 0x%llx --message 0x%llx --kind %d --dump-dir \"%ls\"",
	    g_reporter_path.data(),
	    GetCurrentProcessId(),
	    g_crashed_thread,
	    static_cast<unsigned long long>(reinterpret_cast<usize>(&g_shared.pointers)),
	    static_cast<unsigned long long>(reinterpret_cast<usize>(g_shared.message.data())),
	    static_cast<int>(g_kind),
	    g_dump_directory.data()
	);

	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(nullptr, g_command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
		// NOLINTNEXTLINE(modernize-use-std-print) fprintf since this runs mid-crash where the heap may be broken
		std::fprintf(stderr, "[Crash] Could not start the crash reporter (error %lu)\n", GetLastError());
		return 1;
	}

	WaitForSingleObject(process.hProcess, INFINITE);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return 0;
}

void startStandbyReporter() noexcept {
	g_handoff.pointers = reinterpret_cast<usize>(&g_shared.pointers);
	g_handoff.message = reinterpret_cast<usize>(g_shared.message.data());
	swprintf_s(
	    g_command_line.data(),
	    g_command_line.size(),
	    L"\"%ls\" --pid %lu --handoff 0x%llx",
	    g_reporter_path.data(),
	    GetCurrentProcessId(),
	    static_cast<unsigned long long>(reinterpret_cast<usize>(&g_handoff))
	);

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (job == nullptr || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
		if (job != nullptr) {
			CloseHandle(job);
		}
		return;
	}

	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(
	        nullptr, g_command_line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process
	    )) {
		CloseHandle(job);
		return;
	}
	if (!AssignProcessToJobObject(job, process.hProcess)) {
		TerminateProcess(process.hProcess, 0);
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		CloseHandle(job);
		return;
	}
	g_standby_job = job;
	g_standby = process;
}

void stopStandbyReporter() noexcept {
	if (g_standby.hProcess != nullptr) {
		TerminateProcess(g_standby.hProcess, 0);
		WaitForSingleObject(g_standby.hProcess, 2000);
		CloseHandle(g_standby.hThread);
		CloseHandle(g_standby.hProcess);
	}
	g_standby = {};
	if (g_standby_job != nullptr) {
		CloseHandle(g_standby_job);
		g_standby_job = nullptr;
	}
}

auto WINAPI flushLogsThread(LPVOID) -> DWORD {
	toast::diagnostics::flushLogsForCrash(g_flush_reason.data(), g_flush_trace);
	return 0;
}

void flushLogs(const EXCEPTION_POINTERS* pointers, const char* message) noexcept {
	if (g_logs_flushed.exchange(true)) {
		return;
	}

	if (message != nullptr) {
		std::snprintf(g_flush_reason.data(), g_flush_reason.size(), "Engine crashed: %s", message);
	} else if (pointers != nullptr) {
		std::snprintf(
		    g_flush_reason.data(),
		    g_flush_reason.size(),
		    "Engine crashed: exception 0x%08lX at 0x%p",
		    pointers->ExceptionRecord->ExceptionCode,
		    pointers->ExceptionRecord->ExceptionAddress
		);
	} else {
		std::snprintf(g_flush_reason.data(), g_flush_reason.size(), "Engine crashed");
	}

	// stack taken on the crashed thread and not symbolized since that allocates
	g_flush_trace = toast::diagnostics::captureBacktrace();

	// own thread with a timeout since the logger may hold the broken lock
	if (HANDLE thread = CreateThread(nullptr, 256 * 1024, flushLogsThread, nullptr, 0, nullptr)) {
		WaitForSingleObject(thread, 1500);
		CloseHandle(thread);
	}
}

[[noreturn]]
void report(Kind kind, const EXCEPTION_POINTERS* pointers, const char* message) noexcept {
	const DWORD self = GetCurrentThreadId();
	DWORD expected = 0;
	if (!g_reporting_thread.compare_exchange_strong(expected, self)) {
		if (expected == self) {
			TerminateProcess(GetCurrentProcess(), k_software_crash_code);
		}
		for (;;) {
			Sleep(INFINITE);
		}
	}

	g_kind = kind;
	g_crashed_thread = self;
	if (message != nullptr) {
		strncpy_s(g_shared.message.data(), g_shared.message.size(), message, _TRUNCATE);
	}

	if (pointers != nullptr) {
		g_shared.record = *pointers->ExceptionRecord;
		g_shared.context = *pointers->ContextRecord;
	} else {
		RtlCaptureContext(&g_shared.context);
		g_shared.record = EXCEPTION_RECORD {};
		g_shared.record.ExceptionCode = k_software_crash_code;
#if defined(_M_X64)
		g_shared.record.ExceptionAddress = reinterpret_cast<PVOID>(g_shared.context.Rip);
#endif
	}
	g_shared.pointers.ExceptionRecord = &g_shared.record;
	g_shared.pointers.ContextRecord = &g_shared.context;

	flushLogs(pointers, message);

	// resuming allocates nothing so it works under the heap lock
	if (g_standby.hProcess != nullptr) {
		g_handoff.tid = g_crashed_thread;
		g_handoff.kind = static_cast<i32>(g_kind);
		wcsncpy_s(g_handoff.dump_directory.data(), g_handoff.dump_directory.size(), g_dump_directory.data(), _TRUNCATE);
		ResumeThread(g_standby.hThread);
		WaitForSingleObject(g_standby.hProcess, INFINITE);
	} else if (HANDLE thread = CreateThread(nullptr, 256 * 1024, launchReporter, nullptr, 0, nullptr)) {
		// fresh thread since a stack overflow leaves this one too little stack
		WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
	}

	TerminateProcess(GetCurrentProcess(), pointers != nullptr ? pointers->ExceptionRecord->ExceptionCode : k_software_crash_code);
	for (;;) {
		Sleep(INFINITE);
	}
}

auto isFaultSomeoneElseHandles(PVOID address) noexcept -> bool {
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
	        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	        static_cast<LPCWSTR>(address),
	        &module
	    )) {
		return true;    // JIT compiled code
	}

	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(module) + dos->e_lfanew);
	if (nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].VirtualAddress != 0) {
		return true;    // managed assembly holding ReadyToRun code
	}

	for (const wchar_t* name : {L"coreclr.dll", L"clrjit.dll", L"clrgc.dll", L"kernelbase.dll", L"kernel32.dll"}) {
		if (GetModuleHandleW(name) == module) {
			return true;
		}
	}
	return false;
}

auto isCrashCode(DWORD code) noexcept -> bool {
	switch (code) {
		case EXCEPTION_ACCESS_VIOLATION:
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
		case EXCEPTION_BREAKPOINT:
		case EXCEPTION_DATATYPE_MISALIGNMENT:
		case EXCEPTION_ILLEGAL_INSTRUCTION:
		case EXCEPTION_IN_PAGE_ERROR:
		case EXCEPTION_INT_DIVIDE_BY_ZERO:
		case EXCEPTION_PRIV_INSTRUCTION:
		case EXCEPTION_STACK_OVERFLOW:
		case k_status_heap_corruption: return true;
		default: return false;
	}
}

auto CALLBACK onVectoredException(EXCEPTION_POINTERS* pointers) -> LONG {
	if (!isCrashCode(pointers->ExceptionRecord->ExceptionCode)) {
		return EXCEPTION_CONTINUE_SEARCH;
	}

	// vectored handlers see everything first so let a debugger have it
	if (IsDebuggerPresent() || isFaultSomeoneElseHandles(pointers->ExceptionRecord->ExceptionAddress)) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	report(Kind::exception, pointers, nullptr);
}

auto CALLBACK onVectoredLogsOnly(EXCEPTION_POINTERS* pointers) -> LONG {
	if (isCrashCode(pointers->ExceptionRecord->ExceptionCode) && !IsDebuggerPresent() &&
	    !isFaultSomeoneElseHandles(pointers->ExceptionRecord->ExceptionAddress)) {
		flushLogs(pointers, nullptr);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

#ifdef _DEBUG
// NOLINTNEXTLINE(readability-non-const-parameter) signature fixed by _CRT_REPORT_HOOK
auto __cdecl onCrtReport(int type, char* message, int* return_value) -> int {
	(void)return_value;
	if (type == _CRT_WARN || IsDebuggerPresent()) {
		return FALSE;
	}
	report(Kind::crt_report, nullptr, message);
}

// NOLINTNEXTLINE(readability-non-const-parameter) signature fixed by _CRT_REPORT_HOOKW
auto __cdecl onCrtReportWide(int type, wchar_t* message, int* return_value) -> int {
	(void)return_value;
	if (type == _CRT_WARN || IsDebuggerPresent()) {
		return FALSE;
	}
	WideCharToMultiByte(
	    CP_UTF8, 0, message, -1, g_scratch_message.data(), static_cast<int>(g_scratch_message.size() - 1), nullptr, nullptr
	);
	report(Kind::crt_report, nullptr, g_scratch_message.data());
}
#endif

[[noreturn]]
void onTerminate() noexcept {
	const char* message = "std::terminate() was called without an active exception";
	if (const std::exception_ptr current = std::current_exception()) {
		try {
			std::rethrow_exception(current);
		} catch (const std::exception& e) {
			std::snprintf(g_scratch_message.data(), g_scratch_message.size(), "Unhandled C++ exception: %s", e.what());
			message = g_scratch_message.data();
		} catch (...) { message = "Unhandled C++ exception of a type not derived from std::exception"; }
	}

	if (IsDebuggerPresent()) {
		std::abort();
	}
	if (!g_reporter_ready) {
		flushLogs(nullptr, message);
		std::abort();
	}
	report(Kind::terminate, nullptr, message);
}

void __cdecl onPureCall() {
	if (!IsDebuggerPresent()) {
		if (!g_reporter_ready) {
			flushLogs(nullptr, "A pure virtual function was called");
			std::abort();
		}
		report(Kind::pure_call, nullptr, "A pure virtual function was called");
	}
	std::abort();
}

void __cdecl onInvalidParameter(
    const wchar_t* expression, const wchar_t* function, const wchar_t* file, unsigned int line, usize reserved
) {
	(void)reserved;
	if (IsDebuggerPresent()) {
		__debugbreak();
		return;
	}

	// release crts pass nulls
	std::array<wchar_t, 1024> text {};
	swprintf_s(
	    text.data(),
	    text.size(),
	    L"%ls in %ls (%ls:%u)",
	    expression != nullptr ? expression : L"?",
	    function != nullptr ? function : L"?",
	    file != nullptr ? file : L"?",
	    line
	);
	WideCharToMultiByte(
	    CP_UTF8, 0, text.data(), -1, g_scratch_message.data(), static_cast<int>(g_scratch_message.size() - 1), nullptr, nullptr
	);
	if (!g_reporter_ready) {
		flushLogs(nullptr, g_scratch_message.data());
		std::abort();
	}
	report(Kind::invalid_parameter, nullptr, g_scratch_message.data());
}

void __cdecl onAbortSignal(int signal) {
	(void)signal;
	if (!IsDebuggerPresent()) {
		if (!g_reporter_ready) {
			flushLogs(nullptr, "abort() was called");
			// abort() raises SIGABRT again, the default action ends the process
			std::signal(SIGABRT, SIG_DFL);
			std::abort();
		}
		report(Kind::abort, nullptr, "abort() was called");
	}
}

auto CALLBACK onUnhandledException(EXCEPTION_POINTERS* pointers) -> LONG {
	if (!isFaultSomeoneElseHandles(pointers->ExceptionRecord->ExceptionAddress)) {
		flushLogs(pointers, nullptr);
	}
	return g_previous_filter != nullptr ? g_previous_filter(pointers) : EXCEPTION_CONTINUE_SEARCH;
}

void storeDumpDirectory(const std::filesystem::path& directory) noexcept {
	g_dump_directory[0] = L'\0';
	try {
		std::wstring text = std::filesystem::path(directory).make_preferred().lexically_normal().wstring();
		while (!text.empty() && (text.back() == L'\\' || text.back() == L'/')) {
			text.pop_back();
		}
		wcsncpy_s(g_dump_directory.data(), g_dump_directory.size(), text.c_str(), _TRUNCATE);
	} catch (...) { g_dump_directory[0] = L'\0'; }
}

}

auto install(const HandlerConfig& config) noexcept -> InstallResult {
	if (g_installed.exchange(true)) {
		return {};
	}

	// fresh copy of the library starts clear so a failed uninstall must not leak
	g_logs_flushed = false;
	g_reporting_thread = 0;
	storeDumpDirectory(config.dump_directory);
	g_reporter_ready = config.open_reporter && resolveReporter(config.install_bin.wstring());

	if (g_reporter_ready) {
		startStandbyReporter();
		// first in the chain so managed faults pass through
		g_vectored_handle = AddVectoredExceptionHandler(1, onVectoredException);
	} else {
		g_vectored_handle = AddVectoredExceptionHandler(1, onVectoredLogsOnly);
		g_previous_filter = SetUnhandledExceptionFilter(onUnhandledException);
		g_filter_installed = true;
	}
	g_previous_terminate = std::set_terminate(onTerminate);
	g_previous_purecall = _set_purecall_handler(onPureCall);
	g_previous_invalid_parameter = _set_invalid_parameter_handler(onInvalidParameter);
	g_previous_abort_signal = std::signal(SIGABRT, onAbortSignal);
#ifdef _DEBUG
	_CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, onCrtReport);
	_CrtSetReportHookW2(_CRT_RPTHOOK_INSTALL, onCrtReportWide);
	g_crt_hooks_installed = true;
#endif
	return {.installed = true, .reporter = g_reporter_ready};
}

void uninstall() noexcept {
	if (!g_installed.exchange(false)) {
		return;
	}

#ifdef _DEBUG
	if (g_crt_hooks_installed) {
		_CrtSetReportHook2(_CRT_RPTHOOK_REMOVE, onCrtReport);
		_CrtSetReportHookW2(_CRT_RPTHOOK_REMOVE, onCrtReportWide);
	}
#endif
	g_crt_hooks_installed = false;

	if (g_vectored_handle != nullptr) {
		RemoveVectoredExceptionHandler(g_vectored_handle);
		g_vectored_handle = nullptr;
	}

	if (g_filter_installed) {
		const LPTOP_LEVEL_EXCEPTION_FILTER active = SetUnhandledExceptionFilter(g_previous_filter);
		if (active != onUnhandledException) {
			SetUnhandledExceptionFilter(active);
		}
		g_filter_installed = false;
		g_previous_filter = nullptr;
	}

	const std::terminate_handler terminate = std::set_terminate(g_previous_terminate);
	if (terminate != onTerminate) {
		std::set_terminate(terminate);
	}
	g_previous_terminate = nullptr;

	const _purecall_handler purecall = _set_purecall_handler(g_previous_purecall);
	if (purecall != onPureCall) {
		_set_purecall_handler(purecall);
	}
	g_previous_purecall = nullptr;

	const _invalid_parameter_handler invalid = _set_invalid_parameter_handler(g_previous_invalid_parameter);
	if (invalid != onInvalidParameter) {
		_set_invalid_parameter_handler(invalid);
	}
	g_previous_invalid_parameter = nullptr;

	void (*abort_signal)(int) = std::signal(SIGABRT, g_previous_abort_signal == SIG_ERR ? SIG_DFL : g_previous_abort_signal);
	if (abort_signal != onAbortSignal && abort_signal != SIG_ERR) {
		std::signal(SIGABRT, abort_signal);
	}
	g_previous_abort_signal = SIG_DFL;

	stopStandbyReporter();
	g_reporter_ready = false;
}

auto reporterStandby() noexcept -> bool {
	if (g_standby.hProcess == nullptr) {
		return false;
	}
	return WaitForSingleObject(g_standby.hProcess, 0) == WAIT_TIMEOUT;
}

}

#endif
