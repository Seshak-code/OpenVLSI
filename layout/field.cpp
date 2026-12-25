// The method of moments in two dimensions: each bar's outline in pieces of constant charge, finer toward its corners where charge gathers, the
// ground plane as their mirror image, and the charges solved for that hold every bar at its potential.
#include "layout/field.h"

#include <cmath>
#include <stdexcept>
#include <utility>

namespace layout {

namespace {

struct Piece { double x0, y0, x1, y1; size_t bar; };

// The integral of ln(distance) from (x, y) along a piece
double logAlong(double x, double y, double x0, double y0, double x1, double y1) {
    const double length = std::hypot(x1 - x0, y1 - y0), ux = (x1 - x0) / length, uy = (y1 - y0) / length;
    const double from = (x0 - x) * ux + (y0 - y) * uy, away = std::abs((x0 - x) * uy - (y0 - y) * ux);
    const auto f = [away](double u) {
        const double r2 = u * u + away * away;
        return (r2 > 0 ? 0.5 * u * std::log(r2) : 0) - u + (away > 0 ? away * std::atan(u / away) : 0);
    };
    return f(from + length) - f(from);
}

}  // namespace

std::vector<std::vector<double>> capacitance(const std::vector<Bar>& bars, double relativePermittivity) {
    constexpr int kPieces = 16;  // a side: within 1 % of 64
    constexpr double kPi = 3.14159265358979323846, kVacuum = 8.8541878128e-3;  // fF/um
    std::vector<Piece> pieces;
    for (size_t b = 0; b < bars.size(); ++b) {
        const Bar& r = bars[b];
        if (!(r.left < r.right && r.bottom < r.top && r.bottom > 0)) throw std::invalid_argument("a wire's cross-section is empty, or not above the ground plane");
        const double corners[5][2] = {{r.left, r.bottom}, {r.right, r.bottom}, {r.right, r.top}, {r.left, r.top}, {r.left, r.bottom}};
        for (int side = 0; side < 4; ++side)
            for (int k = 0; k < kPieces; ++k) {
                const double a = 0.5 - 0.5 * std::cos(kPi * k / kPieces), z = 0.5 - 0.5 * std::cos(kPi * (k + 1) / kPieces);
                const auto at = [&](double t, int axis) { return corners[side][axis] + t * (corners[side + 1][axis] - corners[side][axis]); };
                pieces.push_back({at(a, 0), at(a, 1), at(z, 0), at(z, 1), b});
            }
    }
    // potentials = matrix x charge densities; one right side a bar, at 1 V with the others at 0
    const size_t n = pieces.size(), m = bars.size();
    std::vector<std::vector<double>> a(n, std::vector<double>(n + m, 0));
    for (size_t i = 0; i < n; ++i) {
        const double x = 0.5 * (pieces[i].x0 + pieces[i].x1), y = 0.5 * (pieces[i].y0 + pieces[i].y1);
        for (size_t j = 0; j < n; ++j) {
            const Piece& p = pieces[j];
            a[i][j] = (logAlong(x, y, p.x0, -p.y0, p.x1, -p.y1) - logAlong(x, y, p.x0, p.y0, p.x1, p.y1)) / (2 * kPi * kVacuum * relativePermittivity);
        }
        a[i][n + pieces[i].bar] = 1;
    }
    for (size_t k = 0; k < n; ++k) {
        size_t best = k;
        for (size_t i = k + 1; i < n; ++i)
            if (std::abs(a[i][k]) > std::abs(a[best][k])) best = i;
        if (a[best][k] == 0) throw std::runtime_error("the wires' field has no solution: do two of them overlap?");
        std::swap(a[k], a[best]);
        for (size_t i = k + 1; i < n; ++i) {
            const double f = a[i][k] / a[k][k];
            for (size_t j = k; f != 0 && j < n + m; ++j) a[i][j] -= f * a[k][j];
        }
    }
    std::vector<std::vector<double>> held(m, std::vector<double>(m, 0));  // bar i's charge with bar v at 1 V
    for (size_t v = 0; v < m; ++v) {
        std::vector<double> q(n);
        for (size_t k = n; k-- > 0;) {
            double sum = a[k][n + v];
            for (size_t j = k + 1; j < n; ++j) sum -= a[k][j] * q[j];
            q[k] = sum / a[k][k];
        }
        for (size_t k = 0; k < n; ++k) held[pieces[k].bar][v] += q[k] * std::hypot(pieces[k].x1 - pieces[k].x0, pieces[k].y1 - pieces[k].y0);
    }
    std::vector<std::vector<double>> out(m, std::vector<double>(m, 0));
    for (size_t i = 0; i < m; ++i)
        for (size_t j = 0; j < m; ++j) {
            if (i != j) out[i][j] = -0.5 * (held[i][j] + held[j][i]);
            out[i][i] += held[i][j];
        }
    return out;
}

}  // namespace layout
