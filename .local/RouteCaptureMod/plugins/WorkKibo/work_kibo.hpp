#pragma once
// The work (home job) scores of the kibo in the spawn catalog, from AzurPromiliaData
// (pet_home_talent), embedded at build time as assets/data/work_kibo.tsv. Pure data.
#include "azur/work_data.hpp"
#include "azur/kibo_points.hpp"
#include "../RouteCapture/settings.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace route_capture {
struct WorkKibo {
    int job{}, species{}, low{}, high{}, size{};
    std::string name_tw, name_zh, name_ja;
    std::map<std::int32_t, int> points, bosses;  // spawn points and boss points by map
    [[nodiscard]] int Pick() const { return WorkPick(job, species); }
    // The scores are drawn higher in a higher world: what counts is the highest unlocked world
    // level when the kibo is caught (worlds 4 to 7 are the same). A fixed score stays.
    [[nodiscard]] int Low(int world) const { return low == high ? low : low + (world >= 4 ? 15 : world == 3 ? 9 : world == 2 ? 2 : 0); }
    [[nodiscard]] int High(int world) const { return low == high ? high : high + (world >= 4 ? 18 : world == 3 ? 11 : world == 2 ? 3 : 0); }
    [[nodiscard]] int Points(std::int32_t map, bool without_bosses) const {
        const auto count = [&](const auto& of) { const auto found = of.find(map); return found == of.end() ? 0 : found->second; };
        return count(points) + (without_bosses ? 0 : count(bosses));
    }
    // 0 the best, 3 the worst, by the middle of the range: a score drawn between 10 and 70 is mostly a poor one.
    [[nodiscard]] int Tier() const { return low + high >= 120 ? 0 : low + high >= 100 ? 1 : low + high >= 80 ? 2 : 3; }
    [[nodiscard]] bool BossOnly() const { return points.empty() && !bosses.empty(); }
};

// By job, the best tier and scores first.
inline std::vector<WorkKibo> LoadWorkKibo(const azur::KiboCatalog& catalog) {
    std::vector<WorkKibo> rows;
    std::string_view table = azur::work_sources::work_kibo;
    while (!table.empty()) {
        const auto end = table.find('\n');
        auto line = table.substr(0, end);
        table.remove_prefix(end == std::string_view::npos ? table.size() : end + 1);
        WorkKibo row;
        bool valid = true;
        for (auto* value : {&row.job, &row.species, &row.low, &row.high, &row.size}) {
            const auto tab = line.find('\t');
            if (tab == std::string_view::npos) { valid = false; break; }
            const auto parsed = std::from_chars(line.data(), line.data() + tab, *value);
            if (parsed.ec != std::errc{} || parsed.ptr != line.data() + tab) { valid = false; break; }
            line.remove_prefix(tab + 1);
        }
        if (!valid) continue;
        row.name_tw = line;
        for (const auto& point : catalog.Points()) {
            if (point.species != row.species) continue;
            row.name_zh = point.name_zh;
            row.name_ja = point.name_ja;
            ++(point.kind == azur::kKiboBoss ? row.bosses : row.points)[point.scene];
        }
        if (!row.points.empty() || !row.bosses.empty()) rows.push_back(std::move(row));
    }
    std::stable_sort(rows.begin(), rows.end(), [](const WorkKibo& a, const WorkKibo& b) {
        if (a.job != b.job) return a.job < b.job;
        if (a.Tier() != b.Tier()) return a.Tier() < b.Tier();
        return a.high != b.high ? a.high > b.high : a.low > b.low;
    });
    return rows;
}

// The one-click choice: of every job its T0 kibo of these maps, or its T1 kibo when it has no T0 there, leaving
// out those that cannot reach the score. The T0 come first, for a kibo whose points no longer fit the route is
// left out. `rows` are as loaded: by job, the best first.
inline std::vector<int> BestPicks(const std::vector<WorkKibo>& rows, const std::vector<std::int32_t>& maps, bool without_bosses,
                                  int world, int minimum, std::size_t maximum_stops, std::size_t maximum_picks) {
    const auto stops = [&](const WorkKibo& row) {
        std::size_t count{};
        for (const auto map : maps) count += static_cast<std::size_t>(row.Points(map, without_bosses));
        return count;
    };
    std::map<int, int> best;  // by job
    for (const auto& row : rows)
        if (row.Tier() < 2 && row.High(world) >= minimum && stops(row)) best.emplace(row.job, row.Tier());
    std::vector<int> picks;
    std::set<int> species;  // already on the route: a kibo of two jobs has its points once
    std::size_t total{};
    for (int tier{}; tier < 2; ++tier)
        for (const auto& row : rows) {
            if (row.Tier() != tier || row.High(world) < minimum || !stops(row) || best[row.job] != tier) continue;
            const auto more = species.contains(row.species) ? 0 : stops(row);
            if (total + more > maximum_stops || picks.size() >= maximum_picks) continue;
            total += more;
            species.insert(row.species);
            picks.push_back(row.Pick());
        }
    return picks;
}
}
