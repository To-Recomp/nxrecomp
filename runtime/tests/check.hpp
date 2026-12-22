// Minimal test harness: CHECK/CHECK_EQ record failures and the binary exits non-zero at the end.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>

static int g_failures = 0;
template <class T> std::string check_show(const T& v) {
    if constexpr (std::is_convertible_v<T, std::string>) return "'" + std::string(v) + "'";
    else { char b[32]; std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)v); return b; }
}
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)
#define CHECK_EQ(a, b) do { auto va_ = (a); auto vb_ = (b); if (!(va_ == vb_)) { \
    std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s  (%s vs %s)\n", __FILE__, __LINE__, #a, #b, \
                 check_show(va_).c_str(), check_show(vb_).c_str()); g_failures++; } } while (0)
#define TEST_MAIN_END() do { if (g_failures) { std::fprintf(stderr, "%d failure(s)\n", g_failures); return 1; } std::puts("ok"); return 0; } while (0)
