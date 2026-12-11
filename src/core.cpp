#include "core.hpp"
#include "protocol.hpp"

#include <bluetoothleapis.h>
#include <cfgmgr32.h>
#include <devfiltertypes.h>
#include <devquery.h>
#include <powrprof.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace m720 {
namespace {

using namespace hidpp;

constexpr DWORD reply_ms_fast = 1000;
constexpr DWORD reply_ms_cold = 2500;
constexpr DWORD waking_verify_ms = 5000;
constexpr DWORD resume_settle_ms = 400;
constexpr auto more_data = HRESULT_FROM_WIN32(ERROR_MORE_DATA);

constexpr GUID ble_device_guid{0x781aee18, 0x7733, 0x4ce4, {0xad, 0xd0, 0x91, 0xf4, 0x1c, 0x67, 0xb5, 0x92}};
constexpr GUID gatt_service_guid{0x6e3bb679, 0x4372, 0x40c8, {0x9e, 0xaa, 0x45, 0x09, 0xdf, 0x26, 0x0c, 0xd8}};
constexpr GUID logitech_service_guid{0x00010000, 0, 0x1000, {0x80, 0, 0x01, 0x1f, 0x20, 0, 0x04, 0x6d}};
constexpr GUID logitech_value_guid{0x00010001, 0, 0x1000, {0x80, 0, 0x01, 0x1f, 0x20, 0, 0x04, 0x6d}};
constexpr GUID ble_protocol_guid{0xbb7bb05e, 0x5972, 0x42b5, {0x94, 0xfc, 0x76, 0xea, 0xa7, 0x08, 0x4d, 0x49}};

constexpr DEVPROPKEY prop_name{{0xb725f130, 0x47ef, 0x101a, {0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac}}, 10};
constexpr DEVPROPKEY prop_aep_protocol_id{{0x3b2ce006, 0x5e61, 0x4fde, {0xba, 0xb8, 0x9b, 0x8a, 0xac, 0x9b, 0x26, 0xdf}}, 5};
constexpr DEVPROPKEY prop_aep_is_connected{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 7};
constexpr DEVPROPKEY prop_aep_device_address{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 12};
constexpr DEVPROPKEY prop_aep_is_paired{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 16};
constexpr DEVPROPKEY prop_aep_ble_issue_inquiry{{0x9744311e, 0x7951, 0x4b2e, {0xb6, 0xf0, 0xec, 0xb2, 0x93, 0xca, 0xc1, 0x19}}, 1};

constexpr wchar_t logitech_service_prefix[] = L"{00010000-0000-1000-8000-011f2000046d}";

struct TransportError : std::runtime_error { using runtime_error::runtime_error; };
struct RestoreError : std::runtime_error { using runtime_error::runtime_error; };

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
    explicit operator bool() const noexcept { return handle_ != nullptr; }

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_) CloseHandle(handle_);
        handle_ = (handle == INVALID_HANDLE_VALUE) ? nullptr : handle;
    }

private:
    HANDLE handle_{};
};

[[noreturn]] void throw_win32(DWORD error, std::string_view operation) {
    throw std::runtime_error(std::format("{} failed (Win32 error {}).", operation, error));
}

void check_gatt(HRESULT result, std::string_view operation) {
    if (result != S_OK) {
        throw TransportError(std::format("{} failed (0x{:08X}).", operation, static_cast<unsigned>(result)));
    }
}

UniqueHandle create_event(bool manual_reset) {
    UniqueHandle value(CreateEventW(nullptr, manual_reset ? TRUE : FALSE, FALSE, nullptr));
    if (!value) throw_win32(GetLastError(), "CreateEventW");
    return value;
}

bool signaled(HANDLE value) {
    const auto status = WaitForSingleObject(value, 0);
    if (status == WAIT_FAILED) throw_win32(GetLastError(), "WaitForSingleObject");
    return status == WAIT_OBJECT_0;
}

DWORD wait_any(std::span<const HANDLE> handles, DWORD ms = INFINITE) {
    const auto status = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, ms);
    if (status == WAIT_FAILED) throw_win32(GetLastError(), "WaitForMultipleObjects");
    return status;
}

std::wstring to_lower_ascii(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        out.push_back(c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c);
    }
    return out;
}

std::wstring lower_address(std::wstring_view address) {
    std::wstring normalized;
    normalized.reserve(12);
    for (wchar_t c : address) {
        if (c == L':' || c == L'-') continue;
        if (c >= L'A' && c <= L'F') c += L'a' - L'A';
        if ((c < L'0' || c > L'9') && (c < L'a' || c > L'f')) return {};
        normalized.push_back(c);
    }
    return normalized.size() == 12 ? normalized : std::wstring{};
}

std::wstring path_address(std::wstring_view path) {
    const auto product = path.find(L"dev_vid&02046d_pid&b015");
    if (product == path.npos) return {};
    const auto end = path.find(L'#', product);
    if (end == path.npos || end < 13 || path[end - 13] != L'_') return {};
    return lower_address(path.substr(end - 12, 12));
}

// Extracts 12-hex BLE address from HID Raw Input device names such as:
// \\?\hid#{00001812-...}_dev_vid&02046d_pid&b015_rev&0013_dd8b65788581&col02#...
std::wstring hid_path_address(std::wstring_view path) {
    const auto product = path.find(L"dev_vid&02046d_pid&b015");
    if (product == path.npos) return {};
    const auto col = path.find(L"&col", product);
    const auto hash = path.find(L'#', product);
    const auto end = (col != path.npos && (hash == path.npos || col < hash)) ? col : hash;
    if (end == path.npos || end < 13 || path[end - 13] != L'_') return {};
    return lower_address(path.substr(end - 12, 12));
}

