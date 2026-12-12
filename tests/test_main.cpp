// Test runner shared by every module's test executable.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>

#include "base/test.hpp"

namespace mn::test {

std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

static int g_failures = 0;

void report_failure(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::fprintf(stderr, "    FAIL %s:%d: %s\n", file, line, what.c_str());
}

}  // namespace mn::test

int main(int argc, char** argv) {
    using namespace mn::test;
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0, failed = 0;
    for (auto& c : registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        ++run;
        int before = g_failures;
        auto t0 = std::chrono::steady_clock::now();
        try {
            c.fn();
        } catch (const RequireFailed&) {
        } catch (const std::exception& e) {
            report_failure(c.file, 0, std::string("uncaught exception: ") + e.what());
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        bool ok = g_failures == before;
        if (!ok) ++failed;
        std::fprintf(stderr, "[%s] %s (%lld ms)\n", ok ? " OK " : "FAIL", c.name, static_cast<long long>(ms));
    }
    std::fprintf(stderr, "\n%d test(s), %d failed\n", run, failed);
    return failed == 0 ? 0 : 1;
}
