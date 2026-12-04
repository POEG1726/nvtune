// nvtune entry point: converts the UTF-16 command line to UTF-8, runs the
// command, and prints exactly one line of JSON to stdout.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/app.h"
#include "mock/mock_backend.h"
#include "mock/mock_override_host.h"
#include "win/override_host_win.h"
#include "win/real_backend.h"

static std::string toUtf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

int wmain(int argc, wchar_t** argv) {
    // Restrict every later DLL load (including dependencies of nvml.dll /
    // nvapi64.dll) to the system directory.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(toUtf8(argv[i]));

    nvtune::AppResult r = nvtune::runApp(
        args,
        [](bool mock) -> std::shared_ptr<nvtune::IGpuBackend> {
            if (mock) return std::make_shared<nvtune::MockBackend>();
            return nvtune::makeRealBackend();
        },
        // --mock never touches the real registry or files: in-memory host.
        [](bool mock) -> std::shared_ptr<nvtune::IOverrideHost> {
            if (mock) return std::make_shared<nvtune::MockOverrideHost>();
            return nvtune::makeWindowsOverrideHost();
        });

    std::fwrite(r.output.data(), 1, r.output.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    return r.exitCode;
}
