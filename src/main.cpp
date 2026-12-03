#include "core.hpp"

#include <sddl.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using m720::Log;
constexpr wchar_t transport_mutex[] = L"Local\\M720Mapper-B015"; // interoperates with previous mappers
constexpr std::uint64_t log_limit = 1024 * 1024;
constexpr DWORD shutdown_timeout = 45000;

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) noexcept
        : handle_(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    HANDLE get() const noexcept { return handle_; }
    HANDLE* put() noexcept {
        reset();
        return &handle_;
    }
    explicit operator bool() const noexcept { return handle_ != nullptr; }

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_) CloseHandle(handle_);
        handle_ = (handle == INVALID_HANDLE_VALUE) ? nullptr : handle;
    }

private:
    HANDLE handle_{};
};

struct LocalMemory {
    HLOCAL pointer{};
    ~LocalMemory() { if (pointer) LocalFree(pointer); }
};

[[noreturn]] void throw_win32(DWORD error, std::string_view operation) {
    throw std::runtime_error(std::format("{} failed (Win32 error {}).", operation, error));
}

void check_bool(BOOL ok, std::string_view operation) {
    if (!ok) throw_win32(GetLastError(), operation);
}

std::wstring utf8_to_wide(std::string_view text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

std::string wide_to_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

class InstanceSecurity {
public:
    InstanceSecurity() {
        UniqueHandle token;
        check_bool(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, token.put()), "OpenProcessToken");
        DWORD bytes{};
        GetTokenInformation(token.get(), TokenUser, nullptr, 0, &bytes);
        if (!bytes) throw_win32(GetLastError(), "GetTokenInformation");
        std::vector<std::max_align_t> buffer((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        check_bool(GetTokenInformation(token.get(), TokenUser, buffer.data(), bytes, &bytes), "GetTokenInformation");
        const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
        PWSTR sid{};
        check_bool(ConvertSidToStringSidW(user->User.Sid, &sid), "ConvertSidToStringSidW");
        const LocalMemory sid_memory{sid};
        prefix_ = std::wstring(L"Local\\M720Mapper.Native.") + sid;
        const auto sddl = std::wstring(L"D:P(A;;GA;;;") + sid + L")";
        PSECURITY_DESCRIPTOR descriptor{};
        check_bool(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr), "ConvertStringSecurityDescriptor");
        descriptor_.pointer = descriptor;
        attributes_.lpSecurityDescriptor = descriptor;
    }

    SECURITY_ATTRIBUTES* attributes() { return &attributes_; }
    std::wstring name(std::wstring_view kind) const { return prefix_ + L"." + std::wstring(kind); }

private:
    LocalMemory descriptor_;
    SECURITY_ATTRIBUTES attributes_{sizeof(attributes_), nullptr, FALSE};
    std::wstring prefix_;
};

std::wstring app_directory() {
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size) throw_win32(GetLastError(), "GetEnvironmentVariableW(LOCALAPPDATA)");
    std::wstring value(size, L'\0');
    const auto count = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), size);
    if (!count || count >= size) throw_win32(GetLastError(), "GetEnvironmentVariableW(LOCALAPPDATA)");
    value.resize(count);
    if (!value.empty() && value.back() != L'\\' && value.back() != L'/') value.push_back(L'\\');
    value += L"M720Mapper";
    return value;
}

std::string time_stamp() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
}

void console(std::string_view message, DWORD stream = STD_OUTPUT_HANDLE) {
    const auto handle = GetStdHandle(stream);
    if (!handle || handle == INVALID_HANDLE_VALUE) return;
    DWORD ignored{};
    DWORD mode{};
    if (GetConsoleMode(handle, &mode)) {
        const auto line = utf8_to_wide(std::string(message) + "\r\n");
        WriteConsoleW(handle, line.c_str(), static_cast<DWORD>(line.size()), &ignored, nullptr);
    } else {
        const auto line = std::string(message) + "\r\n";
        WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &ignored, nullptr);
    }
}

class FileLogger {
public:
    FileLogger(std::wstring directory, std::wstring filename, bool echo)
        : directory_(std::move(directory)), path_(directory_ + L"\\" + filename), echo_(echo) {}

