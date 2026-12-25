#pragma once
// Which point of a design space to build next, when there are more than can be built (Bayesian optimization, as ParEGO does it): the first few spread evenly, then where a
// Gaussian process through what is known expects the most, weighing the costs (speed, area, energy) differently each time, so the runs gather along the front of the best
// trades. Whether a point passes is learned the same way.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace flow {

struct TriedPoint {
    size_t candidate = 0;
    bool finished = false, passes = false;
    std::vector<double> costs;  // less is better; empty: it gave none
};

// A surface through some points and how sure it is between them: a plane's freedom and a smooth bump's (0.7 of a setting's range wide), a little noise.
// Over 40 made-up designs of four settings, 30 runs so chosen came six times as near to the best trades as 30 at random; the width and the bump's height matter little
class Surface {
public:
    Surface(std::vector<std::vector<double>> at, std::vector<double> value) : x(std::move(at)) {
        const size_t n = x.size();
        for (const double v : value) mean += v / double(n);
        l.assign(n * n, 0);
        for (size_t i = 0; i < n; ++i)  // Cholesky
            for (size_t j = 0; j <= i; ++j) {
                double s = kernel(x[i], x[j]) + (i == j ? 1e-3 : 0);
                for (size_t k = 0; k < j; ++k) s -= l[i * n + k] * l[j * n + k];
                l[i * n + j] = i == j ? std::sqrt(std::max(s, 1e-9)) : s / l[j * n + j];
            }
        for (double& v : value) v -= mean;
        a = down(value);
        for (size_t i = n; i-- > 0;) {
            for (size_t k = i + 1; k < n; ++k) a[i] -= l[k * n + i] * a[k];
            a[i] /= l[i * n + i];
        }
    }
    struct Guess { double value, sigma; };
    Guess at(const std::vector<double>& p) const {
        std::vector<double> k;
        for (const auto& q : x) k.push_back(kernel(p, q));
        double v = mean, var = kernel(p, p);
        for (size_t i = 0; i < k.size(); ++i) v += k[i] * a[i];
        for (const double d : down(k)) var -= d * d;
        return {v, std::sqrt(std::max(var, 1e-12))};
    }

private:
    std::vector<std::vector<double>> x;
    std::vector<double> l, a;
    double mean = 0;
    static double kernel(const std::vector<double>& p, const std::vector<double>& q) {
        double d = 0, plane = 0;
        for (size_t k = 0; k < p.size(); ++k) d += (p[k] - q[k]) * (p[k] - q[k]), plane += (p[k] - 0.5) * (q[k] - 0.5);
        return 0.15 * std::exp(-d / (2 * 0.7 * 0.7)) + plane;
    }
    std::vector<double> down(std::vector<double> b) const {
        for (size_t i = 0; i < b.size(); ++i) {
            for (size_t k = 0; k < i; ++k) b[i] -= l[i * b.size() + k] * b[k];
            b[i] /= l[i * b.size() + i];
        }
        return b;
    }
};

// candidates: where each lies, 0 to 1 along every setting. spread: how many to place evenly before looking at costs. Returns one not yet tried; there must be one.
inline size_t nextPoint(const std::vector<std::vector<double>>& candidates, const std::vector<TriedPoint>& tried, size_t spread) {
    const auto halton = [](size_t i, int base) {
        double f = 1, r = 0;
        for (++i; i; i /= size_t(base)) f /= base, r += f * double(i % size_t(base));
        return r;
    };
    constexpr int kPrimes[] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29};
    std::vector<char> taken(candidates.size(), 0);
    for (const auto& t : tried) taken[t.candidate] = 1;
    std::vector<const TriedPoint*> known;
    std::vector<std::vector<double>> where, judged;
    std::vector<double> passes;
    size_t many = 0;
    for (const auto& t : tried) {
        if (!t.finished) continue;
        judged.push_back(candidates[t.candidate]), passes.push_back(t.passes);
        if (!t.costs.empty()) known.push_back(&t), where.push_back(candidates[t.candidate]), many = std::max(many, t.costs.size());
    }
    size_t best = 0;
    double most = -1e300;
    if (tried.size() < spread || known.size() < 3) {
        for (size_t c = 0; c < candidates.size(); ++c) {
            if (taken[c]) continue;
            double d = 0;
            for (size_t k = 0; k < candidates[c].size(); ++k) {
                const double to = candidates[c][k] - halton(tried.size(), kPrimes[k % 10]);
                d += to * to;
            }
            if (-d > most) most = -d, best = c;
        }
        return best;
    }
    // this turn's weights: an even walk over the mixes, each cost alone among them
    std::vector<double> weight(many, 0);
    const size_t turn = tried.size() - std::min(tried.size(), spread);
    if (turn % (many + 1) < many && turn / (many + 1) == 0) weight[turn % (many + 1)] = 1;
    else {
        double sum = 0;
        for (size_t j = 0; j < many; ++j) sum += weight[j] = -std::log(halton(turn, kPrimes[j % 10]));
        for (double& w : weight) w /= sum;
    }
    std::vector<double> least(many, 1e300), top(many, -1e300), mixed(known.size(), 0);
    for (const auto* t : known) for (size_t j = 0; j < many; ++j) least[j] = std::min(least[j], t->costs[j]), top[j] = std::max(top[j], t->costs[j]);
    double sofar = 1e300;
    for (size_t k = 0; k < known.size(); ++k) {
        for (size_t j = 0; j < many; ++j) if (top[j] > least[j]) mixed[k] += weight[j] * (known[k]->costs[j] - least[j]) / (top[j] - least[j]);
        if (known[k]->passes) sofar = std::min(sofar, mixed[k]);
    }
    const bool any = sofar < 1e300;  // none passes yet: look for one that does
    // what is being built now is taken to come out as expected, so that the next is not beside it
    Surface cost(where, mixed);
    for (const auto& t : tried) if (!t.finished) where.push_back(candidates[t.candidate]), mixed.push_back(cost.at(candidates[t.candidate]).value);
    cost = Surface(where, mixed);
    const Surface good(judged, passes);
    for (size_t c = 0; c < candidates.size(); ++c) {
        if (taken[c]) continue;
        const auto g = cost.at(candidates[c]);
        const double sure = std::clamp(good.at(candidates[c]).value, 0.02, 1.0), z = any ? (sofar - g.value) / g.sigma : 0;
        const double gain = any ? g.sigma * (z * 0.5 * std::erfc(-z / std::sqrt(2.0)) + std::exp(-z * z / 2) / std::sqrt(2 * M_PI)) : 1;  // expected improvement
        if (const double score = gain * sure; score > most) most = score, best = c;
    }
    return best;
}

}  // namespace flow