std::vector<std::max_align_t> aligned_storage(std::size_t bytes) {
    return std::vector<std::max_align_t>((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
}

struct Link {
    Link(std::wstring device_address, bool confirmed_by_aep)
        : address(std::move(device_address)),
          woke_by_raw(!confirmed_by_aep),
          aep_confirmed(confirmed_by_aep) {}

    bool lost() const { return signaled(lost_event.get()); }

    std::wstring address;
    bool woke_by_raw{false};
    std::atomic<bool> aep_confirmed{false};
    UniqueHandle lost_event{create_event(true)};
};

struct MonitorState {
    UniqueHandle changed{create_event(false)};
    UniqueHandle resume_event{create_event(true)};
    std::mutex mutex;
    struct Endpoint {
        std::wstring address;
        bool model_hint{};
    };
    std::unordered_map<std::wstring, Endpoint> endpoints;
    std::unordered_set<std::wstring> online;
    std::unordered_set<std::wstring> waking;
    std::weak_ptr<Link> active;
    bool stopped{};
    bool enumerated{};

    void update_locked(const std::wstring& address, bool connected) {
        if (connected) {
            waking.erase(address);
            if (auto link = active.lock(); link && link->address == address) {
                link->aep_confirmed.store(true, std::memory_order_release);
            }
            if (!online.insert(address).second) return;
        } else {
            waking.erase(address);
            if (online.erase(address) == 0) return;
            if (auto link = active.lock(); link && link->address == address) {
                SetEvent(link->lost_event.get());
            }
        }
        SetEvent(changed.get());
    }

    void note_raw_activity(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        if (stopped || address.empty()) return;
        if (!online.contains(address)) waking.insert(address);
        SetEvent(changed.get());
    }

    void note_interface_arrival(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        if (stopped || address.empty()) return;
        if (!online.contains(address)) waking.insert(address);
        SetEvent(changed.get());
    }

    void note_interface_removal(const std::wstring& address, bool is_logitech_service) {
        std::scoped_lock lock(mutex);
        if (stopped || address.empty()) return;
        if (is_logitech_service) {
            waking.erase(address);
            if (auto link = active.lock(); link && link->address == address) {
                SetEvent(link->lost_event.get());
            }
        }
        SetEvent(changed.get());
    }

    void note_power_resume() {
        std::scoped_lock lock(mutex);
        if (stopped) return;
        SetEvent(resume_event.get());
        SetEvent(changed.get());
    }

    void clear_waking(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        waking.erase(address);
    }

    void mark_enumerated() {
        std::scoped_lock lock(mutex);
        enumerated = true;
        SetEvent(changed.get());
    }

    void stop() {
        std::scoped_lock lock(mutex);
        stopped = true;
        if (auto link = active.lock()) SetEvent(link->lost_event.get());
        SetEvent(changed.get());
    }

    std::shared_ptr<Link> acquire(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        const bool is_online = online.contains(address);
        const bool is_waking = waking.contains(address);
        if (stopped || (!is_online && !is_waking)) return {};
        auto link = std::make_shared<Link>(address, is_online);
        active = link;
        return link;
    }

    bool is_address_online(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        return online.contains(address);
    }

    bool model_online() {
        std::scoped_lock lock(mutex);
        if (!waking.empty()) return true;
        return std::any_of(endpoints.begin(), endpoints.end(), [this](const auto& item) {
            return item.second.model_hint && online.contains(item.second.address);
        });
    }

    bool initial_enumeration_done() {
        std::scoped_lock lock(mutex);
        return enumerated;
    }

    bool is_stopped() {
        std::scoped_lock lock(mutex);
        return stopped;
    }
};

// Dynamic binding for DevCreateObjectQuery/DevCloseObjectQuery exported by cfgmgr32.dll
// so we never pull in WinRT/COM/OneCore umbrella libs.
struct DevQueryApi {
    using CreateFn = HRESULT(WINAPI*)(
        DEV_OBJECT_TYPE, ULONG, ULONG, const DEVPROPCOMPKEY*, ULONG, const DEVPROP_FILTER_EXPRESSION*,
        PDEV_QUERY_RESULT_CALLBACK, PVOID, PHDEVQUERY);
    using CloseFn = VOID(WINAPI*)(HDEVQUERY);

    CreateFn create{};
    CloseFn close{};

    DevQueryApi() {
        HMODULE mod = GetModuleHandleW(L"cfgmgr32.dll");
        if (!mod) mod = LoadLibraryW(L"cfgmgr32.dll");
        if (!mod) throw_win32(GetLastError(), "LoadLibraryW(cfgmgr32.dll)");
        create = reinterpret_cast<CreateFn>(GetProcAddress(mod, "DevCreateObjectQuery"));
        close = reinterpret_cast<CloseFn>(GetProcAddress(mod, "DevCloseObjectQuery"));
        if (!create || !close) throw std::runtime_error("DevCreateObjectQuery is unavailable in cfgmgr32.dll.");
    }
};

const DEVPROPERTY* find_property(const DEV_OBJECT& object, const DEVPROPKEY& key) {
    for (ULONG i = 0; i < object.cPropertyCount; ++i) {
        const auto& prop = object.pProperties[i];
        if (prop.CompKey.Key.pid == key.pid && IsEqualGUID(prop.CompKey.Key.fmtid, key.fmtid)) {
            return &prop;
        }
    }
    return nullptr;
}

std::wstring read_string_prop(const DEV_OBJECT& object, const DEVPROPKEY& key) {
    const auto* prop = find_property(object, key);
    if (!prop || prop->Type != DEVPROP_TYPE_STRING || !prop->Buffer || prop->BufferSize < sizeof(wchar_t)) return {};
    const auto* text = static_cast<const wchar_t*>(prop->Buffer);
    std::size_t chars = prop->BufferSize / sizeof(wchar_t);
    while (chars > 0 && text[chars - 1] == L'\0') --chars;
    return std::wstring(text, chars);
}

std::optional<bool> read_bool_prop(const DEV_OBJECT& object, const DEVPROPKEY& key) {
    const auto* prop = find_property(object, key);
    if (!prop || prop->Type != DEVPROP_TYPE_BOOLEAN || !prop->Buffer || prop->BufferSize < sizeof(DEVPROP_BOOLEAN)) {
        return std::nullopt;
    }
    return *static_cast<const DEVPROP_BOOLEAN*>(prop->Buffer) != DEVPROP_FALSE;
}

VOID WINAPI dev_query_callback(HDEVQUERY, PVOID context, const DEV_QUERY_RESULT_ACTION_DATA* action) noexcept {
    try {
        if (!context || !action) return;
        auto* state = static_cast<MonitorState*>(context);
        switch (action->Action) {
        case DevQueryResultStateChange:
            if (action->Data.State == DevQueryStateEnumCompleted) {
                state->mark_enumerated();
            } else if (action->Data.State == DevQueryStateAborted) {
                state->stop();
            }
            break;

        case DevQueryResultAdd:
        case DevQueryResultUpdate: {
            const auto& obj = action->Data.DeviceObject;
            if (!obj.pszObjectId) return;
            const std::wstring id(obj.pszObjectId);
            const auto connected = read_bool_prop(obj, prop_aep_is_connected);
            const auto address = lower_address(read_string_prop(obj, prop_aep_device_address));
            const auto name = read_string_prop(obj, prop_name);
            const bool model_hint = name.find(L"M720") != std::wstring::npos;

            std::scoped_lock lock(state->mutex);
            if (state->stopped) return;
            std::wstring resolved = address;
            if (!resolved.empty()) {
                state->endpoints.insert_or_assign(id, MonitorState::Endpoint{resolved, model_hint});
            } else if (const auto it = state->endpoints.find(id); it != state->endpoints.end()) {
                resolved = it->second.address;
            }
            if (!resolved.empty() && connected.has_value()) {
                state->update_locked(resolved, *connected);
            }
            break;
        }

        case DevQueryResultRemove: {
            const auto& obj = action->Data.DeviceObject;
            if (!obj.pszObjectId) return;
            std::scoped_lock lock(state->mutex);
            if (state->stopped) return;
            const auto it = state->endpoints.find(obj.pszObjectId);
            if (it != state->endpoints.end()) {
                const auto addr = it->second.address;
                state->update_locked(addr, false);
                state->endpoints.erase(it);
            }
            break;
        }
        default:
            break;
        }
    } catch (...) {
        // Never cross C callback boundary with an exception.
    }
}

DWORD CALLBACK cm_notify_callback(
    HCMNOTIFICATION, PVOID context, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA event_data, DWORD) noexcept {
    try {
        if (!context || !event_data || event_data->FilterType != CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE) {
            return ERROR_SUCCESS;
        }
        auto* state = static_cast<MonitorState*>(context);
        const auto path = to_lower_ascii(event_data->u.DeviceInterface.SymbolicLink);
        const auto address = path_address(path);
        if (address.empty()) return ERROR_SUCCESS;

        if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL) {
            state->note_interface_arrival(address);
        } else if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
            const bool is_logi = path.find(logitech_service_prefix) != std::wstring::npos;
            state->note_interface_removal(address, is_logi);
        }
    } catch (...) {
    }
    return ERROR_SUCCESS;
}

ULONG CALLBACK power_notify_callback(PVOID context, ULONG type, PVOID) noexcept {
    try {
        if (!context) return ERROR_SUCCESS;
        if (type == PBT_APMRESUMEAUTOMATIC || type == PBT_APMRESUMESUSPEND) {
            static_cast<MonitorState*>(context)->note_power_resume();
        }
    } catch (...) {
    }
    return ERROR_SUCCESS;
}

