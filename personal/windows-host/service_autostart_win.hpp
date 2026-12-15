// JerisLink Windows host, H8: whether the JerisLinkHost service starts with
// Windows (design D12, 開機自動啟動). The installer registers the service
// with automatic start; this turns that on (SERVICE_AUTO_START) or off
// (SERVICE_DEMAND_START: the service stays, Windows no longer starts it at
// boot). It never starts or stops the service itself.
//
// Read by anyone; changed with administrator rights only (the SCM's own
// check): JerisLinkHost.exe --autostart on|off|status and the connection
// settings window.
#pragma once

#include <windows.h>

#include <vector>

namespace jlh::autostart {

constexpr wchar_t kServiceName[] = L"JerisLinkHost";

enum class State { no_service, on, off, disabled, unknown };

inline const char* name(State s) {
    switch (s) {
    case State::no_service: return "no_service";
    case State::on: return "on";
    case State::off: return "off";
    case State::disabled: return "disabled";
    case State::unknown: break;
    }
    return "unknown";
}

// The SCM's start type, as the toggle shows it. Boot and system start are
// for drivers; a service never has them.
inline State fromStartType(DWORD startType) {
    switch (startType) {
    case SERVICE_AUTO_START: return State::on;
    case SERVICE_DEMAND_START: return State::off;
    case SERVICE_DISABLED: return State::disabled;
    }
    return State::unknown;
}

namespace detail {
struct ScHandle {
    SC_HANDLE h = nullptr;
    explicit ScHandle(SC_HANDLE v) : h(v) {}
    ScHandle(const ScHandle&) = delete;
    ScHandle& operator=(const ScHandle&) = delete;
    ~ScHandle() {
        if (h) CloseServiceHandle(h);
    }
};
}  // namespace detail

// The service's start type now. *error gets the Win32 error when the
// answer is unknown (0 otherwise).
inline State query(DWORD* error = nullptr) {
    if (error) *error = 0;
    detail::ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm.h) {
        if (error) *error = GetLastError();
        return State::unknown;
    }
    detail::ScHandle svc(OpenServiceW(scm.h, kServiceName, SERVICE_QUERY_CONFIG));
    if (!svc.h) {
        const DWORD e = GetLastError();
        if (e == ERROR_SERVICE_DOES_NOT_EXIST) return State::no_service;
        if (error) *error = e;
        return State::unknown;
    }
    DWORD need = 0;
    if (!QueryServiceConfigW(svc.h, nullptr, 0, &need) && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        if (error) *error = GetLastError();
        return State::unknown;
    }
    std::vector<BYTE> buf(need ? need : sizeof(QUERY_SERVICE_CONFIGW));
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
    if (!QueryServiceConfigW(svc.h, config, DWORD(buf.size()), &need)) {
        if (error) *error = GetLastError();
        return State::unknown;
    }
    return fromStartType(config->dwStartType);
}

// On: automatic start; off: manual. 0, or the Win32 error
// (ERROR_SERVICE_DOES_NOT_EXIST with no service, ERROR_ACCESS_DENIED
// without administrator rights).
inline DWORD set(bool on) {
    detail::ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm.h) return GetLastError();
    detail::ScHandle svc(OpenServiceW(scm.h, kServiceName, SERVICE_CHANGE_CONFIG));
    if (!svc.h) return GetLastError();
    if (!ChangeServiceConfigW(svc.h, SERVICE_NO_CHANGE, on ? SERVICE_AUTO_START : SERVICE_DEMAND_START,
                              SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr))
        return GetLastError();
    return 0;
}

}  // namespace jlh::autostart
