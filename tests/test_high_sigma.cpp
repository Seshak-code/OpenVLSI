// test_high_sigma: sim::highSigma on failures whose probability is known: one direction among many variables, a curved value, both sides of a spec, two and three
// separate ways to fail, a common failure, and none at all. Each is estimated from many seeds: it must be right on average, and its interval must hold the truth.
#include "sim/high_sigma.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}
static double tail(double z) { return 0.5 * std::erfc(z / std::sqrt(2.0)); }

int main() {
    using Point = std::vector<double>;
    struct Case { const char* name; int d; double least, most, truth; std::function<double(const Point&)> value; };
    const auto along = [](int k) { return [k](const Point& x) { double s = 0; for (int j = 0; j < k; ++j) s += x[(size_t)j]; return s / std::sqrt(double(k)); }; };
    const auto a5 = along(5), a30 = along(30), a4 = along(4);
    double curved = 0;  // x0 + 0.15 x1^2 + 0.3 x2 past 5: over x1 by quadrature
    for (double y = -9; y < 9; y += 0.001) curved += 0.001 * std::exp(-y * y / 2) / std::sqrt(2 * M_PI) * tail((5 - 0.15 * y * y) / std::sqrt(1 + 0.09));
    const std::vector<Case> cases = {
        {"4.5 sigma, 5 of 20 variables", 20, -INFINITY, 4.5, tail(4.5), a5},
        {"6 sigma, 5 of 20", 20, -INFINITY, 6, tail(6), a5},
        {"5 sigma, 30 of 400", 400, -INFINITY, 5, tail(5), a30},
        {"an exponential at 4.5", 10, -INFINITY, std::exp(0.4 * 4.5), tail(4.5), [](const Point& x) { return std::exp(0.4 * (0.8 * x[0] + 0.6 * x[1])); }},
        {"a curved limit", 8, -INFINITY, 5, curved, [](const Point& x) { return x[0] + 0.15 * x[1] * x[1] + 0.3 * x[2]; }},
        {"both sides of a spec, 4 and 5", 12, -4, 5, tail(4) + tail(5), a4},
        {"either of two", 6, -INFINITY, 4.5, 1 - std::pow(1 - tail(4.5), 2), [](const Point& x) { return std::max(x[0], x[1]); }},
        {"any of three, one with no value", 9, -INFINITY, 4.5, 1 - std::pow(1 - tail(4.5), 3), [](const Point& x) { return x[2] > 4.5 ? NAN : std::max(x[0], x[1]); }},
        {"farther than 5 either way", 6, 0, 5, 2 * tail(5), [](const Point& x) { return std::abs(x[0]); }},
        {"a common failure, 2 sigma", 10, -INFINITY, 2, tail(2), a5}};
    for (const Case& c : cases) {
        double mean = 0, least = INFINITY, most = 0;
        int held = 0, runs = 0;
        constexpr int kTimes = 40;
        for (int t = 1; t <= kTimes; ++t) {
            sim::HighSigmaOptions o;
            o.seed = unsigned(t);
            const sim::HighSigma h = sim::highSigma(c.d, c.least, c.most, [&](const std::vector<Point>& xs) { std::vector<double> v; for (const auto& x : xs) v.push_back(c.value(x)); return v; }, o);
            const double r = h.probability / c.truth;
            mean += r / kTimes, least = std::min(least, r), most = std::max(most, r), held += h.low <= c.truth && c.truth <= h.high, runs += h.runs / kTimes;
        }
        char text[300];
        std::snprintf(text, sizeof text, "%s: %.2e; estimated %.2f of it on average (%.2f to %.2f), its interval right %d times of %d, %d runs", c.name, c.truth, mean, least, most, held, kTimes, runs);
        check(std::abs(mean - 1) < 0.08 && least > 0.5 && most < 2 && held >= 34, text);
    }
    const auto refused = [](int d, double most, const std::function<double(const Point&)>& f) {
        try {
            sim::highSigma(d, -INFINITY, most, [&](const std::vector<Point>& xs) { std::vector<double> v; for (const auto& x : xs) v.push_back(f(x)); return v; }, {});
            return std::string();
        } catch (const std::exception& e) { return std::string(e.what()); }
    };
    check(refused(3, 1, [](const Point&) { return 0.0; }).find("no failing point") != std::string::npos && refused(0, 1, a4).find("no random") != std::string::npos, "nothing that fails, and nothing random, are said to be so");
    check(std::abs(sim::normalQuantile(0.975) - 1.959964) < 1e-6 && std::abs(sim::normalQuantile(tail(6)) + 6) < 1e-9, "the normal quantile");
    std::printf("%s\n", g_fail ? "FAILED" : "OK");
    return g_fail;
}