// Hidden message-only window that:
// 1. Watches Raw Input mouse packets ONLY while the M720 is disconnected/unarmed,
//    waking the mapper on the very first millisecond of BLE HID traffic.
// 2. Immediately unregisters Raw Input once armed (0% CPU, 0 wakeups).
// 3. Signals the stop event on WM_ENDSESSION during Windows shutdown/logoff.
class RawInputWake {
public:
    RawInputWake(std::shared_ptr<MonitorState> state, HANDLE stop_event)
        : state_(std::move(state)), stop_event_(stop_event), ready_(create_event(true)) {
        thread_ = std::thread([this] { run(); });
        WaitForSingleObject(ready_.get(), 5000);
    }

    ~RawInputWake() {
        if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        if (thread_.joinable()) thread_.join();
    }

    void set_watching(bool watch) noexcept {
        if (hwnd_) PostMessageW(hwnd_, kMsgSetWatch, watch ? 1 : 0, 0);
    }

private:
    static constexpr UINT kMsgSetWatch = WM_APP + 1;

    struct M720Handle {
        HANDLE handle{};
        std::wstring address;
    };

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<RawInputWake*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        return self->handle_message(hwnd, msg, wp, lp);
    }

    void refresh_devices() {
        devices_.clear();
        UINT count{};
        if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count) return;
        std::vector<RAWINPUTDEVICELIST> list(count);
        if (GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) return;
        for (UINT i = 0; i < count; ++i) {
            if (list[i].dwType != RIM_TYPEMOUSE) continue;
            inspect_and_add(list[i].hDevice);
        }
    }

    void inspect_and_add(HANDLE device) {
        if (!device) return;
        UINT chars{};
        if (GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, nullptr, &chars) != 0 || chars < 2) return;
        std::wstring name(chars, L'\0');
        if (GetRawInputDeviceInfoW(device, RIDI_DEVICENAME, name.data(), &chars) == static_cast<UINT>(-1)) return;
        const auto lowered = to_lower_ascii(name);
        const auto addr = hid_path_address(lowered);
        if (addr.empty()) return;
        for (const auto& existing : devices_) {
            if (existing.handle == device) return;
        }
        devices_.push_back(M720Handle{device, addr});
    }

    void apply_registration(HWND hwnd, bool watch) {
        if (watch == watching_) return;
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01; // Generic Desktop
        rid.usUsage = 0x02;     // Mouse
        if (watch) {
            refresh_devices();
            rid.dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
            rid.hwndTarget = hwnd;
        } else {
            rid.dwFlags = RIDEV_REMOVE;
            rid.hwndTarget = nullptr;
        }
        if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            watching_ = watch;
        }
    }

    LRESULT handle_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case kMsgSetWatch:
            apply_registration(hwnd, wp != 0);
            return 0;

        case WM_INPUT_DEVICE_CHANGE:
            if (watching_) {
                if (wp == GIDC_ARRIVAL) {
                    inspect_and_add(reinterpret_cast<HANDLE>(lp));
                } else if (wp == GIDC_REMOVAL) {
                    const auto h = reinterpret_cast<HANDLE>(lp);
                    std::erase_if(devices_, [h](const M720Handle& item) { return item.handle == h; });
                }
            }
            return 0;

        case WM_INPUT:
            if (watching_ && !devices_.empty()) {
                RAWINPUTHEADER header{};
                UINT size = sizeof(header);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_HEADER, &header, &size, sizeof(header)) ==
                    sizeof(header)) {
                    for (const auto& item : devices_) {
                        if (item.handle == header.hDevice) {
                            const auto addr = item.address;
                            apply_registration(hwnd, false);
                            state_->note_raw_activity(addr);
                            break;
                        }
                    }
                }
            }
            return 0;

        case WM_WTSSESSION_CHANGE:
            if (wp == WTS_SESSION_UNLOCK) {
                state_->note_power_resume();
            }
            return 0;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wp && stop_event_) SetEvent(stop_event_);
            return 0;

        case WM_CLOSE:
            apply_registration(hwnd, false);
            WTSUnRegisterSessionNotification(hwnd);
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            hwnd_ = nullptr;
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    void run() {
        const auto instance = GetModuleHandleW(nullptr);
        constexpr wchar_t class_name[] = L"M720MapperWakeWindow";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = instance;
        wc.lpszClassName = class_name;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(0, class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
        if (hwnd_) WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION);
        SetEvent(ready_.get());
        if (!hwnd_) return;

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            DispatchMessageW(&msg);
        }
    }

    std::shared_ptr<MonitorState> state_;
    HANDLE stop_event_{};
    UniqueHandle ready_;
    HWND hwnd_{};
    bool watching_{};
    std::vector<M720Handle> devices_;
    std::thread thread_;
};

class Monitor {
public:
    explicit Monitor(HANDLE stop_event) : raw_wake_(state_, stop_event) {
        const std::array<DEVPROPCOMPKEY, 3> requested{{
            {prop_name, DEVPROP_STORE_SYSTEM, nullptr},
            {prop_aep_device_address, DEVPROP_STORE_SYSTEM, nullptr},
            {prop_aep_is_connected, DEVPROP_STORE_SYSTEM, nullptr},
        }};

        GUID proto = ble_protocol_guid;
        DEVPROP_BOOLEAN dev_true = DEVPROP_TRUE;
        DEVPROP_BOOLEAN dev_false = DEVPROP_FALSE;

        std::array<DEVPROP_FILTER_EXPRESSION, 7> filters{};
        filters[0].Operator = DEVPROP_OPERATOR_AND_OPEN;

        filters[1].Operator = DEVPROP_OPERATOR_EQUALS;
        filters[1].Property.CompKey = {prop_aep_protocol_id, DEVPROP_STORE_SYSTEM, nullptr};
        filters[1].Property.Type = DEVPROP_TYPE_GUID;
        filters[1].Property.BufferSize = sizeof(proto);
        filters[1].Property.Buffer = &proto;

        filters[2].Operator = DEVPROP_OPERATOR_OR_OPEN;

        filters[3].Operator = DEVPROP_OPERATOR_EQUALS;
        filters[3].Property.CompKey = {prop_aep_is_paired, DEVPROP_STORE_SYSTEM, nullptr};
        filters[3].Property.Type = DEVPROP_TYPE_BOOLEAN;
        filters[3].Property.BufferSize = sizeof(dev_true);
        filters[3].Property.Buffer = &dev_true;

        filters[4].Operator = DEVPROP_OPERATOR_EQUALS;
        filters[4].Property.CompKey = {prop_aep_ble_issue_inquiry, DEVPROP_STORE_SYSTEM, nullptr};
        filters[4].Property.Type = DEVPROP_TYPE_BOOLEAN;
        filters[4].Property.BufferSize = sizeof(dev_false);
        filters[4].Property.Buffer = &dev_false;

        filters[5].Operator = DEVPROP_OPERATOR_OR_CLOSE;
        filters[6].Operator = DEVPROP_OPERATOR_AND_CLOSE;

        const auto hr = api_.create(
            DevObjectTypeAEP,
            DevQueryFlagUpdateResults,
            static_cast<ULONG>(requested.size()),
            requested.data(),
            static_cast<ULONG>(filters.size()),
            filters.data(),
            dev_query_callback,
            state_.get(),
            &query_);
        if (FAILED(hr)) {
            throw std::runtime_error(std::format("DevCreateObjectQuery failed (0x{:08X}).", static_cast<unsigned>(hr)));
        }

        CM_NOTIFY_FILTER cm_filter{};
        cm_filter.cbSize = sizeof(cm_filter);
        cm_filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        cm_filter.u.DeviceInterface.ClassGuid = gatt_service_guid;
        CM_Register_Notification(&cm_filter, state_.get(), cm_notify_callback, &cm_notify_);

        power_params_.Callback = power_notify_callback;
        power_params_.Context = state_.get();
        PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &power_params_, &power_notify_);
    }

    ~Monitor() {
        raw_wake_.set_watching(false);
        if (power_notify_) PowerUnregisterSuspendResumeNotification(power_notify_);
        if (cm_notify_) CM_Unregister_Notification(cm_notify_);
        if (query_) api_.close(query_);
    }

    MonitorState& state() const { return *state_; }
    void set_raw_wake(bool watch) noexcept { raw_wake_.set_watching(watch); }

