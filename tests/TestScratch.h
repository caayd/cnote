// Per-invocation scratch paths for the test suite.
//
// Tests must never share a fixed path under the system temp directory: CTest
// runs tests in parallel, and a developer may have several worktrees on one
// machine, so two runs of the same test can be live at once and would otherwise
// delete or rewrite each other's fixtures.  Every test that needs files builds
// them below a path from UniqueScratchPath instead.
//
// The name combines the process id (unique among the concurrent processes) with
// a steady-clock stamp and a per-process call counter (so a recycled pid or
// several calls inside one process still get distinct paths).

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace cnote::test {

inline std::filesystem::path UniqueScratchPath(std::string_view prefix) {
#if defined(_WIN32)
    const long processId = static_cast<long>(_getpid());
#else
    const long processId = static_cast<long>(getpid());
#endif
    static std::atomic<unsigned long long> callCounter { 0ULL };
    const unsigned long long call = callCounter.fetch_add(1ULL, std::memory_order_relaxed);
    const auto stamp = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());

    std::string name(prefix);
    name += '-';
    name += std::to_string(processId);
    name += '-';
    name += std::to_string(stamp);
    name += '-';
    name += std::to_string(call);
    return std::filesystem::temp_directory_path() / name;
}

}  // namespace cnote::test
