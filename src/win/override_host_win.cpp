// Windows side of the VBIOS override: display adapters via SetupAPI, values
// in the adapter's driver key, privileges, boot identity, backup files.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <devguid.h>
#include <setupapi.h>
#include <shlobj.h>

#include "override_host_win.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace nvtune {

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) throw std::runtime_error("invalid UTF-8 text");
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string winError(const char* what, DWORD code) {
    return std::string(what) + " failed (Win32 error " + std::to_string(code) + ")";
}

// Only "{4d36e968-e325-11ce-bfc1-08002be10318}\NNNN" is accepted as a driver key.
std::wstring classKeyPath(const std::string& driverKey) {
    static const std::string kGuid = "{4d36e968-e325-11ce-bfc1-08002be10318}\\";
    std::string l = driverKey;
    for (auto& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    bool ok = l.size() == kGuid.size() + 4 && l.compare(0, kGuid.size(), kGuid) == 0;
    for (size_t i = kGuid.size(); ok && i < l.size(); ++i) ok = std::isdigit(static_cast<unsigned char>(l[i])) != 0;
    if (!ok) throw std::runtime_error("unexpected driver key '" + driverKey + "'");
    return L"SYSTEM\\CurrentControlSet\\Control\\Class\\" + widen(driverKey);
}

class Key {
public:
    Key(const std::string& driverKey, REGSAM access) {
        LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, classKeyPath(driverKey).c_str(), 0, access, &h_);
        if (st != ERROR_SUCCESS) {
            h_ = nullptr;
            throw std::runtime_error(winError("RegOpenKeyEx(driver key)", static_cast<DWORD>(st)));
        }
    }
    ~Key() {
        if (h_) RegCloseKey(h_);
    }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    HKEY get() const { return h_; }

private:
    HKEY h_ = nullptr;
};

std::optional<std::wstring> deviceStringProperty(HDEVINFO set, SP_DEVINFO_DATA& d, DWORD prop, bool multi,
                                                 std::vector<std::string>* multiOut) {
    DWORD type = 0, needed = 0;
    SetupDiGetDeviceRegistryPropertyW(set, &d, prop, &type, nullptr, 0, &needed);
    if (needed == 0) return std::nullopt;
    std::vector<wchar_t> buf(needed / sizeof(wchar_t) + 2, L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(set, &d, prop, &type, reinterpret_cast<BYTE*>(buf.data()),
                                           static_cast<DWORD>(buf.size() * sizeof(wchar_t)), &needed))
        return std::nullopt;
    if (multi && multiOut) {
        for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) multiOut->push_back(narrow(p));
    }
    return std::wstring(buf.data());
}

class WindowsOverrideHost : public IOverrideHost {
public:
    std::string name() const override { return "windows"; }

    std::vector<DisplayAdapter> findAdapters(bool includeAbsent) override {
        std::vector<DisplayAdapter> present = enumerate(DIGCF_PRESENT);
        if (!includeAbsent) return present;
        std::vector<DisplayAdapter> all = enumerate(0);
        for (auto& a : all) {
            a.present = false;
            for (const auto& p : present)
                if (p.instanceId == a.instanceId) a.present = true;
        }
        return all;
    }

    std::vector<std::string> listValueNames(const DisplayAdapter& a) override {
        Key k(a.driverKey, KEY_QUERY_VALUE);
        DWORD count = 0, maxName = 0;
        LSTATUS st = RegQueryInfoKeyW(k.get(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &count, &maxName,
                                      nullptr, nullptr, nullptr);
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegQueryInfoKey", static_cast<DWORD>(st)));
        std::vector<std::string> out;
        std::vector<wchar_t> buf(maxName + 2);
        for (DWORD i = 0; i < count; ++i) {
            DWORD len = static_cast<DWORD>(buf.size());
            st = RegEnumValueW(k.get(), i, buf.data(), &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS) break;
            if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegEnumValue", static_cast<DWORD>(st)));
            out.push_back(narrow(std::wstring(buf.data(), len)));
        }
        return out;
    }

    std::optional<RegValue> readValue(const DisplayAdapter& a, const std::string& name) override {
        Key k(a.driverKey, KEY_QUERY_VALUE);
        const std::wstring wname = widen(name);
        DWORD type = 0, size = 0;
        LSTATUS st = RegQueryValueExW(k.get(), wname.c_str(), nullptr, &type, nullptr, &size);
        if (st == ERROR_FILE_NOT_FOUND) return std::nullopt;
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegQueryValueEx", static_cast<DWORD>(st)));
        std::vector<uint8_t> data(size);
        st = RegQueryValueExW(k.get(), wname.c_str(), nullptr, &type, data.data(), &size);
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegQueryValueEx", static_cast<DWORD>(st)));
        data.resize(size);
        RegValue v;
        v.type = type;
        if (type == REG_SZ) {
            std::wstring w(reinterpret_cast<const wchar_t*>(data.data()), data.size() / sizeof(wchar_t));
            while (!w.empty() && w.back() == L'\0') w.pop_back();
            std::string s = narrow(w);
            v.data.assign(s.begin(), s.end());
        } else {
            v.data = std::move(data);
        }
        return v;
    }

    void setValue(const DisplayAdapter& a, const std::string& name, const RegValue& v) override {
        if (v.type != REG_SZ && v.type != REG_BINARY && v.type != REG_DWORD)
            throw std::runtime_error("unsupported registry value type");
        Key k(a.driverKey, KEY_SET_VALUE | KEY_QUERY_VALUE);
        std::vector<uint8_t> raw;
        if (v.type == REG_SZ) {
            std::wstring w = widen(std::string(v.data.begin(), v.data.end()));
            w.push_back(L'\0');
            raw.assign(reinterpret_cast<const uint8_t*>(w.data()),
                       reinterpret_cast<const uint8_t*>(w.data()) + w.size() * sizeof(wchar_t));
        } else {
            raw = v.data;
        }
        LSTATUS st = RegSetValueExW(k.get(), widen(name).c_str(), 0, v.type, raw.data(), static_cast<DWORD>(raw.size()));
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegSetValueEx", static_cast<DWORD>(st)));
        st = RegFlushKey(k.get());
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegFlushKey", static_cast<DWORD>(st)));
    }

    bool deleteValue(const DisplayAdapter& a, const std::string& name) override {
        Key k(a.driverKey, KEY_SET_VALUE | KEY_QUERY_VALUE);
        LSTATUS st = RegDeleteValueW(k.get(), widen(name).c_str());
        if (st == ERROR_FILE_NOT_FOUND) return false;
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegDeleteValue", static_cast<DWORD>(st)));
        st = RegFlushKey(k.get());
        if (st != ERROR_SUCCESS) throw std::runtime_error(winError("RegFlushKey", static_cast<DWORD>(st)));
        return true;
    }

    bool isElevated() override {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof elev, &len);
        CloseHandle(token);
        return ok && elev.TokenIsElevated != 0;
    }