private:
    DevQueryApi api_;
    std::shared_ptr<MonitorState> state_ = std::make_shared<MonitorState>();
    RawInputWake raw_wake_;
    HDEVQUERY query_{};
    HCMNOTIFICATION cm_notify_{};
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS power_params_{};
    HPOWERNOTIFY power_notify_{};
};

std::vector<std::wstring> enumerate_interface_paths(const GUID& interface_guid) {
    ULONG length{};
    auto cr = CM_Get_Device_Interface_List_SizeW(
        &length, const_cast<GUID*>(&interface_guid), nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || length <= 1) return {};

    std::vector<wchar_t> buffer(length);
    cr = CM_Get_Device_Interface_ListW(
        const_cast<GUID*>(&interface_guid), nullptr, buffer.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) return {};

    std::vector<std::wstring> results;
    for (const wchar_t* p = buffer.data(); *p != L'\0'; p += std::wcslen(p) + 1) {
        auto lowered = to_lower_ascii(p);
        if (lowered.find(L"bthledevice#") != std::wstring::npos && !path_address(lowered).empty()) {
            results.push_back(std::move(lowered));
        }
    }
    return results;
}

std::vector<std::wstring> candidate_paths() {
    std::vector<std::wstring> prioritized;
    std::vector<std::wstring> fallback;
    for (const auto& type : {gatt_service_guid, ble_device_guid}) {
        for (auto& path : enumerate_interface_paths(type)) {
            if (path.find(logitech_service_prefix) != std::wstring::npos) {
                prioritized.push_back(std::move(path));
            } else {
                fallback.push_back(std::move(path));
            }
        }
    }
    prioritized.insert(prioritized.end(),
        std::make_move_iterator(fallback.begin()), std::make_move_iterator(fallback.end()));
    return prioritized;
}

