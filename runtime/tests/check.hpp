// Minimal test harness: CHECK/CHECK_EQ abort the test binary with a message on failure.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)
#define CHECK_EQ(a, b) do { auto va_ = (a); auto vb_ = (b); if (!(va_ == vb_)) { \
    std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s  (%llx vs %llx)\n", __FILE__, __LINE__, #a, #b, \
                 (unsigned long long)va_, (unsigned long long)vb_); g_failures++; } } while (0)
#define TEST_MAIN_END() do { if (g_failures) { std::fprintf(stderr, "%d failure(s)\n", g_failures); return 1; } std::puts("ok"); return 0; } while (0)
