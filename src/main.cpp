#include "core.hpp"

#include <bcrypt.h>
#include <sddl.h>
#include <winhttp.h>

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
#include <thread>
#include <vector>

#ifndef M720_VERSION_STR
#define M720_VERSION_STR "dev"
#endif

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

void cleanup_update_leftovers(const std::wstring& dir, bool retry_async) {
    auto try_clean_once = [&]() -> bool {
        bool any_locked = false;
        const std::array<std::wstring, 2> patterns{
            dir + L"\\M720Mapper.exe*.old",
            dir + L"\\M720Mapper.update.exe",
        };
        for (const auto& pattern : patterns) {
            WIN32_FIND_DATAW fd{};
            HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
            if (find == INVALID_HANDLE_VALUE) continue;
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
                const std::wstring full = dir + L"\\" + fd.cFileName;
                if (!DeleteFileW(full.c_str())) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
                        any_locked = true;
                    }
                }
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
        return any_locked;
    };

    if (try_clean_once() && retry_async) {
        // The short-lived --update CLI process may still be exiting; remove its renamed image once released.
        std::thread([dir]() {
            for (int i = 0; i < 20; ++i) {
                Sleep(500);
                bool any_locked = false;
                const std::wstring pattern = dir + L"\\M720Mapper.exe*.old";
                WIN32_FIND_DATAW fd{};
                HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
                if (find == INVALID_HANDLE_VALUE) break;
                do {
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
                    const std::wstring full = dir + L"\\" + fd.cFileName;
                    if (!DeleteFileW(full.c_str())) {
                        const DWORD err = GetLastError();
                        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
                            any_locked = true;
                        }
                    }
                } while (FindNextFileW(find, &fd));
                FindClose(find);
                if (!any_locked) break;
            }
        }).detach();
    }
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

    const auto dir = app_directory();
    cleanup_update_leftovers(dir, true);

    FileLogger logger(dir, L"Mapper.log", echo);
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

void register_startup(const std::wstring& dest) {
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
}

int launch_installed(const std::wstring& dest, const std::wstring& dir, std::string_view verb) {
    const std::wstring quoted = L"\"" + dest + L"\"";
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

    const ULONGLONG deadline = GetTickCount64() + 15000;
    while (GetTickCount64() < deadline) {
        if (WaitForSingleObject(proc.get(), 200) == WAIT_OBJECT_0) {
            console(std::format("{} M720 Mapper exited unexpectedly. See Mapper.log.", verb), STD_ERROR_HANDLE);
            return 2;
        }
        InstanceSecurity security;
        auto active = open_ipc_event(security, L"active", SYNCHRONIZE);
        if (active && WaitForSingleObject(active.get(), 0) == WAIT_OBJECT_0) {
            console(std::format("{} and active at {} (PID {}). Startup enabled.", verb, wide_to_utf8(dest), pi.dwProcessId));
            return 0;
        }
        auto waiting = open_ipc_event(security, L"waiting", SYNCHRONIZE);
        if (waiting && WaitForSingleObject(waiting.get(), 0) == WAIT_OBJECT_0) {
            console(std::format("{} and waiting for M720 at {} (PID {}). Startup enabled.", verb, wide_to_utf8(dest), pi.dwProcessId));
            return 0;
        }
    }
    console(std::format("{} at {} (PID {}), still initializing. Startup enabled.", verb, wide_to_utf8(dest), pi.dwProcessId));
    return 0;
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
    cleanup_update_leftovers(dir, false);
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

    register_startup(dest);
    return launch_installed(dest, dir, "Installed");
}

class DynamicLibrary {
public:
    explicit DynamicLibrary(const wchar_t* name) : module_(LoadLibraryW(name)) {
        if (!module_) throw_win32(GetLastError(), std::format("LoadLibraryW({})", wide_to_utf8(name)));
    }
    ~DynamicLibrary() { if (module_) FreeLibrary(module_); }
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;

    template <typename Fn>
    Fn load(const char* proc) const {
        const FARPROC symbol = GetProcAddress(module_, proc);
        if (!symbol) throw_win32(GetLastError(), std::format("GetProcAddress({})", proc));
        return reinterpret_cast<Fn>(symbol);
    }

private:
    HMODULE module_{};
};