UniqueHandle open_device(const std::wstring& path) {
    return UniqueHandle(CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
}

bool uuid_is(const BTH_LE_UUID& uuid, const GUID& match) {
    return !uuid.IsShortUuid && IsEqualGUID(uuid.Value.LongUuid, match);
}

std::vector<BTH_LE_GATT_SERVICE> query_services(HANDLE device) {
    USHORT count{};
    if (BluetoothGATTGetServices(device, 0, nullptr, &count, 0) != more_data || !count) return {};
    std::vector<BTH_LE_GATT_SERVICE> items(count);
    if (BluetoothGATTGetServices(device, count, items.data(), &count, 0) != S_OK) return {};
    items.resize(count);
    return items;
}

std::vector<BTH_LE_GATT_CHARACTERISTIC> query_characteristics(HANDLE device, BTH_LE_GATT_SERVICE& service) {
    USHORT count{};
    if (BluetoothGATTGetCharacteristics(device, &service, 0, nullptr, &count, 0) != more_data || !count) return {};
    std::vector<BTH_LE_GATT_CHARACTERISTIC> items(count);
    if (BluetoothGATTGetCharacteristics(device, &service, count, items.data(), &count, 0) != S_OK) return {};
    items.resize(count);
    return items;
}

std::optional<BTH_LE_GATT_CHARACTERISTIC> find_characteristic(HANDLE device) {
    for (auto& service : query_services(device)) {
        if (!uuid_is(service.ServiceUuid, logitech_service_guid)) continue;
        for (const auto& value : query_characteristics(device, service)) {
            if (uuid_is(value.CharacteristicUuid, logitech_value_guid) && value.IsWritable && value.IsNotifiable) {
                return value;
            }
        }
    }
    return std::nullopt;
}

INPUT make_key_input(WORD vk, DWORD flags = 0) {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = flags;
    return input;
}

void send_shortcut(Cid cid, const Log& log) {
    std::array<INPUT, 4> inputs{};
    UINT count{};
    if (cid == thumb) {
        count = 2;
        inputs[0] = make_key_input(VK_SNAPSHOT, KEYEVENTF_EXTENDEDKEY);
        inputs[1] = make_key_input(VK_SNAPSHOT, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP);
    } else {
        count = 4;
        const WORD letter = cid == forward ? 'C' : 'V';
        inputs = {
            make_key_input(VK_CONTROL),
            make_key_input(letter),
            make_key_input(letter, KEYEVENTF_KEYUP),
            make_key_input(VK_CONTROL, KEYEVENTF_KEYUP),
        };
    }
    const auto sent = SendInput(count, inputs.data(), sizeof(INPUT));
    if (sent != count && log) {
        log(std::format("SendInput delivered {} of {} events (error {}).", sent, count, GetLastError()));
    }
}

struct Notifications {
    UniqueHandle reply_event{create_event(false)};
    std::shared_ptr<Link> link;
    std::mutex mutex;
    Byte feature{}, address{};
    std::optional<Packet> reply;
    std::optional<Buttons> buttons;
    Log log;
    std::function<void(const Packet&)> raw_listener;
};

// Native GATT callbacks receive a numeric token, never a raw owning pointer.
std::mutex callback_mutex;
std::unordered_map<std::uintptr_t, std::weak_ptr<Notifications>> callbacks;
std::atomic<std::uintptr_t> next_callback{1};

void CALLBACK gatt_notification_callback(BTH_LE_GATT_EVENT_TYPE type, PVOID data, PVOID context) noexcept {
    try {
        if (type != CharacteristicValueChangedEvent || !data) return;
        const auto& changed = *static_cast<BLUETOOTH_GATT_VALUE_CHANGED_EVENT*>(data);
        if (!changed.CharacteristicValue || changed.CharacteristicValue->DataSize != Packet{}.size()) return;

        std::shared_ptr<Notifications> state;
        {
            std::scoped_lock lock(callback_mutex);
            const auto entry = callbacks.find(reinterpret_cast<std::uintptr_t>(context));
            if (entry != callbacks.end()) state = entry->second.lock();
        }
        if (!state) return;

        Packet packet{};
        std::memcpy(packet.data(), changed.CharacteristicValue->Data, packet.size());

        std::array<Cid, targets.size()> presses{};
        bool has_presses = false;
        Log log_copy;
        std::function<void(const Packet&)> raw_listener_copy;
        {
            std::scoped_lock lock(state->mutex);
            if (state->link && state->link->lost()) return;
            if (state->address && !state->reply && classify(packet, state->feature, state->address) != Reply::unrelated) {
                state->reply = packet;
                SetEvent(state->reply_event.get());
                return;
            }
            if ((packet[1] & 0x0F) == 0) {
                if (state->buttons) {
                    presses = state->buttons->update(packet);
                    has_presses = true;
                    log_copy = state->log;
                } else if (state->raw_listener) {
                    raw_listener_copy = state->raw_listener;
                }
            }
        }

        // Dispatch SendInput / listener outside state->mutex to keep callback latency minimal.
        if (has_presses) {
            for (const auto cid : presses) {
                if (cid) send_shortcut(cid, log_copy);
            }
        } else if (raw_listener_copy) {
            raw_listener_copy(packet);
        }
    } catch (...) {
        // Never allow an exception to cross the native callback boundary.
    }
}

struct DeviceCache {
    std::wstring path;
    BTH_LE_GATT_CHARACTERISTIC characteristic{};
    BTH_LE_GATT_DESCRIPTOR cccd_descriptor{};
    bool has_cccd_descriptor{};
    // M720 BLE resets notification subscription on Easy-Switch even while Windows caches CCCD=true.
    // Rewriting CCCD proactively on reconnects avoids a wasted 250ms first-packet timeout.
    bool always_write_cccd{true};
    Byte feature_index{};
    Byte hidpp_major{};
    Byte hidpp_minor{};
    Byte feature_version{};
    bool has_feature{};
    Snapshot baseline{};
    bool has_baseline{};
    bool disable_write_no_resp{};
    // Forces a full CCCD (0->1) + divert (0->1) reset on cold boot, timeout recovery, and resume/unlock.
    bool needs_full_reset{true};
};

class Transport {
public:
    Transport(UniqueHandle device, BTH_LE_GATT_CHARACTERISTIC value, std::shared_ptr<Link> link,
              std::wstring path, bool disable_write_no_resp = false)
        : device_(std::move(device)), value_(value), path_(std::move(path)),
          state_(std::make_shared<Notifications>()), callback_id_(next_callback.fetch_add(1)),
          force_write_with_response_(disable_write_no_resp) {
        state_->link = std::move(link);
    }

    ~Transport() {
        clear_handlers();
        unregister();
    }

    void register_event() {
        check_link();
        if (registration_handle_) return;
        {
            std::scoped_lock lock(callback_mutex);
            callbacks.emplace(callback_id_, state_);
        }
        registration_.NumCharacteristics = 1;
        registration_.Characteristics[0] = value_;
        const auto result = BluetoothGATTRegisterEvent(
            device_.get(), CharacteristicValueChangedEvent, &registration_,
            gatt_notification_callback, reinterpret_cast<PVOID>(callback_id_), &registration_handle_, 0);
        if (result != S_OK) {
            unregister();
            check_gatt(result, "BluetoothGATTRegisterEvent");
        }
    }

    bool lost() const { return state_->link && state_->link->lost(); }
    HANDLE lost_event() const { return state_->link->lost_event.get(); }
    const std::shared_ptr<Link>& link() const { return state_->link; }
    const std::wstring& path() const { return path_; }
    const BTH_LE_GATT_CHARACTERISTIC& characteristic() const { return value_; }
    bool write_no_resp_disabled() const { return force_write_with_response_; }

    void set_button_handler(Byte feature, const Log& log) {
        std::scoped_lock lock(state_->mutex);
        state_->raw_listener = {};
        state_->buttons.emplace(feature);
        state_->log = log;
    }

    void set_raw_listener(std::function<void(const Packet&)> callback) {
        std::scoped_lock lock(state_->mutex);
        state_->buttons.reset();
        state_->raw_listener = std::move(callback);
    }

    void clear_handlers() {
        std::scoped_lock lock(state_->mutex);
        state_->buttons.reset();
        state_->raw_listener = {};
        state_->log = {};
    }

    Packet transact(Byte feature, Byte function, std::span<const Byte> parameters,
                    DWORD timeout_ms = reply_ms_cold, bool allow_no_response = false) {
        check_link();
        const Byte id = software_id_;
        software_id_ = (id == 0x0F) ? 1 : static_cast<Byte>(id + 1);
        const auto packet = request(feature, function, id, parameters);
        const auto function_address = packet[1];
        {
            std::scoped_lock lock(state_->mutex);
            state_->feature = feature;
            state_->address = function_address;
            state_->reply.reset();
            ResetEvent(state_->reply_event.get());
        }
        try {
            write(packet, allow_no_response);
            const auto reply_event = state_->reply_event.get();
            const bool received = state_->link
                ? wait_any(std::array{lost_event(), reply_event}, timeout_ms) == WAIT_OBJECT_0 + 1
                : wait_any(std::array{reply_event}, timeout_ms) == WAIT_OBJECT_0;
            check_link();
            if (!received) {
                throw TransportError(std::format(
                    "HID++ timed out for feature 0x{:02X}, function {}.", feature, function));
            }
            std::scoped_lock lock(state_->mutex);
            const auto response = state_->reply.value();
            state_->address = 0;
            if (classify(response, feature, function_address) == Reply::device_error) {
                throw TransportError(std::format(
                    "HID++ error 0x{:02X} for feature 0x{:02X}, function {}.", response[3], feature, function));
            }
            return response;
        } catch (...) {
            std::scoped_lock lock(state_->mutex);
            state_->address = 0;
            throw;
        }
    }

    Packet transact(Byte feature, Byte function, std::initializer_list<Byte> parameters,
                    DWORD timeout_ms = reply_ms_cold, bool allow_no_response = false) {
        return transact(feature, function, std::span<const Byte>{parameters.begin(), parameters.size()},
                        timeout_ms, allow_no_response);
    }

    void ensure_notifications(BTH_LE_GATT_DESCRIPTOR* cached_descriptor = nullptr,
                              bool* has_cached = nullptr, bool force_write = false, bool toggle_reset = false) {
        check_link();
        if (cached_descriptor && has_cached && *has_cached &&
            cached_descriptor->DescriptorType == ClientCharacteristicConfiguration) {
            descriptor_ = *cached_descriptor;
            has_descriptor_ = true;
        } else if (!has_descriptor_) {
            USHORT count{};
            const auto first = BluetoothGATTGetDescriptors(device_.get(), &value_, 0, nullptr, &count, 0);
            if (first != more_data || !count) {
                throw TransportError(std::format(
                    "Could not enumerate GATT notification descriptors (0x{:08X}).", static_cast<unsigned>(first)));
            }
            std::vector<BTH_LE_GATT_DESCRIPTOR> descriptors(count);
            check_gatt(BluetoothGATTGetDescriptors(device_.get(), &value_, count, descriptors.data(), &count, 0),
                "BluetoothGATTGetDescriptors");
            const auto last = descriptors.begin() + count;
            const auto found = std::find_if(descriptors.begin(), last, [](const auto& d) {
                return d.DescriptorType == ClientCharacteristicConfiguration;
            });
            if (found == last) throw TransportError("GATT notification descriptor was not found.");
            descriptor_ = *found;
            has_descriptor_ = true;
            if (cached_descriptor && has_cached) {
                *cached_descriptor = descriptor_;
                *has_cached = true;
            }
        }

        // Always read cached CCCD first so cccd_ preserves the original descriptor metadata.
        {
            USHORT required{};
            const auto size_res = BluetoothGATTGetDescriptorValue(device_.get(), &descriptor_, 0, nullptr, &required, 0);
            if (size_res == more_data && required >= sizeof(BTH_LE_GATT_DESCRIPTOR_VALUE)) {
                auto buffer = aligned_storage(required);
                auto* current = reinterpret_cast<PBTH_LE_GATT_DESCRIPTOR_VALUE>(buffer.data());
                if (BluetoothGATTGetDescriptorValue(device_.get(), &descriptor_, required, current, &required, 0) == S_OK) {
                    if (!force_write && !toggle_reset && current->ClientCharacteristicConfiguration.IsSubscribeToNotification) {
                        register_event();
                        return;
                    }
                    if (!cccd_) cccd_ = *current;
                }
            }
        }

        BTH_LE_GATT_DESCRIPTOR_VALUE desc_val{};
        if (cccd_) {
            desc_val = *cccd_;
        } else {
            desc_val.DescriptorType = ClientCharacteristicConfiguration;
            desc_val.DescriptorUuid = descriptor_.DescriptorUuid;
            cccd_ = desc_val; // original assumed disabled if cache unreadable
        }
        desc_val.DescriptorType = ClientCharacteristicConfiguration;
        desc_val.DescriptorUuid = descriptor_.DescriptorUuid;

        if (toggle_reset) {
            // Toggle CCCD 0 -> 1 to force Windows BthLEEnum.sys to transmit real ATT Write Requests
            // over the BLE radio and flush any wedged kernel/firmware notification subscription.
            desc_val.ClientCharacteristicConfiguration.IsSubscribeToNotification = FALSE;
            desc_val.ClientCharacteristicConfiguration.IsSubscribeToIndication = FALSE;
            check_link();
            BluetoothGATTSetDescriptorValue(device_.get(), &descriptor_, &desc_val, 0);
            Sleep(20);
        }

        desc_val.ClientCharacteristicConfiguration.IsSubscribeToNotification = TRUE;
        check_link();
        check_gatt(BluetoothGATTSetDescriptorValue(device_.get(), &descriptor_, &desc_val, 0),
            "BluetoothGATTSetDescriptorValue");
        // Register the GATT event callback AFTER CCCD is enabled (recommended Win32 BLE order).
        register_event();
    }

    void restore_notifications() {
        if (!cccd_ || !has_descriptor_ || lost()) return;
        check_gatt(BluetoothGATTSetDescriptorValue(device_.get(), &descriptor_, &*cccd_, 0),
            "Restore GATT notification descriptor");
        cccd_.reset();
    }

private:
    void unregister() noexcept {
        {
            std::scoped_lock lock(callback_mutex);
            callbacks.erase(callback_id_);
        }
        if (registration_handle_) {
            BluetoothGATTUnregisterEvent(registration_handle_, 0);
            registration_handle_ = nullptr;
        }
    }

    void check_link() const {
        if (lost()) throw TransportError("The Bluetooth link was lost.");
    }

    void write(const Packet& packet, bool allow_no_response) {
        constexpr auto offset = offsetof(BTH_LE_GATT_CHARACTERISTIC_VALUE, Data);
        alignas(BTH_LE_GATT_CHARACTERISTIC_VALUE) std::array<std::byte, offset + Packet{}.size()> buffer{};
        auto* value = reinterpret_cast<PBTH_LE_GATT_CHARACTERISTIC_VALUE>(buffer.data());
        value->DataSize = static_cast<ULONG>(packet.size());
        std::memcpy(buffer.data() + offset, packet.data(), packet.size());
        check_link();

        if (allow_no_response && value_.IsWritableWithoutResponse && !force_write_with_response_) {
            const auto fast_hr = BluetoothGATTSetCharacteristicValue(
                device_.get(), &value_, value, 0, BLUETOOTH_GATT_FLAG_WRITE_WITHOUT_RESPONSE);
            if (fast_hr == S_OK) return;
            check_link();
            force_write_with_response_ = true;
        }
        check_gatt(BluetoothGATTSetCharacteristicValue(device_.get(), &value_, value, 0, 0),
            "BluetoothGATTSetCharacteristicValue");
    }

    UniqueHandle device_;
    BTH_LE_GATT_CHARACTERISTIC value_;
    std::wstring path_;
    std::shared_ptr<Notifications> state_;
    std::uintptr_t callback_id_;
    BLUETOOTH_GATT_VALUE_CHANGED_EVENT_REGISTRATION registration_{};
    BLUETOOTH_GATT_EVENT_HANDLE registration_handle_{};
    BTH_LE_GATT_DESCRIPTOR descriptor_{};
    bool has_descriptor_{};
    std::optional<BTH_LE_GATT_DESCRIPTOR_VALUE> cccd_;
    bool force_write_with_response_{};
    Byte software_id_{0x0D};
};

std::unique_ptr<Transport> connect_device(
    MonitorState* monitor,
    std::unordered_map<std::wstring, DeviceCache>* cache,
    bool* candidate_online = nullptr) {
    // Fast path: try opening cached Logitech GATT service path directly (zero CM enumeration).
    if (monitor && cache) {
        for (auto& [address, entry] : *cache) {
            if (entry.path.empty()) continue;
            auto link = monitor->acquire(address);
            if (!link) continue;
            if (candidate_online) *candidate_online = true;
            auto device = open_device(entry.path);
            if (!device || link->lost()) continue;
            try {
                return std::make_unique<Transport>(
                    std::move(device), entry.characteristic, std::move(link), entry.path, entry.disable_write_no_resp);
            } catch (const TransportError&) {
                entry.path.clear();
            }
        }
    }

    for (const auto& path : candidate_paths()) {
        const auto address = path_address(path);
        auto link = monitor ? monitor->acquire(address) : nullptr;
        if (monitor && !link) continue;
        if (candidate_online) *candidate_online = true;
        auto device = open_device(path);
        if (!device || (link && link->lost())) continue;
        const auto characteristic = find_characteristic(device.get());
        if (!characteristic || (link && link->lost())) continue;
        bool disable_no_resp = false;
        if (cache && !address.empty()) {
            auto& entry = (*cache)[address];
            entry.path = path;
            entry.characteristic = *characteristic;
            disable_no_resp = entry.disable_write_no_resp;
        }
        return std::make_unique<Transport>(std::move(device), *characteristic, std::move(link), path, disable_no_resp);
    }
    return {};
}

struct FeatureInfo {
    Byte hidpp_major{};
    Byte hidpp_minor{};
    Byte feature_index{};
    Byte feature_version{};
};

FeatureInfo read_feature(Transport& transport, bool allow_no_response) {
    const auto challenge = static_cast<Byte>(1 + (GetTickCount64() & 0x7F));
    const auto ping = transport.transact(0, 1, {0, 0, challenge}, reply_ms_cold, allow_no_response);
    if (ping[2] < 2 || ping[4] != challenge) throw TransportError("Invalid HID++ root ping.");
    const auto response = transport.transact(0, 0, {0x1B, 0x04}, reply_ms_cold, allow_no_response);
    if (!response[2]) throw TransportError("HID++ feature 0x1B04 was not found.");
    return FeatureInfo{ping[2], ping[3], response[2], response[4]};
}

Reporting read_reporting(Transport& transport, Byte feature, Cid cid, DWORD timeout_ms, bool allow_no_response) {
    const auto response = transport.transact(
        feature, 2, {static_cast<Byte>(cid >> 8), static_cast<Byte>(cid & 0xFF)}, timeout_ms, allow_no_response);
    const auto state = reporting(response);
    if (state.cid != cid) throw TransportError(std::format("Invalid reporting response for CID 0x{:04X}.", cid));
    return state;
}

Snapshot read_snapshot(Transport& transport, Byte feature, bool allow_no_response) {
    Snapshot snapshot{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        snapshot[i] = read_reporting(transport, feature, targets[i], reply_ms_cold, allow_no_response);
    }
    return snapshot;
}

void set_divert(Transport& transport, Byte feature, Reporting baseline, bool enabled,
                bool verify_readback, DWORD timeout_ms, bool allow_no_response) {
    const auto params = set_reporting_params(baseline.cid, enabled);
    transport.transact(feature, 3, params, timeout_ms, allow_no_response);
    if (verify_readback) {
        const auto state = read_reporting(transport, feature, baseline.cid, timeout_ms, allow_no_response);
        if (state.flags != baseline.with_divert(enabled) || state.remap != baseline.remap) {
            throw TransportError(std::format("Unexpected reporting state for CID 0x{:04X}.", baseline.cid));
        }
    }
}

void mapped_session(Transport& transport, Monitor& monitor, DeviceCache& cache,
                    HANDLE stop, HANDLE active, const Log& log) {
    const auto t0 = GetTickCount64();
    std::optional<ReportingPlan> plan;
    Byte feature{};
    bool used_fast_path = false;
    std::exception_ptr failure;

    try {
        const bool is_reconnect = cache.has_feature && cache.has_baseline;
        const bool full_reset = cache.needs_full_reset || !is_reconnect;
        // Write CCCD proactively and register GATT event AFTER CCCD is active.
        // On cold boot, timeout recovery, or power resume/unlock, toggle CCCD 0 -> 1 to guarantee
        // real over-the-air ATT writes and reset any stalled notification pipeline.
        transport.ensure_notifications(
            &cache.cccd_descriptor, &cache.has_cccd_descriptor, cache.always_write_cccd, full_reset);

        // Try fast reconnect path when feature index & baseline are already cached for this mouse.
        // Always use standard GATT Write Request (allow_no_response = false) so ATT flow control
        // stays reliable and never stalls unsolicited M720 button notifications.
        if (is_reconnect) {
            feature = cache.feature_index;
            try {
                plan.emplace(cache.baseline);
                // Install button handler BEFORE sending diverts so buttons respond immediately as armed.
                transport.set_button_handler(feature, log);
                while (plan->has_unarmed() && !signaled(stop) && !transport.lost()) {
                    const auto target = plan->next_to_arm();
                    if (full_reset) {
                        // Cleanly transition 0 -> 1 in M720 0x1B04 firmware after sleep/unlock/timeout.
                        set_divert(transport, feature, target, false,
                                   /*verify_readback=*/false, reply_ms_fast, /*allow_no_response=*/false);
                    }
                    set_divert(transport, feature, target, true,
                               /*verify_readback=*/false, reply_ms_fast, /*allow_no_response=*/false);
                }
                used_fast_path = true;
            } catch (const TransportError& first_err) {
                if (signaled(stop) || transport.lost()) throw;
                // Do not reuse a timed-out Transport handle or overwrite cached baseline with
                // partially-diverted flags: close this handle cleanly and let run_mapper reopen fresh.
                log(std::format("Fast reconnect failed ({}). Reopening GATT handle.", first_err.what()));
                transport.clear_handlers();
                plan.reset();
                cache.has_feature = false;
                cache.needs_full_reset = true;
                throw;
            }
        }

        if (!used_fast_path && !signaled(stop) && !transport.lost()) {
            const auto info = read_feature(transport, /*allow_no_response=*/false);
            feature = info.feature_index;
            cache.feature_index = info.feature_index;
            cache.hidpp_major = info.hidpp_major;
            cache.hidpp_minor = info.hidpp_minor;
            cache.feature_version = info.feature_version;
            cache.has_feature = true;

            if (!cache.has_baseline) {
                cache.baseline = read_snapshot(transport, feature, /*allow_no_response=*/false);
                cache.has_baseline = true;
            }
            plan.emplace(cache.baseline);

            transport.set_button_handler(feature, log);
            while (plan->has_unarmed() && !signaled(stop) && !transport.lost()) {
                const auto target = plan->next_to_arm();
                if (full_reset) {
                    set_divert(transport, feature, target, false,
                               /*verify_readback=*/false, reply_ms_cold, /*allow_no_response=*/false);
                }
                set_divert(transport, feature, target, true,
                           /*verify_readback=*/true, reply_ms_cold, /*allow_no_response=*/false);
            }
        }

        cache.disable_write_no_resp = transport.write_no_resp_disabled();

        if (!signaled(stop) && !transport.lost()) {
            cache.needs_full_reset = false;
            const auto elapsed_ms = GetTickCount64() - t0;
            const char* wake_via = transport.link()->woke_by_raw ? "raw" : "aep";
            monitor.set_raw_wake(false);
            SetEvent(active);
            if (used_fast_path) {
                log(std::format("Active ({}/{}, {} ms): Forward=Ctrl+C, Back=Ctrl+V, Thumb=Print Screen.",
                    full_reset ? "reset" : "fast", wake_via, elapsed_ms));
            } else {
                log(std::format("Active (cold/{}, {} ms, HID++ {}.{}, 0x1B04@0x{:02X} v{}): Forward=Ctrl+C, Back=Ctrl+V, Thumb=Print Screen.",
                    wake_via, elapsed_ms, cache.hidpp_major, cache.hidpp_minor, cache.feature_index, cache.feature_version));
            }

            // Wait for stop, link loss, or Modern Standby / S3 resume.
            auto& mon_state = monitor.state();
            ResetEvent(mon_state.resume_event.get());
            while (!signaled(stop) && !transport.lost()) {
                const bool confirmed = transport.link()->aep_confirmed.load(std::memory_order_acquire);
                const DWORD wait_ms = confirmed ? INFINITE : waking_verify_ms;
                const std::array handles{stop, transport.lost_event(), mon_state.resume_event.get()};
                const auto wait_res = wait_any(handles, wait_ms);

                if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_OBJECT_0 + 1) break;

                const bool is_resume = (wait_res == WAIT_OBJECT_0 + 2);
                if (is_resume) {
                    // Let Windows finish waking the Bluetooth radio and coalesce back-to-back
                    // PBT_APMRESUMEAUTOMATIC + WTS_SESSION_UNLOCK events into a single clean reset.
                    wait_any(std::array{stop, transport.lost_event()}, resume_settle_ms);
                    ResetEvent(mon_state.resume_event.get());
                    if (signaled(stop) || transport.lost()) break;
                    cache.needs_full_reset = true;
                    log("System resumed or unlocked. Refreshing Bluetooth GATT session.");
                    break;
                }

                // Verify live divert state after unconfirmed raw-input wake.
                if (signaled(stop) || transport.lost()) break;
                try {
                    const auto check = read_reporting(transport, feature, back, reply_ms_fast, /*allow_no_response=*/false);
                    if (!check.diverted()) {
                        log("M720 divert state cleared. Rearming.");
                        break;
                    }
                    if (!confirmed && mon_state.is_address_online(transport.link()->address)) {
                        transport.link()->aep_confirmed.store(true, std::memory_order_release);
                    }
                } catch (const TransportError& ex) {
                    if (!transport.lost()) {
                        cache.needs_full_reset = true;
                        log(std::format("M720 health check failed ({}). Reconnecting.", ex.what()));
                    }
                    break;
                }
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    ResetEvent(active);
    transport.clear_handlers();

    // Only restore button reporting and CCCD on explicit graceful stop while still connected.
    // During disconnects or transient errors, attempting restore on a dying BLE link causes
    // multi-second hangs and spurious failures.
    if (signaled(stop) && !transport.lost()) {
        bool restore_failed = false;
        while (plan && plan->has_to_restore() && !transport.lost()) {
            const auto state = plan->next_to_restore();
            try {
                set_divert(transport, feature, state, state.diverted(),
                           /*verify_readback=*/true, reply_ms_cold, /*allow_no_response=*/false);
            } catch (const TransportError& ex) {
                if (transport.lost()) break;
                restore_failed = true;
                log(std::format("Could not restore CID 0x{:04X}: {}", state.cid, ex.what()));
            }
        }
        try {
            transport.restore_notifications();
        } catch (const TransportError& ex) {
            if (!transport.lost()) {
                restore_failed = true;
                log(ex.what());
            }
        }
        if (restore_failed) throw RestoreError("Bluetooth reporting restoration was incomplete.");
    }

    if (failure && !transport.lost() && !signaled(stop)) std::rethrow_exception(failure);
}

void diagnostic_session(Transport& transport, const std::function<void()>& operation) {
    std::exception_ptr failure;
    try {
        transport.ensure_notifications(nullptr, nullptr, false);
        operation();
    } catch (...) {
        failure = std::current_exception();
    }
    transport.clear_handlers();
    try {
        transport.restore_notifications();
    } catch (const TransportError& ex) {
        throw RestoreError(std::format("Could not restore diagnostic GATT notification settings: {}", ex.what()));
    }
    if (failure) std::rethrow_exception(failure);
}

} // namespace

void run_mapper(HANDLE stop, HANDLE active, HANDLE waiting, const Log& log) {
    log("Waiting for the M720 over Bluetooth.");
    std::unordered_map<std::wstring, DeviceCache> cache;

    while (!signaled(stop)) {
        try {
            Monitor monitor(stop);
            auto& state = monitor.state();
            std::string last_error;
            RetryBackoff backoff;
            unsigned waking_failures = 0;

            while (!signaled(stop) && !state.is_stopped()) {
                bool candidate_online = false;
                std::wstring last_attempt_address;
                try {
                    auto transport = connect_device(&state, &cache, &candidate_online);
                    if (candidate_online) ResetEvent(waiting);
                    if (transport) {
                        const auto address = transport->link()->address;
                        last_attempt_address = address;
                        backoff.reset();
                        waking_failures = 0;
                        mapped_session(*transport, monitor, cache[address], stop, active, log);
                        if (signaled(stop)) break;
                        if (transport->lost()) {
                            log("M720 disconnected. Waiting for it to return.");
                            last_error.clear();
                            backoff.reset();
                            continue;
                        }
                        // Health check requested immediate re-arm or session ended cleanly.
                        state.clear_waking(address);
                        last_error.clear();
                        continue;
                    }
                } catch (const RestoreError&) {
                    if (signaled(stop)) throw;
                    log("M720 restore warning during reconnect. Continuing.");
                } catch (const TransportError& ex) {
                    if (signaled(stop)) break;
                    if (!last_attempt_address.empty()) cache[last_attempt_address].needs_full_reset = true;
                    if (last_error != ex.what()) {
                        last_error = ex.what();
                        log(std::format("M720: {} Retrying.", last_error));
                    }
                    if (!last_attempt_address.empty() && !state.is_address_online(last_attempt_address)) {
                        if (++waking_failures >= 5) {
                            state.clear_waking(last_attempt_address);
                            waking_failures = 0;
                        }
                    }
                } catch (const std::exception& ex) {
                    if (signaled(stop)) break;
                    if (last_error != ex.what()) {
                        last_error = ex.what();
                        log(std::format("M720 runtime error: {} Retrying.", last_error));
                    }
                }

                if (signaled(stop) || state.is_stopped()) break;
                const bool online = candidate_online || state.model_online();
                if (!online) {
                    backoff.reset();
                    monitor.set_raw_wake(true);
                    if (state.initial_enumeration_done()) SetEvent(waiting);
                } else {
                    ResetEvent(waiting);
                }
                const DWORD wait_ms = online ? backoff.next_ms() : INFINITE;
                const auto wait_res = wait_any(std::array{stop, state.changed.get()}, wait_ms);
                if (wait_res == WAIT_OBJECT_0 + 1) {
                    backoff.reset();
                }
            }

            monitor.set_raw_wake(false);
            ResetEvent(waiting);
            if (!signaled(stop)) {
                log("Windows Bluetooth monitor stopped. Restarting it.");
                wait_any(std::array{stop}, 1000);
            }
        } catch (const RestoreError&) {
            if (signaled(stop)) throw;
            log("M720 restore warning. Continuing.");
        } catch (const std::exception& ex) {
            ResetEvent(active);
            ResetEvent(waiting);
            if (signaled(stop)) throw;
            log(std::format("Bluetooth monitor error: {} Restarting.", ex.what()));
            wait_any(std::array{stop}, 1500);
        }
    }
    log("M720 Mapper stopped.");
}

void diagnose(const Log& log) {
    log("M720 Bluetooth GATT diagnostic (read-only).");
    unsigned found = 0;
    for (const auto& path : candidate_paths()) {
        auto device = open_device(path);
        if (!device) continue;
        auto characteristic = find_characteristic(device.get());
        if (!characteristic) continue;
        ++found;
        log(std::format(
            "Logitech service and characteristic found (value handle 0x{:04X}, W={}, WNoResp={}, Notify={}).",
            characteristic->CharacteristicValueHandle,
            characteristic->IsWritable ? 1 : 0,
            characteristic->IsWritableWithoutResponse ? 1 : 0,
            characteristic->IsNotifiable ? 1 : 0));
        USHORT required{};
        auto buffer = aligned_storage(516);
        auto* value = reinterpret_cast<PBTH_LE_GATT_CHARACTERISTIC_VALUE>(buffer.data());
        const auto result = BluetoothGATTGetCharacteristicValue(
            device.get(), &*characteristic, 516, value, &required, BLUETOOTH_GATT_FLAG_FORCE_READ_FROM_DEVICE);
        if (result == S_OK && value->DataSize <= 512) {
            const auto* bytes = reinterpret_cast<const Byte*>(buffer.data()) +
                                offsetof(BTH_LE_GATT_CHARACTERISTIC_VALUE, Data);
            std::string output("  Value:");
            for (ULONG i = 0; i < value->DataSize; ++i) output += std::format(" {:02X}", bytes[i]);
            log(output);
        } else {
            log(std::format("  Characteristic read result: 0x{:08X}", static_cast<unsigned>(result)));
        }
    }
    if (!found) throw TransportError("M720 Bluetooth PID B015 GATT service was not found.");
}

void probe(const Log& log) {
    auto transport = connect_device(nullptr, nullptr);
    if (!transport) throw TransportError("M720 Bluetooth PID B015 GATT service was not found.");
    diagnostic_session(*transport, [&] {
        FeatureInfo info{};
        try {
            info = read_feature(*transport, /*allow_no_response=*/false);
        } catch (const TransportError&) {
            transport->ensure_notifications(nullptr, nullptr, /*force_write=*/true);
            info = read_feature(*transport, /*allow_no_response=*/false);
        }
        log(std::format("HID++ {}.{}", info.hidpp_major, info.hidpp_minor));
        log(std::format("0x1B04: index 0x{:02X}, version {}", info.feature_index, info.feature_version));
        for (const auto& state : read_snapshot(*transport, info.feature_index, /*allow_no_response=*/false)) {
            log(std::format("CID 0x{:04X}: flags=0x{:02X}, remap=0x{:04X}", state.cid, state.flags, state.remap));
        }
    });
}

void listen(std::chrono::seconds duration, const Log& log) {
    auto transport = connect_device(nullptr, nullptr);
    if (!transport) throw TransportError("M720 Bluetooth PID B015 GATT service was not found.");
    diagnostic_session(*transport, [&] {
        FeatureInfo info{};
        try {
            info = read_feature(*transport, /*allow_no_response=*/false);
        } catch (const TransportError&) {
            transport->ensure_notifications(nullptr, nullptr, /*force_write=*/true);
            info = read_feature(*transport, /*allow_no_response=*/false);
        }
        log(std::format("HID++ {}.{}", info.hidpp_major, info.hidpp_minor));
        log(std::format("0x1B04: index 0x{:02X}, version {}", info.feature_index, info.feature_version));
        for (const auto& state : read_snapshot(*transport, info.feature_index, /*allow_no_response=*/false)) {
            log(std::format("CID 0x{:04X}: flags=0x{:02X}, remap=0x{:04X}", state.cid, state.flags, state.remap));
        }
        transport->set_raw_listener([buttons = Buttons(info.feature_index), &log](const Packet& packet) mutable {
            for (const auto cid : buttons.update(packet)) {
                if (cid) log(std::format("Pressed CID 0x{:04X}", cid));
            }
        });
        log(std::format("Listening for {} seconds. Only already-diverted buttons can appear.", duration.count()));
        Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()));
    });
}

} // namespace m720
