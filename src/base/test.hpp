// Minimal unit-test framework (no external dependency).
//
//   TEST(bencode_roundtrip) {
//       CHECK(x == 1);
//       CHECK_EQ(a, b);
//       REQUIRE(ptr != nullptr);   // aborts this test on failure
//   }
//
// Each module's tests live in tests/<module>/*.cpp and link with tests/test_main.cpp.
// Run a subset with:  monsoon_<module>_tests <substring>
#pragma once

#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace mn::test {

struct Case {
    const char* name;
    const char* file;
    std::function<void()> fn;
};
std::vector<Case>& registry();
struct Registrar {
    Registrar(const char* name, const char* file, std::function<void()> fn) {
        registry().push_back({name, file, std::move(fn)});
    }
};
void report_failure(const char* file, int line, const std::string& what);
struct RequireFailed {};

template <class T>
std::string show(const T& v) {
    if constexpr (requires(std::ostream& o) { o << v; }) {
        std::ostringstream ss;
        ss << v;
        return ss.str();
    } else {
        return "<value>";
    }
}

// A function rather than locals in the macro: temporaries in the arguments (e.g.
// CHECK_EQ(*v.get_int("x"), 42) on a returned optional) live until the comparison is done.
template <class A, class B>
void check_eq(const A& a, const B& b, const char* file, int line, const char* expr) {
    if (!(a == b)) report_failure(file, line, std::string(expr) + ": " + show(a) + " != " + show(b));
}

}  // namespace mn::test

#define MN_TEST_CAT2(a, b) a##b
#define MN_TEST_CAT(a, b) MN_TEST_CAT2(a, b)
#define TEST(name)                                                                     \
    static void MN_TEST_CAT(mn_test_fn_, name)();                                      \
    static ::mn::test::Registrar MN_TEST_CAT(mn_test_reg_, name)(#name, __FILE__,      \
                                                                 &MN_TEST_CAT(mn_test_fn_, name)); \
    static void MN_TEST_CAT(mn_test_fn_, name)()

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) ::mn::test::report_failure(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)
#define CHECK_EQ(a, b) ::mn::test::check_eq((a), (b), __FILE__, __LINE__, "CHECK_EQ(" #a ", " #b ")")
#define REQUIRE(cond)                                                                  \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ::mn::test::report_failure(__FILE__, __LINE__, "REQUIRE(" #cond ")");      \
            throw ::mn::test::RequireFailed{};                                         \
        }                                                                              \
    } while (0)