std::string sha256_file_hex(const std::wstring& path) {
    UniqueHandle file(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file) throw_win32(GetLastError(), "CreateFileW(sha256)");

    const DynamicLibrary bcrypt(L"bcrypt.dll");
    const auto open_alg = bcrypt.load<decltype(&::BCryptOpenAlgorithmProvider)>("BCryptOpenAlgorithmProvider");
    const auto close_alg = bcrypt.load<decltype(&::BCryptCloseAlgorithmProvider)>("BCryptCloseAlgorithmProvider");
    const auto create_hash = bcrypt.load<decltype(&::BCryptCreateHash)>("BCryptCreateHash");
    const auto hash_data = bcrypt.load<decltype(&::BCryptHashData)>("BCryptHashData");
    const auto finish_hash = bcrypt.load<decltype(&::BCryptFinishHash)>("BCryptFinishHash");
    const auto destroy_hash = bcrypt.load<decltype(&::BCryptDestroyHash)>("BCryptDestroyHash");

    BCRYPT_ALG_HANDLE alg{};
    NTSTATUS status = open_alg(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (status < 0) throw std::runtime_error(std::format("BCryptOpenAlgorithmProvider failed (0x{:08X}).", static_cast<std::uint32_t>(status)));
    struct AlgGuard {
        BCRYPT_ALG_HANDLE h{};
        decltype(&::BCryptCloseAlgorithmProvider) fn{};
        ~AlgGuard() { if (h) fn(h, 0); }
    } alg_guard{alg, close_alg};

    BCRYPT_HASH_HANDLE hash{};
    status = create_hash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    if (status < 0) throw std::runtime_error(std::format("BCryptCreateHash failed (0x{:08X}).", static_cast<std::uint32_t>(status)));
    struct HashGuard {
        BCRYPT_HASH_HANDLE h{};
        decltype(&::BCryptDestroyHash) fn{};
        ~HashGuard() { if (h) fn(h); }
    } hash_guard{hash, destroy_hash};

    std::vector<BYTE> buffer(65536);
    for (;;) {
        DWORD read{};
        check_bool(ReadFile(file.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr), "ReadFile(sha256)");
        if (read == 0) break;
        status = hash_data(hash, buffer.data(), read, 0);
        if (status < 0) throw std::runtime_error(std::format("BCryptHashData failed (0x{:08X}).", static_cast<std::uint32_t>(status)));
    }

    std::array<BYTE, 32> digest{};
    status = finish_hash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    if (status < 0) throw std::runtime_error(std::format("BCryptFinishHash failed (0x{:08X}).", static_cast<std::uint32_t>(status)));

    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const BYTE b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

std::string parse_sha256_sums(std::string_view text, std::string_view target_filename) {
    auto ascii_lower = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    };
    auto is_hex = [](char c) -> bool {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    auto equals_ci = [&](std::string_view a, std::string_view b) -> bool {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
        }
        return true;
    };

    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(pos, end - pos);
        pos = end + 1;

        // Strip UTF-8 BOM if present on first line, plus CR and surrounding spaces.
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.remove_prefix(3);
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.size() < 66) continue;

        bool valid_hex = true;
        for (std::size_t i = 0; i < 64; ++i) {
            if (!is_hex(line[i])) {
                valid_hex = false;
                break;
            }
        }
        if (!valid_hex || (line[64] != ' ' && line[64] != '\t')) continue;

        std::string_view rest = line.substr(64);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
        if (!rest.empty() && rest.front() == '*') rest.remove_prefix(1);
        if (!equals_ci(rest, target_filename)) continue;

        std::string hash;
        hash.reserve(64);
        for (std::size_t i = 0; i < 64; ++i) hash.push_back(ascii_lower(line[i]));
        return hash;
    }
    throw std::runtime_error(std::format("SHA256SUMS.txt did not contain a valid SHA-256 entry for {}.", target_filename));
}

struct WinHttpApi {
    DynamicLibrary dll{L"winhttp.dll"};
    decltype(&::WinHttpOpen) open = dll.load<decltype(&::WinHttpOpen)>("WinHttpOpen");
    decltype(&::WinHttpSetTimeouts) set_timeouts = dll.load<decltype(&::WinHttpSetTimeouts)>("WinHttpSetTimeouts");
    decltype(&::WinHttpSetOption) set_option = dll.load<decltype(&::WinHttpSetOption)>("WinHttpSetOption");
    decltype(&::WinHttpConnect) connect = dll.load<decltype(&::WinHttpConnect)>("WinHttpConnect");
    decltype(&::WinHttpOpenRequest) open_request = dll.load<decltype(&::WinHttpOpenRequest)>("WinHttpOpenRequest");
    decltype(&::WinHttpSendRequest) send_request = dll.load<decltype(&::WinHttpSendRequest)>("WinHttpSendRequest");
    decltype(&::WinHttpReceiveResponse) receive_response = dll.load<decltype(&::WinHttpReceiveResponse)>("WinHttpReceiveResponse");
    decltype(&::WinHttpQueryHeaders) query_headers = dll.load<decltype(&::WinHttpQueryHeaders)>("WinHttpQueryHeaders");
    decltype(&::WinHttpQueryDataAvailable) query_data = dll.load<decltype(&::WinHttpQueryDataAvailable)>("WinHttpQueryDataAvailable");
    decltype(&::WinHttpReadData) read_data = dll.load<decltype(&::WinHttpReadData)>("WinHttpReadData");
    decltype(&::WinHttpCloseHandle) close_handle = dll.load<decltype(&::WinHttpCloseHandle)>("WinHttpCloseHandle");
};

