// Pacing math and statistics of the --profile report (no GPU needed).
#include "check.hpp"
#include "profile.hpp"

using namespace nxrt::nvn;
using ms = std::chrono::milliseconds;
using Clock = PresentPacer::Clock;

int main() {
    // percentile: nearest rank, 10 samples 1..10 -> p50 = 5, p90 = 9, p99 = 10, p0 = 1 (hand computed: ceil(q * n))
    std::vector<double> v{9, 1, 10, 3, 7, 5, 2, 8, 4, 6};
    CHECK_EQ(percentile(v, 0.5), 5.0); CHECK_EQ(percentile(v, 0.9), 9.0); CHECK_EQ(percentile(v, 0.99), 10.0); CHECK_EQ(percentile(v, 0.0), 1.0);
    std::vector<double> none; CHECK_EQ(percentile(none, 0.5), 0.0);
    SampleStats s = summarize(v);
    CHECK_EQ(s.n, 10u); CHECK_EQ(s.mean, 5.5); CHECK_EQ(s.max, 10.0);

    // Pacer at 60 Hz: refresh 16 ms for easy numbers. Interval 2 frames arriving early are spaced 32 ms apart.
    const auto t0 = Clock::now(); const auto period = ms(16);
    PresentPacer p(t0);
    CHECK(p.show_at(t0, 2, period) == t0);                          // first frame at once, schedule moves to t0 + 32
    CHECK(p.show_at(t0 + ms(5), 2, period) == t0 + ms(32));         // early frame waits for the schedule; next = +64
    CHECK(p.show_at(t0 + ms(40), 1, period) == t0 + ms(64));        // still early (40 < 64); interval 1 -> next = 80
    CHECK(p.show_at(t0 + ms(70), 1, period) == t0 + ms(80));
    // A late frame is shown on arrival and does not make the following ones catch up: next = arrival + period*interval
    CHECK(p.show_at(t0 + ms(200), 1, period) == t0 + ms(200));      // next = 216
    CHECK(p.show_at(t0 + ms(201), 1, period) == t0 + ms(216));
    // Interval 0 never waits and leaves the schedule alone (next stays 232)
    CHECK(p.show_at(t0 + ms(202), 0, period) == t0 + ms(202));
    CHECK(p.show_at(t0 + ms(203), 1, period) == t0 + ms(232));

    // Profiler: two frames at interval 2 and one at 1 in the window -> histogram counts, mean of an accumulated phase
    Profiler pr(1000.0);
    for (int i = 0; i < 3; i++) {
        pr.add(Phase::Exec, ms(10 * (i + 1)));
        pr.count(Counter::Draws, 100);
        pr.guest_present(i == 2 ? 1 : 2);
        pr.frame_done(uint64_t(i));
    }
    std::string r = pr.report();
    CHECK(r.find("frames 0..2: 3 presented") != std::string::npos);
    CHECK(r.find("1: 1 2: 2") != std::string::npos);
    CHECK(r.find("draws 100.0") != std::string::npos);
    size_t e = r.find("exec (all lists)");
    CHECK(e != std::string::npos && r.find("mean   20.00", e) == e + 27);                               // (10 + 20 + 30) / 3, printed after the 26-column name
    CHECK(r.find("max   30.00", e) != std::string::npos);
    CHECK(pr.report().empty());                                       // the window was cleared
    TEST_MAIN_END();
}