    void write(std::string_view message) {
        std::scoped_lock lock(mutex_);
        if (echo_) console(message);
        const auto line = time_stamp() + " " + std::string(message) + "\r\n";

        CreateDirectoryW(directory_.c_str(), nullptr);

        WIN32_FILE_ATTRIBUTE_DATA attrs{};
        if (GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &attrs)) {
            const std::uint64_t size = (static_cast<std::uint64_t>(attrs.nFileSizeHigh) << 32) | attrs.nFileSizeLow;
            if (size + line.size() > log_limit) {
                const auto previous = path_ + L".1";
                MoveFileExW(path_.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }

        UniqueHandle file(CreateFileW(
            path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (file) {
            DWORD written{};
            WriteFile(file.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
    }

private:
    std::wstring directory_;
    std::wstring path_;
    bool echo_;
    std::mutex mutex_;
};

class MutexLease {
public:
    explicit MutexLease(HANDLE mutex) : mutex_(mutex) {
        const auto result = WaitForSingleObject(mutex_, 0);
        if (result == WAIT_FAILED) throw_win32(GetLastError(), "WaitForSingleObject(mutex)");
        owned_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
    ~MutexLease() { if (owned_) ReleaseMutex(mutex_); }
    explicit operator bool() const { return owned_; }
private:
    HANDLE mutex_;
    bool owned_{};
};

UniqueHandle ipc_event(InstanceSecurity& security, std::wstring_view name) {
    UniqueHandle result(CreateEventW(security.attributes(), TRUE, FALSE, security.name(name).c_str()));
    check_bool(static_cast<BOOL>(static_cast<bool>(result)), "CreateEventW");
    check_bool(ResetEvent(result.get()), "ResetEvent");
    return result;
}

UniqueHandle open_ipc_event(const InstanceSecurity& security, std::wstring_view name, DWORD rights) {
    UniqueHandle result(OpenEventW(rights, FALSE, security.name(name).c_str()));
    if (!result && GetLastError() != ERROR_FILE_NOT_FOUND) throw_win32(GetLastError(), "OpenEventW");
    return result;
}

UniqueHandle open_transport_mutex() {
    UniqueHandle result(CreateMutexW(nullptr, FALSE, transport_mutex));
    check_bool(static_cast<BOOL>(static_cast<bool>(result)), "CreateMutexW");
    return result;
}

int resident(bool echo) {
    InstanceSecurity security;
    UniqueHandle instance(CreateMutexW(security.attributes(), FALSE, security.name(L"instance").c_str()));
    check_bool(static_cast<BOOL>(static_cast<bool>(instance)), "CreateMutexW");
    const MutexLease owner(instance.get());
    if (!owner) {
        if (echo) console("M720 Mapper is already running.");
        return 0;
    }

    FileLogger logger(app_directory(), L"Mapper.log", echo);
    const Log log = [&logger](std::string_view message) { logger.write(message); };
    auto transport = open_transport_mutex();
    const MutexLease transport_owner(transport.get());
    if (!transport_owner) {
        log("M720 Mapper or the previous mapper already owns the Bluetooth transport.");
        return 2;
    }

    auto active = ipc_event(security, L"active");
    auto waiting = ipc_event(security, L"waiting");
    auto finished = ipc_event(security, L"finished");
    auto failed = ipc_event(security, L"failed");
    auto stop = ipc_event(security, L"stop");
    try {
        m720::run_mapper(stop.get(), active.get(), waiting.get(), log);
        SetEvent(finished.get());
        return 0;
    } catch (const std::exception& ex) {
        log(ex.what());
    }
    SetEvent(failed.get());
    return 2;
}

int status_or_stop(bool stop_requested) {
    InstanceSecurity security;
    UniqueHandle instance(OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, security.name(L"instance").c_str()));
    if (!instance) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) throw_win32(GetLastError(), "OpenMutexW");
        console("M720 Mapper is stopped in this session.");
        return stop_requested ? 0 : 3;
    }
    const MutexLease stopped(instance.get());
    if (stopped) {
        console("M720 Mapper is stopped in this session.");
        return stop_requested ? 0 : 3;
    }
    auto stop = open_ipc_event(security, L"stop", stop_requested ? EVENT_MODIFY_STATE : SYNCHRONIZE);
    if (!stop) {
        console("M720 Mapper is initializing. Try again shortly.");
        return 4;
    }

    if (!stop_requested) {
        auto active = open_ipc_event(security, L"active", SYNCHRONIZE);
        if (active && WaitForSingleObject(active.get(), 0) == WAIT_OBJECT_0) {
            console("M720 Mapper is running and the shortcuts are active.");
            return 0;
        }
        auto waiting = open_ipc_event(security, L"waiting", SYNCHRONIZE);
        if (waiting && WaitForSingleObject(waiting.get(), 0) == WAIT_OBJECT_0) {
            console("M720 Mapper is running and waiting for the Bluetooth M720.");
            return 1;
        }
        console("M720 Mapper is initializing or retrying the Bluetooth connection.");
        return 4;
    }

    auto finished = open_ipc_event(security, L"finished", SYNCHRONIZE);
    auto failed = open_ipc_event(security, L"failed", SYNCHRONIZE);
    if (!finished || !failed) {
        console("M720 Mapper already stopped.");
        return 0;
    }
    check_bool(SetEvent(stop.get()), "SetEvent(stop)");
    const std::array completions{finished.get(), failed.get()};
    const auto result = WaitForMultipleObjects(
        static_cast<DWORD>(completions.size()), completions.data(), FALSE, shutdown_timeout);
    if (result == WAIT_FAILED) throw_win32(GetLastError(), "WaitForMultipleObjects");
    if (result == WAIT_OBJECT_0) {
        console("M720 Mapper stopped gracefully.");
        return 0;
    }
    if (result == WAIT_OBJECT_0 + 1) {
        console("M720 Mapper reported an error during shutdown. See Mapper.log.", STD_ERROR_HANDLE);
        return 2;
    }
    console("M720 Mapper has not acknowledged shutdown. See Mapper.log.", STD_ERROR_HANDLE);
    return 2;
}

int listen_seconds(const wchar_t* value) {
    const auto text = wide_to_utf8(value);
    int seconds{};
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, seconds);
    if (result.ec != std::errc{} || result.ptr != end || seconds < 1 || seconds > 120) {
        throw std::invalid_argument("Listen duration must be an integer from 1 to 120 seconds.");
    }
    return seconds;
}

constexpr wchar_t run_key_path[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t run_value_name[] = L"M720Mapper";

std::wstring current_executable_path() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!len) throw_win32(GetLastError(), "GetModuleFileNameW");
        if (len < path.size()) {
            path.resize(len);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

bool paths_equal_ci(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i] >= L'A' && a[i] <= L'Z' ? static_cast<wchar_t>(a[i] + (L'a' - L'A')) : a[i];
        wchar_t cb = b[i] >= L'A' && b[i] <= L'Z' ? static_cast<wchar_t>(b[i] + (L'a' - L'A')) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

int install_self() {
    const auto dir = app_directory();
    const auto dest = dir + L"\\M720Mapper.exe";
    const auto src = current_executable_path();

    // Gracefully stop any running instance in this session first.
    const int stop_rc = status_or_stop(true);
    if (stop_rc != 0) {
        console("Could not stop existing M720 Mapper instance.", STD_ERROR_HANDLE);
        return 2;
    }
    Sleep(250);

    CreateDirectoryW(dir.c_str(), nullptr);
    if (!paths_equal_ci(src, dest)) {
        // Retry briefly in case the stopped process is still releasing its image mapping.
        BOOL copied = FALSE;
        for (int attempt = 0; attempt < 20; ++attempt) {
            copied = CopyFileW(src.c_str(), dest.c_str(), FALSE);
            if (copied) break;
            Sleep(150);
        }
        check_bool(copied, "CopyFileW");
    }

    // Register per-user startup in HKCU Run (no admin privileges required).
    HKEY key{};
    const LSTATUS open_res = RegCreateKeyExW(
        HKEY_CURRENT_USER, run_key_path, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (open_res != ERROR_SUCCESS) throw_win32(static_cast<DWORD>(open_res), "RegCreateKeyExW");
    const std::wstring quoted = L"\"" + dest + L"\"";
    const LSTATUS set_res = RegSetValueExW(
        key, run_value_name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(quoted.c_str()),
        static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (set_res != ERROR_SUCCESS) throw_win32(static_cast<DWORD>(set_res), "RegSetValueExW");

    // Launch the installed resident process hidden.
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cmdline = quoted;
    BOOL started = CreateProcessW(
        dest.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_BREAKAWAY_FROM_JOB, nullptr, dir.c_str(), &si, &pi);
    if (!started) {
        cmdline = quoted;
        started = CreateProcessW(
            dest.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, dir.c_str(), &si, &pi);
    }
    check_bool(started, "CreateProcessW");
    CloseHandle(pi.hThread);
    UniqueHandle proc(pi.hProcess);

    // Wait briefly until active (0) or waiting (1).
    const ULONGLONG deadline = GetTickCount64() + 15000;
    while (GetTickCount64() < deadline) {
        if (WaitForSingleObject(proc.get(), 200) == WAIT_OBJECT_0) {
            console("Installed M720 Mapper exited unexpectedly. See Mapper.log.", STD_ERROR_HANDLE);
            return 2;
        }
        InstanceSecurity security;
        auto active = open_ipc_event(security, L"active", SYNCHRONIZE);
        if (active && WaitForSingleObject(active.get(), 0) == WAIT_OBJECT_0) {
            console(std::format("Installed and active at {} (PID {}). Startup enabled.", wide_to_utf8(dest), pi.dwProcessId));
            return 0;
        }
        auto waiting = open_ipc_event(security, L"waiting", SYNCHRONIZE);
        if (waiting && WaitForSingleObject(waiting.get(), 0) == WAIT_OBJECT_0) {
            console(std::format("Installed and waiting for M720 at {} (PID {}). Startup enabled.", wide_to_utf8(dest), pi.dwProcessId));
            return 0;
        }
    }
    console(std::format("Installed at {} (PID {}), still initializing. Startup enabled.", wide_to_utf8(dest), pi.dwProcessId));
    return 0;
}

int uninstall_self() {
    const int stop_rc = status_or_stop(true);
    if (stop_rc != 0) return 2;

    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, run_key_path, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, run_value_name);
        RegCloseKey(key);
    }

    const auto dest = app_directory() + L"\\M720Mapper.exe";
    const auto src = current_executable_path();
    if (!paths_equal_ci(src, dest)) {
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (DeleteFileW(dest.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) break;
            Sleep(150);
        }
        console("M720 Mapper uninstalled and startup entry removed.");
    } else {
        console("M720 Mapper stopped and startup entry removed. You may now delete M720Mapper.exe.");
    }
    return 0;
}

int cli(int argc, wchar_t** argv) {
    if (argc <= 1) return resident(false);
    const std::wstring_view command(argv[1]);
    if (argc > (command == L"--listen" ? 3 : 2)) throw std::invalid_argument("Unexpected arguments. Use --help.");

    if (command == L"--help") {
        console("M720Mapper.exe            Run hidden. Use --stop to stop.");
        console("M720Mapper.exe --install  Install to %LOCALAPPDATA%\\M720Mapper, enable startup, and start.");
        console("M720Mapper.exe --uninstall Stop, disable startup, and remove installed executable.");
        console("M720Mapper.exe --run      Run now and print log messages.");
        console("M720Mapper.exe --status   Show status for this user and session.");
        console("M720Mapper.exe --stop     Restore reporting and stop gracefully.");
        console("M720Mapper.exe --diagnose Enumerate and read the GATT service.");
        console("M720Mapper.exe --probe    Query HID++ and button reporting.");
        console("M720Mapper.exe --listen [seconds]  Listen for already-diverted buttons (1-120, default 30).");
        return 0;
    }
    if (command == L"--install") return install_self();
    if (command == L"--uninstall") return uninstall_self();
    if (command == L"--run") return resident(true);
    if (command == L"--status") return status_or_stop(false);
    if (command == L"--stop") return status_or_stop(true);
    const Log output = [](std::string_view message) { console(message); };
    if (command == L"--diagnose") {
        m720::diagnose(output);
        return 0;
    }
    if (command != L"--probe" && command != L"--listen") throw std::invalid_argument("Unknown option. Use --help.");
    auto mutex = open_transport_mutex();
    const MutexLease owner(mutex.get());
    if (!owner) throw std::runtime_error("M720 Mapper already owns the transport. Stop it before running this diagnostic.");
    if (command == L"--probe") m720::probe(output);
    else m720::listen(std::chrono::seconds(argc == 3 ? listen_seconds(argv[2]) : 30), output);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Use MSVC CRT's pre-parsed __argc/__wargv to avoid loading Shell32.dll (~8 MB).
    const int argc = __argc;
    wchar_t** const argv = __wargv;
    if (!argv) return 2;
    if (argc > 1) {
        // The console inherits redirections when launched through PowerShell or a script.
        AttachConsole(ATTACH_PARENT_PROCESS);
    }
    try {
        return cli(argc, argv);
    } catch (const std::exception& ex) {
        console(ex.what(), STD_ERROR_HANDLE);
    }
    return 2;
}