class WinHttpHandle {
public:
    WinHttpHandle(const WinHttpApi& api, HINTERNET handle) : api_(&api), handle_(handle) {}
    ~WinHttpHandle() { if (handle_) api_->close_handle(handle_); }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    HINTERNET get() const noexcept { return handle_; }
    explicit operator bool() const noexcept { return handle_ != nullptr; }
private:
    const WinHttpApi* api_;
    HINTERNET handle_{};
};

void https_get_stream(
    const WinHttpApi& http,
    HINTERNET session,
    const wchar_t* host,
    const wchar_t* path,
    std::size_t max_bytes,
    const std::function<void(const BYTE*, DWORD)>& on_chunk) {
    WinHttpHandle connection(http, http.connect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) throw_win32(GetLastError(), "WinHttpConnect");

    WinHttpHandle request(http, http.open_request(
        connection.get(), L"GET", path, nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request) throw_win32(GetLastError(), "WinHttpOpenRequest");

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    http.set_option(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    check_bool(http.send_request(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0),
        "WinHttpSendRequest");
    check_bool(http.receive_response(request.get(), nullptr), "WinHttpReceiveResponse");

    DWORD status_code{};
    DWORD status_size = sizeof(status_code);
    check_bool(http.query_headers(
        request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX),
        "WinHttpQueryHeaders");
    if (status_code != 200) {
        throw std::runtime_error(std::format("HTTP {} while fetching https://{}{}.",
            status_code, wide_to_utf8(host), wide_to_utf8(path)));
    }

    std::size_t total{};
    std::vector<BYTE> buffer(65536);
    for (;;) {
        DWORD available{};
        check_bool(http.query_data(request.get(), &available), "WinHttpQueryDataAvailable");
        if (available == 0) break;
        const DWORD to_read = available < buffer.size() ? available : static_cast<DWORD>(buffer.size());
        DWORD read{};
        check_bool(http.read_data(request.get(), buffer.data(), to_read, &read), "WinHttpReadData");
        if (read == 0) break;
        total += read;
        if (total > max_bytes) {
            throw std::runtime_error(std::format("Response exceeded size limit ({} bytes).", max_bytes));
        }
        on_chunk(buffer.data(), read);
    }
}

int update_self(bool force) {
    constexpr wchar_t github_host[] = L"github.com";
    constexpr wchar_t sums_path[] = L"/dfazevedo/m720-mapper/releases/latest/download/SHA256SUMS.txt";
    constexpr wchar_t exe_path[] = L"/dfazevedo/m720-mapper/releases/latest/download/M720Mapper.exe";

    const auto dir = app_directory();
    const auto dest = dir + L"\\M720Mapper.exe";

    console("Checking latest GitHub Release for M720 Mapper...");
    WinHttpApi http;
    const std::wstring agent = L"M720Mapper/" + utf8_to_wide(M720_VERSION_STR);
    HINTERNET raw_session = http.open(
        agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!raw_session) {
        raw_session = http.open(
            agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    WinHttpHandle session(http, raw_session);
    if (!session) throw_win32(GetLastError(), "WinHttpOpen");
    http.set_timeouts(session.get(), 10000, 10000, 15000, 30000);

#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!http.set_option(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        http.set_option(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
#else
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    http.set_option(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
#endif

    std::string sums_text;
    https_get_stream(http, session.get(), github_host, sums_path, 65536,
        [&](const BYTE* data, DWORD len) {
            sums_text.append(reinterpret_cast<const char*>(data), len);
        });
    const std::string expected_hash = parse_sha256_sums(sums_text, "M720Mapper.exe");

    if (!force && GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const std::string installed_hash = sha256_file_hex(dest);
        if (installed_hash == expected_hash) {
            console(std::format("M720 Mapper is already up to date (SHA-256 {}...).", expected_hash.substr(0, 12)));
            return 0;
        }
    }

    CreateDirectoryW(dir.c_str(), nullptr);
    cleanup_update_leftovers(dir, false);
    const std::wstring temp_exe = dir + L"\\M720Mapper.update.exe";
    struct TempFileGuard {
        std::wstring path;
        bool active{true};
        ~TempFileGuard() { if (active) DeleteFileW(path.c_str()); }
    } temp_guard{temp_exe};

    console("Downloading latest M720Mapper.exe...");
    {
        UniqueHandle out(CreateFileW(
            temp_exe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!out) throw_win32(GetLastError(), "CreateFileW(M720Mapper.update.exe)");
        https_get_stream(http, session.get(), github_host, exe_path, 16 * 1024 * 1024,
            [&](const BYTE* data, DWORD len) {
                DWORD written{};
                check_bool(WriteFile(out.get(), data, len, &written, nullptr), "WriteFile(M720Mapper.update.exe)");
                if (written != len) throw std::runtime_error("Short write while saving downloaded update.");
            });
    }

    const std::string actual_hash = sha256_file_hex(temp_exe);
    if (actual_hash != expected_hash) {
        throw std::runtime_error(std::format(
            "SHA-256 verification failed (expected {}, got {}). Update aborted.",
            expected_hash, actual_hash));
    }
    console(std::format("Verified SHA-256 ({}...). Replacing installed binary...", actual_hash.substr(0, 12)));

    // Stop any running resident instance gracefully before swapping binaries.
    const int stop_rc = status_or_stop(true);
    if (stop_rc != 0) {
        console("Could not stop existing M720 Mapper instance. Update aborted.", STD_ERROR_HANDLE);
        return 2;
    }
    Sleep(250);

    std::wstring backup_exe = dir + L"\\M720Mapper.exe.old";
    if (GetFileAttributesW(backup_exe.c_str()) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(backup_exe.c_str())) {
        backup_exe = dir + L"\\M720Mapper.exe." + std::to_wstring(GetCurrentProcessId()) + L".old";
    }

    // Renaming a running .exe succeeds on NTFS even when --update is invoked from dest itself.
    bool had_previous = false;
    if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
        BOOL moved_old = FALSE;
        for (int attempt = 0; attempt < 20; ++attempt) {
            moved_old = MoveFileExW(dest.c_str(), backup_exe.c_str(), MOVEFILE_REPLACE_EXISTING);
            if (moved_old) break;
            if (GetLastError() == ERROR_FILE_NOT_FOUND) break;
            Sleep(150);
        }
        if (moved_old) {
            had_previous = true;
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
            throw_win32(GetLastError(), "MoveFileExW(backup old M720Mapper.exe)");
        }
    }

    if (!MoveFileExW(temp_exe.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD move_err = GetLastError();
        if (had_previous) {
            MoveFileExW(backup_exe.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        throw_win32(move_err, "MoveFileExW(install new M720Mapper.exe)");
    }
    temp_guard.active = false;

    if (had_previous) {
        // Succeeds immediately if --update was run from outside %LOCALAPPDATA%\M720Mapper;
        // otherwise the newly launched resident process deletes backup_exe as soon as we exit.
        DeleteFileW(backup_exe.c_str());
    }

    register_startup(dest);
    return launch_installed(dest, dir, "Updated");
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
    const int max_args = (command == L"--listen" || command == L"--update") ? 3 : 2;
    if (argc > max_args) throw std::invalid_argument("Unexpected arguments. Use --help.");

    if (command == L"--help") {
        console("M720Mapper.exe            Run hidden. Use --stop to stop.");
        console("M720Mapper.exe --install  Install to %LOCALAPPDATA%\\M720Mapper, enable startup, and start.");
        console("M720Mapper.exe --update [--force]  Download latest GitHub Release, verify SHA-256, replace, and restart.");
        console("M720Mapper.exe --uninstall Stop, disable startup, and remove installed executable.");
        console("M720Mapper.exe --version  Print version.");
        console("M720Mapper.exe --run      Run now and print log messages.");
        console("M720Mapper.exe --status   Show status for this user and session.");
        console("M720Mapper.exe --stop     Restore reporting and stop gracefully.");
        console("M720Mapper.exe --diagnose Enumerate and check the HID++ (0xFF43) interface.");
        console("M720Mapper.exe --probe    Query HID++ and button reporting.");
        console("M720Mapper.exe --listen [seconds]  Listen for already-diverted buttons (1-120, default 30).");
        return 0;
    }
    if (command == L"--version") {
        console(std::format("M720Mapper {}", M720_VERSION_STR));
        return 0;
    }
    if (command == L"--install") return install_self();
    if (command == L"--update") {
        bool force = false;
        if (argc == 3) {
            if (std::wstring_view(argv[2]) != L"--force") {
                throw std::invalid_argument("Unknown --update option. Use --update or --update --force.");
            }
            force = true;
        }
        return update_self(force);
    }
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
