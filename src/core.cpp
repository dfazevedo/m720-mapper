#include "core.hpp"
#include "protocol.hpp"

#include <cfgmgr32.h>
#include <devfiltertypes.h>
#include <devquery.h>
#include <powrprof.h>
#include <wtsapi32.h>

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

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
constexpr DWORD write_timeout_ms = 1500;
constexpr DWORD waking_verify_ms = 5000;
constexpr DWORD resume_settle_ms = 250;

constexpr USHORT logitech_hidpp_usage_page = 0xFF43;
constexpr USHORT logitech_hidpp_long_usage = 0x0202;

constexpr GUID hid_interface_guid{0x4d1e55b2, 0xf16f, 0x11cf, {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
constexpr GUID ble_protocol_guid{0xbb7bb05e, 0x5972, 0x42b5, {0x94, 0xfc, 0x76, 0xea, 0xa7, 0x08, 0x4d, 0x49}};
constexpr GUID lid_switch_guid{0xba3e0f4d, 0xb817, 0x4094, {0xa2, 0xd1, 0xd5, 0x63, 0x79, 0xe6, 0xa0, 0xf3}};
constexpr GUID console_display_guid{0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

constexpr DEVPROPKEY prop_name{{0xb725f130, 0x47ef, 0x101a, {0xa5, 0xf1, 0x02, 0x60, 0x8c, 0x9e, 0xeb, 0xac}}, 10};
constexpr DEVPROPKEY prop_aep_protocol_id{{0x3b2ce006, 0x5e61, 0x4fde, {0xba, 0xb8, 0x9b, 0x8a, 0xac, 0x9b, 0x26, 0xdf}}, 5};
constexpr DEVPROPKEY prop_aep_is_connected{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 7};
constexpr DEVPROPKEY prop_aep_device_address{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 12};
constexpr DEVPROPKEY prop_aep_is_paired{{0xa35996ab, 0x11cf, 0x4935, {0x8b, 0x61, 0xa6, 0x76, 0x10, 0x81, 0xec, 0xdf}}, 16};
constexpr DEVPROPKEY prop_aep_ble_issue_inquiry{{0x9744311e, 0x7951, 0x4b2e, {0xb6, 0xf0, 0xec, 0xb2, 0x93, 0xca, 0xc1, 0x19}}, 1};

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

// Extracts 12-hex BLE address from HID device paths such as:
// \\?\hid#{00001812-...}_dev_vid&02046d_pid&b015_rev&0013_dd8b65788581&col03#...
std::wstring hid_path_address(std::wstring_view path) {
    const auto product = path.find(L"dev_vid&02046d_pid&b015");
    if (product == path.npos) return {};
    const auto col = path.find(L"&col", product);
    const auto hash = path.find(L'#', product);
    const auto end = (col != path.npos && (hash == path.npos || col < hash)) ? col : hash;
    if (end == path.npos || end < 13 || path[end - 13] != L'_') return {};
    return lower_address(path.substr(end - 12, 12));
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
            const bool was_online = online.erase(address) != 0;
            if (auto link = active.lock(); link && link->address == address) {
                SetEvent(link->lost_event.get());
            }
            if (!was_online) {
                SetEvent(changed.get());
                return;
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

    void note_interface_removal(const std::wstring& address) {
        std::scoped_lock lock(mutex);
        if (stopped || address.empty()) return;
        waking.erase(address);
        if (auto link = active.lock(); link && link->address == address) {
            SetEvent(link->lost_event.get());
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
        const auto address = hid_path_address(path);
        if (address.empty()) return ERROR_SUCCESS;

        if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL) {
            state->note_interface_arrival(address);
        } else if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {
            state->note_interface_removal(address);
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

// Hidden message-only window that handles:
// 1. On-demand Raw Input wake-up ONLY while the M720 is disconnected (0% CPU while armed).
// 2. Session unlock (WTS_SESSION_UNLOCK), lid open (GUID_LIDSWITCH_STATE_CHANGE), and
//    display on (GUID_CONSOLE_DISPLAY_STATE) transitions to trigger immediate re-arm.
// 3. Clean shutdown on WM_ENDSESSION.
class SessionWindow {
public:
    SessionWindow(std::shared_ptr<MonitorState> state, HANDLE stop_event)
        : state_(std::move(state)), stop_event_(stop_event), ready_(create_event(true)) {
        thread_ = std::thread([this] { run(); });
        WaitForSingleObject(ready_.get(), 5000);
    }

    ~SessionWindow() {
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
        auto* self = reinterpret_cast<SessionWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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

        case WM_POWERBROADCAST:
            if (wp == PBT_POWERSETTINGCHANGE && lp != 0) {
                const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (setting->DataLength >= sizeof(DWORD)) {
                    DWORD value{};
                    std::memcpy(&value, setting->Data, sizeof(DWORD));
                    if (IsEqualGUID(setting->PowerSetting, lid_switch_guid)) {
                        const bool open = (value != 0);
                        if (has_lid_state_ && !lid_open_ && open) {
                            state_->note_power_resume();
                        }
                        lid_open_ = open;
                        has_lid_state_ = true;
                    } else if (IsEqualGUID(setting->PowerSetting, console_display_guid)) {
                        const bool on = (value != 0);
                        if (has_display_state_ && !display_on_ && on) {
                            state_->note_power_resume();
                        }
                        display_on_ = on;
                        has_display_state_ = true;
                    }
                }
            }
            return TRUE;

        case WM_QUERYENDSESSION:
            return TRUE;

        case WM_ENDSESSION:
            if (wp && stop_event_) SetEvent(stop_event_);
            return 0;

        case WM_CLOSE:
            apply_registration(hwnd, false);
            if (lid_notify_) {
                UnregisterPowerSettingNotification(lid_notify_);
                lid_notify_ = nullptr;
            }
            if (display_notify_) {
                UnregisterPowerSettingNotification(display_notify_);
                display_notify_ = nullptr;
            }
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
        constexpr wchar_t class_name[] = L"M720MapperSessionWindow";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = instance;
        wc.lpszClassName = class_name;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(0, class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
        if (hwnd_) {
            WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION);
            lid_notify_ = RegisterPowerSettingNotification(hwnd_, &lid_switch_guid, DEVICE_NOTIFY_WINDOW_HANDLE);
            display_notify_ = RegisterPowerSettingNotification(hwnd_, &console_display_guid, DEVICE_NOTIFY_WINDOW_HANDLE);
        }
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
    HPOWERNOTIFY lid_notify_{};
    HPOWERNOTIFY display_notify_{};
    bool has_lid_state_{};
    bool lid_open_{true};
    bool has_display_state_{};
    bool display_on_{true};
    bool watching_{};
    std::vector<M720Handle> devices_;
    std::thread thread_;
};

class Monitor {
public:
    explicit Monitor(HANDLE stop_event) : session_window_(state_, stop_event) {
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
        cm_filter.u.DeviceInterface.ClassGuid = hid_interface_guid;
        CM_Register_Notification(&cm_filter, state_.get(), cm_notify_callback, &cm_notify_);

        power_params_.Callback = power_notify_callback;
        power_params_.Context = state_.get();
        PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &power_params_, &power_notify_);
    }

    ~Monitor() {
        session_window_.set_watching(false);
        if (power_notify_) PowerUnregisterSuspendResumeNotification(power_notify_);
        if (cm_notify_) CM_Unregister_Notification(cm_notify_);
        if (query_) api_.close(query_);
    }

    MonitorState& state() const { return *state_; }
    void set_raw_wake(bool watch) noexcept { session_window_.set_watching(watch); }

private:
    DevQueryApi api_;
    std::shared_ptr<MonitorState> state_ = std::make_shared<MonitorState>();
    SessionWindow session_window_;
    HDEVQUERY query_{};
    HCMNOTIFICATION cm_notify_{};
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS power_params_{};
    HPOWERNOTIFY power_notify_{};
};

struct HidEndpoint {
    std::wstring path;
    std::wstring address;
    USHORT usage_page{};
    USHORT usage{};
    USHORT input_len{};
    USHORT output_len{};
};

bool is_logitech_hidpp_long(const std::wstring& path, HidEndpoint& out) {
    UniqueHandle probe(CreateFileW(
        path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!probe) return false;
    PHIDP_PREPARSED_DATA ppd{};
    if (!HidD_GetPreparsedData(probe.get(), &ppd) || !ppd) return false;
    HIDP_CAPS caps{};
    const auto status = HidP_GetCaps(ppd, &caps);
    HidD_FreePreparsedData(ppd);
    if (status != HIDP_STATUS_SUCCESS) return false;
    if (caps.UsagePage != logitech_hidpp_usage_page ||
        caps.Usage != logitech_hidpp_long_usage ||
        caps.InputReportByteLength < HidReport{}.size() ||
        caps.OutputReportByteLength < HidReport{}.size()) {
        return false;
    }
    out.path = path;
    out.address = hid_path_address(path);
    out.usage_page = caps.UsagePage;
    out.usage = caps.Usage;
    out.input_len = caps.InputReportByteLength;
    out.output_len = caps.OutputReportByteLength;
    return !out.address.empty();
}

std::vector<HidEndpoint> find_hidpp_endpoints() {
    ULONG length{};
    auto cr = CM_Get_Device_Interface_List_SizeW(
        &length, const_cast<GUID*>(&hid_interface_guid), nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || length <= 1) return {};

    std::vector<wchar_t> buffer(length);
    cr = CM_Get_Device_Interface_ListW(
        const_cast<GUID*>(&hid_interface_guid), nullptr, buffer.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) return {};

    std::vector<HidEndpoint> results;
    for (const wchar_t* p = buffer.data(); *p != L'\0'; p += std::wcslen(p) + 1) {
        auto lowered = to_lower_ascii(p);
        if (hid_path_address(lowered).empty()) continue;
        HidEndpoint endpoint{};
        if (is_logitech_hidpp_long(lowered, endpoint)) {
            results.push_back(std::move(endpoint));
        }
    }
    return results;
}

UniqueHandle open_hid_overlapped(const std::wstring& path) {
    return UniqueHandle(CreateFileW(
        path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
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

struct DeviceCache {
    std::wstring path;
    Byte feature_1b04{};
    Byte feature_1d4b{};
    Byte hidpp_major{};
    Byte hidpp_minor{};
    Byte feature_version{};
    bool has_feature{};
    Snapshot baseline{};
    bool has_baseline{};
};

// Pure Win32 overlapped HID++ 2.0 transport over Windows' kernel HidBthLE driver
// (UsagePage 0xFF43, Usage 0x0202, 20-byte long reports). No BluetoothGATT/CCCD APIs needed.
class HidTransport {
public:
    HidTransport(UniqueHandle device, std::shared_ptr<Link> link, std::wstring path)
        : device_(std::move(device)), link_(std::move(link)), path_(std::move(path)),
          cancel_event_(create_event(true)),
          io_error_event_(create_event(true)),
          reconnected_event_(create_event(true)),
          reply_event_(create_event(false)),
          write_event_(create_event(true)) {
        reader_thread_ = std::thread([this] { reader_loop(); });
    }

    ~HidTransport() {
        clear_handlers();
        SetEvent(cancel_event_.get());
        CancelIoEx(device_.get(), nullptr);
        if (reader_thread_.joinable()) reader_thread_.join();
    }

    bool lost() const { return (link_ && link_->lost()) || signaled(io_error_event_.get()); }
    HANDLE lost_event() const { return link_ ? link_->lost_event.get() : io_error_event_.get(); }
    HANDLE io_error_event() const { return io_error_event_.get(); }
    HANDLE reconnected_event() const { return reconnected_event_.get(); }
    const std::shared_ptr<Link>& link() const { return link_; }
    const std::wstring& path() const { return path_; }

    void set_wireless_status_feature(Byte feature_1d4b) {
        std::scoped_lock lock(mutex_);
        feature_1d4b_ = feature_1d4b;
    }

    void set_button_handler(Byte feature, const Log& log) {
        std::scoped_lock lock(mutex_);
        raw_listener_ = {};
        buttons_.emplace(feature);
        log_ = log;
    }

    void set_raw_listener(std::function<void(const Packet&)> callback) {
        std::scoped_lock lock(mutex_);
        buttons_.reset();
        raw_listener_ = std::move(callback);
    }

    void clear_handlers() {
        std::scoped_lock lock(mutex_);
        buttons_.reset();
        raw_listener_ = {};
        log_ = {};
    }

    Packet transact(Byte feature, Byte function, std::span<const Byte> parameters, DWORD timeout_ms = reply_ms_cold) {
        check_link();
        const Byte id = software_id_;
        software_id_ = (id == 0x0F) ? 1 : static_cast<Byte>(id + 1);
        const auto packet = request(feature, function, id, parameters);
        const auto function_address = packet[1];
        {
            std::scoped_lock lock(mutex_);
            pending_feature_ = feature;
            pending_address_ = function_address;
            reply_.reset();
            ResetEvent(reply_event_.get());
        }
        try {
            write_report(packet);
            std::array<HANDLE, 3> handles{};
            std::size_t count = 0;
            handles[count++] = reply_event_.get();
            handles[count++] = io_error_event_.get();
            if (link_) handles[count++] = link_->lost_event.get();

            const auto res = wait_any(std::span<const HANDLE>{handles.data(), count}, timeout_ms);
            check_link();
            if (res != WAIT_OBJECT_0) {
                throw TransportError(std::format(
                    "HID++ timed out for feature 0x{:02X}, function {}.", feature, function));
            }
            std::scoped_lock lock(mutex_);
            const auto response = reply_.value();
            pending_address_ = 0;
            if (classify(response, feature, function_address) == Reply::device_error) {
                throw TransportError(std::format(
                    "HID++ error 0x{:02X} for feature 0x{:02X}, function {}.", response[3], feature, function));
            }
            return response;
        } catch (...) {
            std::scoped_lock lock(mutex_);
            pending_address_ = 0;
            throw;
        }
    }

    Packet transact(Byte feature, Byte function, std::initializer_list<Byte> parameters, DWORD timeout_ms = reply_ms_cold) {
        return transact(feature, function, std::span<const Byte>{parameters.begin(), parameters.size()}, timeout_ms);
    }

private:
    void check_link() const {
        if (link_ && link_->lost()) throw TransportError("The Bluetooth link was lost.");
        if (signaled(io_error_event_.get())) throw TransportError("The HID transport was closed or disconnected.");
    }

    void write_report(const Packet& packet) {
        check_link();
        const auto report = to_hid_report(packet);
        OVERLAPPED ov{};
        ResetEvent(write_event_.get());
        ov.hEvent = write_event_.get();
        DWORD written{};
        const BOOL ok = WriteFile(device_.get(), report.data(), static_cast<DWORD>(report.size()), &written, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                if (err == ERROR_DEVICE_NOT_CONNECTED || err == ERROR_GEN_FAILURE || err == ERROR_INVALID_HANDLE) {
                    SetEvent(io_error_event_.get());
                }
                throw TransportError(std::format("HID WriteFile failed (error {}).", err));
            }
            std::array<HANDLE, 3> handles{};
            std::size_t count = 0;
            handles[count++] = write_event_.get();
            handles[count++] = io_error_event_.get();
            if (link_) handles[count++] = link_->lost_event.get();
            const auto res = wait_any(std::span<const HANDLE>{handles.data(), count}, write_timeout_ms);
            if (res != WAIT_OBJECT_0) {
                CancelIoEx(device_.get(), &ov);
                DWORD ignored{};
                GetOverlappedResult(device_.get(), &ov, &ignored, TRUE);
                check_link();
                throw TransportError("HID WriteFile timed out.");
            }
            if (!GetOverlappedResult(device_.get(), &ov, &written, FALSE)) {
                const DWORD ov_err = GetLastError();
                if (ov_err == ERROR_DEVICE_NOT_CONNECTED || ov_err == ERROR_GEN_FAILURE) {
                    SetEvent(io_error_event_.get());
                }
                throw TransportError(std::format("HID WriteFile overlapped failed (error {}).", ov_err));
            }
        }
        if (written != report.size()) {
            throw TransportError(std::format("HID WriteFile wrote {} of {} bytes.", written, report.size()));
        }
    }

    void reader_loop() noexcept {
        try {
            auto read_event = create_event(true);
            std::array<Byte, 64> rx{};
            while (!signaled(cancel_event_.get())) {
                OVERLAPPED ov{};
                ResetEvent(read_event.get());
                ov.hEvent = read_event.get();
                DWORD got{};
                const BOOL ok = ReadFile(device_.get(), rx.data(), static_cast<DWORD>(HidReport{}.size()), &got, &ov);
                if (!ok) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING) {
                        const std::array handles{cancel_event_.get(), read_event.get()};
                        const auto res = WaitForMultipleObjects(2, handles.data(), FALSE, INFINITE);
                        if (res == WAIT_OBJECT_0 || signaled(cancel_event_.get())) {
                            CancelIoEx(device_.get(), &ov);
                            DWORD ignored{};
                            GetOverlappedResult(device_.get(), &ov, &ignored, TRUE);
                            break;
                        }
                        if (res != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(device_.get(), &ov, &got, FALSE)) {
                            if (!signaled(cancel_event_.get())) SetEvent(io_error_event_.get());
                            break;
                        }
                    } else {
                        if (!signaled(cancel_event_.get())) SetEvent(io_error_event_.get());
                        break;
                    }
                }

                if (got < HidReport{}.size()) continue;
                Packet packet{};
                if (!from_hid_report(std::span<const Byte>{rx.data(), got}, packet)) continue;

                std::array<Cid, targets.size()> presses{};
                bool has_presses = false;
                Log log_copy;
                std::function<void(const Packet&)> raw_listener_copy;
                {
                    std::scoped_lock lock(mutex_);
                    if (link_ && link_->lost()) continue;
                    if (pending_address_ && !reply_ &&
                        classify(packet, pending_feature_, pending_address_) != Reply::unrelated) {
                        reply_ = packet;
                        SetEvent(reply_event_.get());
                        continue;
                    }
                    if ((packet[1] & 0x0F) == 0) {
                        if (is_wireless_reconnect(packet, feature_1d4b_)) {
                            SetEvent(reconnected_event_.get());
                            continue;
                        }
                        if (buttons_) {
                            presses = buttons_->update(packet);
                            has_presses = true;
                            log_copy = log_;
                        } else if (raw_listener_) {
                            raw_listener_copy = raw_listener_;
                        }
                    }
                }

                if (has_presses) {
                    for (const auto cid : presses) {
                        if (cid) send_shortcut(cid, log_copy);
                    }
                } else if (raw_listener_copy) {
                    raw_listener_copy(packet);
                }
            }
        } catch (...) {
            if (!signaled(cancel_event_.get())) SetEvent(io_error_event_.get());
        }
    }

    UniqueHandle device_;
    std::shared_ptr<Link> link_;
    std::wstring path_;
    UniqueHandle cancel_event_;
    UniqueHandle io_error_event_;
    UniqueHandle reconnected_event_;
    UniqueHandle reply_event_;
    UniqueHandle write_event_;
    std::mutex mutex_;
    Byte pending_feature_{};
    Byte pending_address_{};
    Byte feature_1d4b_{};
    std::optional<Packet> reply_;
    std::optional<Buttons> buttons_;
    Log log_;
    std::function<void(const Packet&)> raw_listener_;
    Byte software_id_{0x0D};
    std::thread reader_thread_;
};

std::unique_ptr<HidTransport> connect_device(
    MonitorState* monitor,
    std::unordered_map<std::wstring, DeviceCache>* cache,
    bool* candidate_online = nullptr) {
    // Fast path: reopen cached HID++ COL03 path directly (zero CM enumeration).
    if (monitor && cache) {
        for (auto& [address, entry] : *cache) {
            if (entry.path.empty()) continue;
            auto link = monitor->acquire(address);
            if (!link) continue;
            if (candidate_online) *candidate_online = true;
            auto device = open_hid_overlapped(entry.path);
            if (!device || link->lost()) {
                entry.path.clear();
                continue;
            }
            return std::make_unique<HidTransport>(std::move(device), std::move(link), entry.path);
        }
    }

    for (const auto& endpoint : find_hidpp_endpoints()) {
        auto link = monitor ? monitor->acquire(endpoint.address) : nullptr;
        if (monitor && !link) continue;
        if (candidate_online) *candidate_online = true;
        auto device = open_hid_overlapped(endpoint.path);
        if (!device || (link && link->lost())) continue;
        if (cache && !endpoint.address.empty()) {
            (*cache)[endpoint.address].path = endpoint.path;
        }
        return std::make_unique<HidTransport>(std::move(device), std::move(link), endpoint.path);
    }
    return {};
}

struct FeatureInfo {
    Byte hidpp_major{};
    Byte hidpp_minor{};
    Byte feature_1b04{};
    Byte feature_version{};
    Byte feature_1d4b{};
};

FeatureInfo read_feature(HidTransport& transport) {
    const auto challenge = static_cast<Byte>(1 + (GetTickCount64() & 0x7F));
    const auto ping = transport.transact(0, 1, {0, 0, challenge}, reply_ms_cold);
    if (ping[2] < 2 || ping[4] != challenge) throw TransportError("Invalid HID++ root ping.");
    const auto f1b04 = transport.transact(0, 0, {0x1B, 0x04}, reply_ms_cold);
    if (!f1b04[2]) throw TransportError("HID++ feature 0x1B04 was not found.");
    Byte f1d4b_index{};
    try {
        const auto f1d4b = transport.transact(0, 0, {0x1D, 0x4B}, reply_ms_fast);
        f1d4b_index = f1d4b[2];
    } catch (const TransportError&) {
        // Optional feature.
    }
    return FeatureInfo{ping[2], ping[3], f1b04[2], f1b04[4], f1d4b_index};
}

Reporting read_reporting(HidTransport& transport, Byte feature, Cid cid, DWORD timeout_ms) {
    const auto response = transport.transact(
        feature, 2, {static_cast<Byte>(cid >> 8), static_cast<Byte>(cid & 0xFF)}, timeout_ms);
    const auto state = reporting(response);
    if (state.cid != cid) throw TransportError(std::format("Invalid reporting response for CID 0x{:04X}.", cid));
    return state;
}

Snapshot read_snapshot(HidTransport& transport, Byte feature) {
    Snapshot snapshot{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        snapshot[i] = read_reporting(transport, feature, targets[i], reply_ms_cold);
    }
    return snapshot;
}

void set_divert(HidTransport& transport, Byte feature, Reporting baseline, bool enabled,
                bool verify_readback, DWORD timeout_ms) {
    const auto params = set_reporting_params(baseline.cid, enabled);
    transport.transact(feature, 3, params, timeout_ms);
    if (verify_readback) {
        const auto state = read_reporting(transport, feature, baseline.cid, timeout_ms);
        if (state.flags != baseline.with_divert(enabled) || state.remap != baseline.remap) {
            throw TransportError(std::format("Unexpected reporting state for CID 0x{:04X}.", baseline.cid));
        }
    }
}

void arm_all(HidTransport& transport, Byte feature, ReportingPlan& plan, HANDLE stop,
             bool verify_readback, DWORD timeout_ms) {
    while (plan.has_unarmed() && !signaled(stop) && !transport.lost()) {
        set_divert(transport, feature, plan.next_to_arm(), true, verify_readback, timeout_ms);
    }
}

void mapped_session(HidTransport& transport, Monitor& monitor, DeviceCache& cache,
                    HANDLE stop, HANDLE active, const Log& log) {
    const auto t0 = GetTickCount64();
    std::optional<ReportingPlan> plan;
    Byte feature{};
    bool used_fast_path = false;
    std::exception_ptr failure;

    try {
        const bool is_reconnect = cache.has_feature && cache.has_baseline;
        if (is_reconnect) {
            feature = cache.feature_1b04;
            transport.set_wireless_status_feature(cache.feature_1d4b);
            plan.emplace(cache.baseline);
            transport.set_button_handler(feature, log);
            arm_all(transport, feature, *plan, stop, /*verify_readback=*/false, reply_ms_fast);
            used_fast_path = true;
        } else {
            const auto info = read_feature(transport);
            feature = info.feature_1b04;
            cache.feature_1b04 = info.feature_1b04;
            cache.feature_1d4b = info.feature_1d4b;
            cache.hidpp_major = info.hidpp_major;
            cache.hidpp_minor = info.hidpp_minor;
            cache.feature_version = info.feature_version;
            cache.has_feature = true;
            transport.set_wireless_status_feature(cache.feature_1d4b);

            if (!cache.has_baseline) {
                cache.baseline = read_snapshot(transport, feature);
                cache.has_baseline = true;
            }
            plan.emplace(cache.baseline);
            transport.set_button_handler(feature, log);
            arm_all(transport, feature, *plan, stop, /*verify_readback=*/true, reply_ms_cold);
        }

        if (!signaled(stop) && !transport.lost()) {
            const auto elapsed_ms = GetTickCount64() - t0;
            const char* wake_via = transport.link()->woke_by_raw ? "raw" : "aep";
            monitor.set_raw_wake(false);
            SetEvent(active);
            if (used_fast_path) {
                log(std::format("Active (hid/fast/{}, {} ms): Forward=Ctrl+C, Back=Ctrl+V, Thumb=Print Screen.",
                    wake_via, elapsed_ms));
            } else {
                log(std::format("Active (hid/cold/{}, {} ms, HID++ {}.{}, 0x1B04@0x{:02X} v{}): Forward=Ctrl+C, Back=Ctrl+V, Thumb=Print Screen.",
                    wake_via, elapsed_ms, cache.hidpp_major, cache.hidpp_minor, cache.feature_1b04, cache.feature_version));
            }

            auto& mon_state = monitor.state();
            while (!signaled(stop) && !transport.lost()) {
                const bool confirmed = transport.link()->aep_confirmed.load(std::memory_order_acquire);
                const DWORD wait_ms = confirmed ? INFINITE : waking_verify_ms;
                const std::array handles{
                    stop,
                    transport.lost_event(),
                    transport.io_error_event(),
                    mon_state.resume_event.get(),
                    transport.reconnected_event(),
                };
                const auto wait_res = wait_any(handles, wait_ms);

                if (wait_res == WAIT_OBJECT_0 ||
                    wait_res == WAIT_OBJECT_0 + 1 ||
                    wait_res == WAIT_OBJECT_0 + 2) {
                    break;
                }

                if (wait_res == WAIT_OBJECT_0 + 3) {
                    // Lid open, display on, Modern Standby resume, or session unlock:
                    // coalesce back-to-back events briefly, then re-arm directly over kernel HID (~66 ms).
                    wait_any(std::array{stop, transport.lost_event(), transport.io_error_event()}, resume_settle_ms);
                    ResetEvent(mon_state.resume_event.get());
                    if (signaled(stop) || transport.lost()) break;
                    try {
                        const auto rt0 = GetTickCount64();
                        ReportingPlan rearm_plan(cache.baseline);
                        transport.set_button_handler(feature, log);
                        arm_all(transport, feature, rearm_plan, stop, /*verify_readback=*/true, reply_ms_fast);
                        log(std::format("Rearmed after lid/resume/unlock ({} ms).", GetTickCount64() - rt0));
                    } catch (const TransportError& ex) {
                        if (!transport.lost()) {
                            log(std::format("Rearm after resume failed ({}). Reopening HID handle.", ex.what()));
                        }
                        break;
                    }
                    continue;
                }

                if (wait_res == WAIT_OBJECT_0 + 4) {
                    ResetEvent(transport.reconnected_event());
                    if (signaled(stop) || transport.lost()) break;
                    try {
                        const auto rt0 = GetTickCount64();
                        ReportingPlan rearm_plan(cache.baseline);
                        transport.set_button_handler(feature, log);
                        arm_all(transport, feature, rearm_plan, stop, /*verify_readback=*/false, reply_ms_fast);
                        log(std::format("Rearmed after 0x1D4B wireless reconnect ({} ms).", GetTickCount64() - rt0));
                    } catch (const TransportError& ex) {
                        if (!transport.lost()) {
                            log(std::format("Rearm after 0x1D4B failed ({}). Reopening HID handle.", ex.what()));
                        }
                        break;
                    }
                    continue;
                }

                // Timeout on unconfirmed Raw Input wake: verify divert is live.
                if (signaled(stop) || transport.lost()) break;
                try {
                    const auto check = read_reporting(transport, feature, back, reply_ms_fast);
                    if (!check.diverted()) {
                        ReportingPlan rearm_plan(cache.baseline);
                        transport.set_button_handler(feature, log);
                        arm_all(transport, feature, rearm_plan, stop, /*verify_readback=*/true, reply_ms_fast);
                        log("M720 divert cleared; rearmed over HID.");
                    }
                    if (!confirmed && mon_state.is_address_online(transport.link()->address)) {
                        transport.link()->aep_confirmed.store(true, std::memory_order_release);
                    }
                } catch (const TransportError& ex) {
                    if (!transport.lost()) {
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

    if (signaled(stop) && !transport.lost()) {
        bool restore_failed = false;
        while (plan && plan->has_to_restore() && !transport.lost()) {
            const auto state = plan->next_to_restore();
            try {
                set_divert(transport, feature, state, state.diverted(), /*verify_readback=*/true, reply_ms_cold);
            } catch (const TransportError& ex) {
                if (transport.lost()) break;
                restore_failed = true;
                log(std::format("Could not restore CID 0x{:04X}: {}", state.cid, ex.what()));
            }
        }
        if (restore_failed) throw RestoreError("HID++ reporting restoration was incomplete.");
    }

    if (failure && !transport.lost() && !signaled(stop)) std::rethrow_exception(failure);
}

} // namespace

void run_mapper(HANDLE stop, HANDLE active, HANDLE waiting, const Log& log) {
    log("Waiting for the M720 over Bluetooth HID (0xFF43).");
    std::unordered_map<std::wstring, DeviceCache> cache;

    while (!signaled(stop)) {
        try {
            Monitor monitor(stop);
            auto& state = monitor.state();
            std::string last_error;
            RetryBackoff backoff;
            unsigned waking_failures = 0;

            while (!signaled(stop) && !state.is_stopped()) {
                if (signaled(state.resume_event.get())) {
                    ResetEvent(state.resume_event.get());
                }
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
                        state.clear_waking(address);
                        last_error.clear();
                        continue;
                    }
                } catch (const RestoreError&) {
                    if (signaled(stop)) throw;
                    log("M720 restore warning during reconnect. Continuing.");
                } catch (const TransportError& ex) {
                    if (signaled(stop)) break;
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
    log("M720 HID++ over HOGP diagnostic (read-only).");
    const auto endpoints = find_hidpp_endpoints();
    if (endpoints.empty()) throw TransportError("M720 HID++ collection (PID B015, UsagePage 0xFF43) was not found.");
    for (const auto& ep : endpoints) {
        log(std::format(
            "HID++ endpoint found: UP=0x{:04X}, Usage=0x{:04X}, in={}B, out={}B.",
            ep.usage_page, ep.usage, ep.input_len, ep.output_len));
        auto device = open_hid_overlapped(ep.path);
        if (!device) {
            log(std::format("  Open failed (Win32 error {}).", GetLastError()));
            continue;
        }
        HidTransport transport(std::move(device), nullptr, ep.path);
        const auto info = read_feature(transport);
        log(std::format("  HID++ {}.{}, 0x1B04@0x{:02X} v{}, 0x1D4B@0x{:02X}",
            info.hidpp_major, info.hidpp_minor, info.feature_1b04, info.feature_version, info.feature_1d4b));
        for (const auto& state : read_snapshot(transport, info.feature_1b04)) {
            log(std::format("  CID 0x{:04X}: flags=0x{:02X}, remap=0x{:04X}", state.cid, state.flags, state.remap));
        }
    }
}

void probe(const Log& log) {
    auto transport = connect_device(nullptr, nullptr);
    if (!transport) throw TransportError("M720 HID++ collection (PID B015, UsagePage 0xFF43) was not found.");
    const auto info = read_feature(*transport);
    log(std::format("HID++ {}.{}", info.hidpp_major, info.hidpp_minor));
    log(std::format("0x1B04: index 0x{:02X}, version {}", info.feature_1b04, info.feature_version));
    for (const auto& state : read_snapshot(*transport, info.feature_1b04)) {
        log(std::format("CID 0x{:04X}: flags=0x{:02X}, remap=0x{:04X}", state.cid, state.flags, state.remap));
    }
}

void listen(std::chrono::seconds duration, const Log& log) {
    auto transport = connect_device(nullptr, nullptr);
    if (!transport) throw TransportError("M720 HID++ collection (PID B015, UsagePage 0xFF43) was not found.");
    const auto info = read_feature(*transport);
    log(std::format("HID++ {}.{}", info.hidpp_major, info.hidpp_minor));
    log(std::format("0x1B04: index 0x{:02X}, version {}", info.feature_1b04, info.feature_version));
    for (const auto& state : read_snapshot(*transport, info.feature_1b04)) {
        log(std::format("CID 0x{:04X}: flags=0x{:02X}, remap=0x{:04X}", state.cid, state.flags, state.remap));
    }
    transport->set_raw_listener([buttons = Buttons(info.feature_1b04), &log](const Packet& packet) mutable {
        for (const auto cid : buttons.update(packet)) {
            if (cid) log(std::format("Pressed CID 0x{:04X}", cid));
        }
    });
    log(std::format("Listening for {} seconds on HID++ (0xFF43). Only already-diverted buttons can appear.", duration.count()));
    Sleep(static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()));
    transport->clear_handlers();
}

} // namespace m720
