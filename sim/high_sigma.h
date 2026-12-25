#pragma once
// How often something fails that fails too rarely to wait for (a bit cell at five sigma), by importance sampling. Every random quantity of a run is a normal
// variable; from ordinary samples comes the direction the measured value falls in, along it the nearest failing point, then samples about that point, each
// counted by how much likelier it is in truth than here. Samples spread three times as wide look for other ways to fail, each of which gets a point of its own.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace sim {

struct HighSigma {
    double probability = 0, low = 0, high = 0;  // of failing, and its 95 % interval
    double sigma = 0;                           // that probability as a normal variable's one-sided distance
    int runs = 0, failures = 0;                 // simulations in all; those of the last round that failed
    double distance = 0;                        // the likeliest failing point's, in sigmas
    std::vector<std::vector<double>> points;    // where it fails: the nearest first
};
struct HighSigmaOptions {
    int samples = 1000;  // of the last round, the one that counts
    int pilot = 300;     // ordinary samples, and as many wide ones
    unsigned seed = 1;
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(const std::string&)> say;
};
// measure: the values at several points of d variables (NaN: none, a failure); a value outside [least, most] fails. Throws when no failing point is found
HighSigma highSigma(int d, double least, double most, const std::function<std::vector<double>(const std::vector<std::vector<double>>&)>& measure, const HighSigmaOptions& o);
double normalQuantile(double p);  // x with a probability p of being below it

}  // namespace sim
