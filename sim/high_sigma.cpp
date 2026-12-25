#include "sim/high_sigma.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <random>
#include <stdexcept>

namespace sim {

namespace {
using Point = std::vector<double>;
constexpr double kChance = 2.5;  // a coefficient this many times its error is taken for real: one in eighty that is none passes, and is small
double dot(const Point& a, const Point& b) { return std::inner_product(a.begin(), a.end(), b.begin(), 0.0); }
double length(const Point& a) { return std::sqrt(dot(a, a)); }
Point scaled(Point a, double by) {
    for (double& x : a) x *= by;
    return a;
}
}  // namespace

double normalQuantile(double p) {
    if (!(p > 0 && p < 1)) return p <= 0 ? -INFINITY : INFINITY;
    double lo = -40, hi = 40;
    for (int k = 0; k < 80; ++k) {
        const double m = (lo + hi) / 2;
        (0.5 * std::erfc(-m / std::sqrt(2.0)) < p ? lo : hi) = m;
    }
    return (lo + hi) / 2;
}

HighSigma highSigma(int d, double least, double most, const std::function<std::vector<double>(const std::vector<Point>&)>& measure, const HighSigmaOptions& o) {
    if (d < 1) throw std::invalid_argument("the circuit draws no random number: its models have no variation in this section");
    if (o.samples < 100 || o.pilot < 50) throw std::invalid_argument("at least 100 samples, and 50 in the pilot");
    HighSigma out;
    // ponytail: Box-Muller by hand, as std::normal_distribution's numbers differ between libraries
    std::mt19937_64 gen(o.seed);
    const auto normal = [&] {
        const double u1 = double((gen() >> 11) + 1) * 0x1.0p-53, u2 = double(gen() >> 11) * 0x1.0p-53;
        return std::sqrt(-2 * std::log(u1)) * std::cos(6.283185307179586 * u2);
    };
    const auto cloud = [&](size_t n, double wide) {
        std::vector<Point> xs(n, Point((size_t)d));
        for (auto& x : xs) for (double& v : x) v = wide * normal();
        return xs;
    };
    const auto run = [&](const std::vector<Point>& xs) {
        if (o.cancel && *o.cancel) throw std::runtime_error("stopped");
        out.runs += (int)xs.size();
        return measure(xs);
    };
    const auto fails = [&](double v) { return !(v >= least && v <= most); };
    // Along a direction, eight points at a time: the nearest that fails, to 0.02 sigma; none within `reach`: 0
    const auto along = [&](const Point& u, double reach) {
        double lo = 0, hi = reach;
        bool found = false;
        for (int round = 0; round < 4 && (!round || hi - lo > 0.02); ++round) {
            std::vector<Point> xs;
            for (int k = 1; k <= 8; ++k) xs.push_back(scaled(u, lo + (hi - lo) * k / 8));
            const std::vector<double> v = run(xs);
            const auto first = std::find_if(v.begin(), v.end(), fails);
            if (first == v.end()) break;  // within a round, the far end failed before
            found = true;
            const double a = lo, step = (hi - lo) / 8;
            const long k = first - v.begin();
            lo = a + step * double(k), hi = a + step * double(k + 1);
        }
        return found ? hi : 0.0;
    };

    if (o.say) o.say("ordinary samples");
    const std::vector<Point> xs = cloud((size_t)std::max(o.pilot, std::min(2000, 2 * d)), 1);
    const std::vector<double> ys = run(xs);
    // How the value moves with each variable about a point: fitted one variable at a time, the one that explains most of what is left first, until the rest could be chance
    const auto slopeOf = [&](const std::vector<Point>& at, const std::vector<double>& value, const Point& about) {
        std::vector<size_t> good;
        for (size_t k = 0; k < value.size(); ++k) if (std::isfinite(value[k])) good.push_back(k);
        Point slope((size_t)d, 0.0);
        if (good.size() < 20) return slope;
        const double n = double(good.size());
        std::vector<double> rest, column(good.size() * (size_t)d), squares((size_t)d, 0.0);
        for (const size_t k : good) rest.push_back(value[k]);
        const double mean = std::accumulate(rest.begin(), rest.end(), 0.0) / n;
        for (double& r : rest) r -= mean;
        for (size_t j = 0; j < (size_t)d; ++j)
            for (size_t k = 0; k < good.size(); ++k) {
                const double x = at[good[k]][j] - about[j];
                column[j * good.size() + k] = x, squares[j] += x * x;
            }
        const double first = std::sqrt(dot(rest, rest) / n);
        for (int pass = 0; pass < 20 * d + 200; ++pass) {
            const double left = std::sqrt(dot(rest, rest) / n);
            if (!(left > 1e-3 * first)) break;
            int best = -1;
            double least_ = kChance / std::sqrt(n) * left, by = 0;
            for (int j = 0; j < d; ++j) {
                const double c = std::inner_product(rest.begin(), rest.end(), column.begin() + long((size_t)j * good.size()), 0.0) / squares[(size_t)j];
                if (std::abs(c) > least_) least_ = std::abs(c), best = j, by = c;
            }
            if (best < 0) break;
            slope[(size_t)best] += by;
            for (size_t k = 0; k < good.size(); ++k) rest[k] -= by * column[(size_t)best * good.size() + k];
        }
        return slope;
    };
    std::vector<Point> known;
    {
        const Point slope = slopeOf(xs, ys, Point((size_t)d, 0.0));
        if (const double size = length(slope); size > 0) {
            if (o.say) o.say("the nearest failing point");
            for (const double way : {std::isfinite(least) ? -1.0 : 0.0, std::isfinite(most) ? 1.0 : 0.0})
                if (way != 0)
                    if (const double t = along(scaled(slope, way / size), 12); t > 0) known.push_back(scaled(slope, way / size * t));
        }
    }
    // Other ways to fail: of samples spread wide that do, the one the points known explain least, brought in to where it only just fails; until that finds nothing new
    if (o.say) o.say("other ways to fail");
    std::vector<Point> wide = cloud((size_t)std::max(o.pilot, std::min(2000, 2 * d)), 3);
    {
        const std::vector<double> v = run(wide);
        size_t kept = 0;
        for (size_t k = 0; k < wide.size(); ++k) if (fails(v[k])) wide[kept++] = wide[k];
        wide.resize(kept);
    }
    for (int look = 0, nothing = 0; look < 12 && nothing < 4 && !wide.empty(); ++look) {
        const auto explained = [&](const Point& x) {  // the log of the likeliest known point's density there over the true one's; none: the nearest first
            if (known.empty()) return dot(x, x);
            double best = -INFINITY;
            for (const auto& c : known) best = std::max(best, dot(c, x) - dot(c, c) / 2);
            return best;
        };
        size_t at = 0;
        for (size_t k = 1; k < wide.size(); ++k) if (explained(wide[k]) < explained(wide[at])) at = k;
        Point p = std::move(wide[at]);
        wide.erase(wide.begin() + long(at));
        // Only the variables it takes: the smallest ones to zero, by halves, while it still fails
        std::vector<size_t> order;
        for (size_t j = 0; j < p.size(); ++j) order.push_back(j);
        std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return std::abs(p[x]) < std::abs(p[y]); });
        for (size_t block = std::max<size_t>(1, order.size() / 2);; block = std::max<size_t>(1, block / 2)) {
            for (size_t from = 0; from < order.size();) {
                std::vector<Point> tries;  // each block away, several at once; the first that still fails stands
                std::vector<size_t> starts;
                for (size_t f = from; f < order.size() && tries.size() < 8; f += block) {
                    Point less = p;
                    for (size_t j = f; j < std::min(order.size(), f + block); ++j) less[order[j]] = 0;
                    starts.push_back(f), tries.push_back(std::move(less));
                }
                const std::vector<double> t = run(tries);
                size_t k = 0;
                while (k < t.size() && (!fails(t[k]) || !(length(tries[k]) > 0))) ++k;
                if (k == t.size()) { from = starts.back() + block; continue; }
                p = tries[k];
                order.erase(order.begin() + long(starts[k]), order.begin() + long(std::min(order.size(), starts[k] + block)));
                from = starts[k];
            }
            if (block == 1 || (block <= 8 && order.size() > 64)) break;
        }
        const double size = length(p);
        if (const double t = along(scaled(p, 1 / size), size); t > 0) p = scaled(p, t / size);
        const auto near = std::find_if(known.begin(), known.end(), [&](const Point& c) { double q = 0; for (size_t j = 0; j < p.size(); ++j) q += (c[j] - p[j]) * (c[j] - p[j]); return q < 2.25; });
        if (near == known.end()) known.push_back(p), nothing = 0;
        else ++nothing, *near = length(p) < length(*near) ? p : *near;
    }
    if (known.empty()) throw std::runtime_error("no failing point found, " + std::to_string(out.runs) + " runs: none within 12 sigma along how the value moves, none among samples spread three times as wide");

    const auto prune = [&] {  // the ones so much farther than the nearest that they hardly count: under a thousandth as likely
        std::sort(known.begin(), known.end(), [](const Point& x, const Point& y) { return length(x) < length(y); });
        while (known.size() > 1 && dot(known.back(), known.back()) - dot(known.front(), known.front()) > 14) known.pop_back();
    };
    prune();
    // About the points, in equal shares; between rounds each moves to the middle of the failures near it, counted as they are in truth
    double sum = 0, square = 0;
    int n = 0;
    constexpr int kRounds = 4;
    for (int round = 0; round < kRounds; ++round) {
        const bool last = round == kRounds - 1;
        if (o.say) o.say(last ? "counting" : "closing in, round " + std::to_string(round + 1));
        n = std::max(last ? o.samples : o.samples / 3, 40 * (int)known.size());
        std::vector<Point> at = cloud((size_t)n, 1);
        for (size_t k = 0; k < at.size(); ++k) for (size_t j = 0; j < (size_t)d; ++j) at[k][j] += known[k % known.size()][j];
        const std::vector<double> v = run(at);
        sum = square = 0;
        out.failures = 0;
        std::vector<Point> middle(known.size(), Point((size_t)d, 0.0));
        std::vector<double> weight(known.size(), 0.0), squares(known.size(), 0.0);
        // equal shares of n that the number of points does not divide are not quite equal: each point's own part counts
        std::vector<double> share;
        for (size_t c = 0; c < known.size(); ++c) share.push_back(double((size_t)n / known.size() + (c < (size_t)n % known.size())) / n);
        for (size_t k = 0; k < at.size(); ++k) {
            if (!fails(v[k])) continue;
            ++out.failures;
            std::vector<double> part;  // each point's density over the true one
            double all = 0;
            for (size_t c = 0; c < known.size(); ++c) part.push_back(share[c] * std::exp(dot(known[c], at[k]) - dot(known[c], known[c]) / 2)), all += part.back();
            const double w = 1 / all;
            sum += w, square += w * w;
            for (size_t c = 0; c < known.size(); ++c) {
                const double mine = w * part[c] / all;
                weight[c] += mine, squares[c] += mine * mine;
                for (size_t j = 0; j < (size_t)d; ++j) middle[c][j] += mine * at[k][j];
            }
        }
        if (last) break;
        for (size_t c = 0; c < known.size(); ++c) {
            // Two ideas of a nearer failing point: down the value's slope here, and the middle of the failures. The nearest that does fail stands
            std::vector<Point> own, ideas;
            std::vector<double> value;
            for (size_t k = c; k < at.size(); k += known.size()) own.push_back(at[k]), value.push_back(v[k]);
            const Point slope = slopeOf(own, value, known[c]);
            const double way = dot(slope, known[c]);  // the side it fails on: farther out
            if (way != 0) ideas.push_back(scaled(slope, way > 0 ? 1 : -1));
            const double heads = squares[c] > 0 ? weight[c] * weight[c] / squares[c] : 0;  // as many samples of equal weight
            Point next((size_t)d, 0.0);
            for (size_t j = 0; heads >= 8 && j < (size_t)d; ++j)
                if (const double m = middle[c][j] / weight[c]; std::abs(m) > kChance / std::sqrt(heads)) next[j] = m;
            if (length(next) > 0) ideas.push_back(next);
            for (const Point& idea : ideas) {
                const double size = length(idea), here = length(known[c]);
                if (const double t = along(scaled(idea, 1 / size), here); t > 0 && t < here) known[c] = scaled(idea, t / size);
            }
        }
        prune();
    }
    if (!out.failures) throw std::runtime_error("none of the last " + std::to_string(n) + " samples failed, though they lie about failing points: more samples are needed");
    out.probability = sum / n;
    const double error = std::sqrt(std::max(0.0, square / n - out.probability * out.probability) / n) / out.probability;  // relative
    const double spread = std::exp(1.96 * std::min(error, 5.0));
    out.low = out.probability / spread, out.high = std::min(1.0, out.probability * spread);
    out.probability = std::min(1.0, out.probability);
    out.sigma = -normalQuantile(out.probability);
    std::sort(known.begin(), known.end(), [](const Point& a, const Point& b) { return length(a) < length(b); });
    out.distance = length(known.front());
    out.points = std::move(known);
    return out;
}

}  // namespace sim