    std::optional<uint32_t> bootId() override {
        DWORD v = 0, size = sizeof v;
        LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE,
                                  L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters",
                                  L"BootId", RRF_RT_REG_DWORD, nullptr, &v, &size);
        if (st != ERROR_SUCCESS) return std::nullopt;
        return v;
    }

    int64_t bootTimeUnix() override {
        return static_cast<int64_t>(std::time(nullptr)) - static_cast<int64_t>(GetTickCount64() / 1000);
    }

    int64_t nowUnix() override { return static_cast<int64_t>(std::time(nullptr)); }

    std::string backupRoot() override {
        PWSTR p = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &p)))
            throw std::runtime_error("cannot locate %ProgramData%");
        std::wstring w(p);
        CoTaskMemFree(p);
        return narrow(w) + "\\nvtune\\override";
    }

    void writeFile(const std::string& path, const std::vector<uint8_t>& data) override {
        const std::filesystem::path fp(widen(path));
        if (fp.has_parent_path()) std::filesystem::create_directories(fp.parent_path());
        HANDLE h = CreateFileW(fp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) throw std::runtime_error(winError("CreateFile", GetLastError()));
        size_t done = 0;
        bool ok = true;
        while (ok && done < data.size()) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 20)), wrote = 0;
            ok = WriteFile(h, data.data() + done, chunk, &wrote, nullptr) && wrote == chunk;
            done += wrote;
        }
        const DWORD err = GetLastError();
        ok = FlushFileBuffers(h) && ok;
        CloseHandle(h);
        if (!ok) throw std::runtime_error(winError("WriteFile", err));
    }

    std::vector<uint8_t> readFile(const std::string& path, size_t maxBytes) override {
        HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) throw std::runtime_error(winError("CreateFile", GetLastError()));
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > maxBytes) {
            CloseHandle(h);
            throw std::runtime_error("file is larger than " + std::to_string(maxBytes) + " bytes");
        }
        std::vector<uint8_t> data(static_cast<size_t>(size.QuadPart));
        size_t done = 0;
        bool ok = true;
        while (ok && done < data.size()) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 20)), got = 0;
            ok = ReadFile(h, data.data() + done, chunk, &got, nullptr) && got == chunk;
            done += got;
        }
        CloseHandle(h);
        if (!ok) throw std::runtime_error("ReadFile failed");
        return data;
    }

    std::string joinPath(const std::string& dir, const std::string& n) const override {
        if (dir.empty()) return n;
        const char last = dir.back();
        return (last == '\\' || last == '/') ? dir + n : dir + "\\" + n;
    }

private:
    static std::vector<DisplayAdapter> enumerate(DWORD flags) {
        HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, flags);
        if (set == INVALID_HANDLE_VALUE) throw std::runtime_error(winError("SetupDiGetClassDevs", GetLastError()));
        std::vector<DisplayAdapter> out;
        for (DWORD i = 0;; ++i) {
            SP_DEVINFO_DATA d{};
            d.cbSize = sizeof d;
            if (!SetupDiEnumDeviceInfo(set, i, &d)) break;
            DisplayAdapter a;
            wchar_t id[512] = {};
            if (SetupDiGetDeviceInstanceIdW(set, &d, id, 512, nullptr)) a.instanceId = narrow(id);
            deviceStringProperty(set, d, SPDRP_HARDWAREID, true, &a.hardwareIds);
            if (auto drv = deviceStringProperty(set, d, SPDRP_DRIVER, false, nullptr)) a.driverKey = narrow(*drv);
            DWORD type = 0, bus = 0;
            if (SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_BUSNUMBER, &type, reinterpret_cast<BYTE*>(&bus),
                                                  sizeof bus, nullptr))
                a.busNumber = bus;
            out.push_back(a);
        }
        SetupDiDestroyDeviceInfoList(set);
        return out;
    }
};

}  // namespace

std::shared_ptr<IOverrideHost> makeWindowsOverrideHost() { return std::make_shared<WindowsOverrideHost>(); }

}  // namespace nvtune
