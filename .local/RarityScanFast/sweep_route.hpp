#pragma once

// The route of the whole-map sweep: as few stops as cover every group, in an
// order that keeps the jumps short.
//
// A stop wakes every group within the radius of it, for the game loads the
// creatures around the player. The stop stands on the spawn of one of the
// groups it covers, a place the game itself puts creatures on, so the player
// is never put into the air or into rock.

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace rarityscan::route {

struct Site {
    double position[3]{};
    std::int32_t group{};
};

struct Stop {
    double position[3]{};
    // The groups this stop is the first to cover.
    std::vector<std::int32_t> groups;
};

inline double Distance(const double* a, const double* b) {
    const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Greedy set cover: the stop that covers the most uncovered groups first.
inline std::vector<Stop> Cover(const std::vector<Site>& sites, double radius) {
    const auto n = sites.size();
    std::vector<std::vector<std::size_t>> reach(n);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            if (Distance(sites[i].position, sites[j].position) <= radius) reach[i].push_back(j);
        }
    }
    std::vector<bool> covered(n, false);
    std::vector<std::size_t> gain(n);
    for (std::size_t i = 0; i < n; ++i) gain[i] = reach[i].size();
    std::vector<Stop> stops;
    std::size_t left = n;
    while (left) {
        std::size_t best = 0;
        for (std::size_t i = 1; i < n; ++i) {
            if (gain[i] > gain[best]) best = i;
        }
        Stop stop;
        for (int axis = 0; axis < 3; ++axis) stop.position[axis] = sites[best].position[axis];
        for (const auto j : reach[best]) {
            if (covered[j]) continue;
            covered[j] = true;
            --left;
            stop.groups.push_back(sites[j].group);
            for (const auto k : reach[j]) --gain[k];
        }
        stops.push_back(std::move(stop));
    }
    return stops;
}

// The order of the stops: nearest neighbour from the start, then 2-opt on the
// open path until no reversal shortens it or the time is up.
inline void Order(std::vector<Stop>& stops, const double* start, std::chrono::milliseconds budget) {
    const auto n = stops.size();
    if (n < 2) return;
    std::vector<Stop> path;
    path.reserve(n);
    std::vector<bool> used(n, false);
    double here[3]{start[0], start[1], start[2]};
    for (std::size_t step = 0; step < n; ++step) {
        std::size_t best = n;
        double bestDistance = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (used[i]) continue;
            const auto d = Distance(here, stops[i].position);
            if (best == n || d < bestDistance) { best = i; bestDistance = d; }
        }
        used[best] = true;
        for (int axis = 0; axis < 3; ++axis) here[axis] = stops[best].position[axis];
        path.push_back(std::move(stops[best]));
    }
    stops = std::move(path);

    // The point before stop i: the start for the first stop.
    const auto before = [&](std::size_t i) { return i == 0 ? start : stops[i - 1].position; };
    const auto deadline = std::chrono::steady_clock::now() + budget;
    bool improved = true;
    while (improved && std::chrono::steady_clock::now() < deadline) {
        improved = false;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            for (std::size_t j = i + 1; j < n; ++j) {
                const auto* a = before(i);
                double delta = Distance(a, stops[j].position) - Distance(a, stops[i].position);
                if (j + 1 < n) {
                    delta += Distance(stops[i].position, stops[j + 1].position) -
                        Distance(stops[j].position, stops[j + 1].position);
                }
                if (delta < -1e-6) {
                    for (std::size_t l = i, r = j; l < r; ++l, --r) std::swap(stops[l], stops[r]);
                    improved = true;
                }
            }
        }
    }
}

inline double Length(const std::vector<Stop>& stops, const double* start) {
    double total = 0;
    const double* here = start;
    for (const auto& stop : stops) {
        total += Distance(here, stop.position);
        here = stop.position;
    }
    return total;
}

} // namespace rarityscan::route
