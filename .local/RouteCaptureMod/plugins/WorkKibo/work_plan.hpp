// Included by RouteCapture/capture.cpp in the WorkKibo build: the stops of the ticked kibo.
// The spawn points of the ticked work kibo on `map`.
std::vector<std::size_t> WorkSelection(const Context& c, const Settings& s, std::int32_t map) {
    std::vector<int> species;
    for (const auto pick : s.workPicks) species.push_back(pick % route_capture::kWorkPickStep);
    std::sort(species.begin(), species.end());
    std::vector<std::size_t> selected;
    const auto& points = c.catalog.Points();
    for (std::size_t index{}; index < points.size(); ++index)
        if (points[index].scene == map && !(s.skipBoss && points[index].kind == azur::kKiboBoss) &&
            std::binary_search(species.begin(), species.end(), points[index].species))
            selected.push_back(index);
    return selected;
}

bool WorkPoints(const Context& c, std::int32_t world) {
    if (!WorkSelection(c, c.settings, world).empty()) return true;
    return c.settings.dualMap && Transferable(world) &&
           std::any_of(kRotation.begin(), kRotation.end(), [&](auto map) { return !WorkSelection(c, c.settings, map).empty(); });
}

// The stops of the ticked work kibo: this map, and both with the two-map rotation.
std::vector<Spot> WorkRoute(const Context& c, const Settings& s, std::int32_t world, azur::Vec3 position) {
    std::vector<Spot> spots;
    std::vector<std::int32_t> maps{world};
    if (s.dualMap && Transferable(world))
        for (const auto map : kRotation) if (map != world) maps.push_back(map);
    for (const auto map : maps) {
        const auto selected = WorkSelection(c, s, map);
        if (selected.empty()) continue;
        const auto start = map == world ? position : c.catalog.Points()[selected.front()].position;
        for (const auto index : c.catalog.Route(selected, start)) {
            if (spots.size() >= kMaximumSpots) return spots;
            const auto& p = c.catalog.Points()[index].position;
            spots.push_back({map, p.x, p.y, p.z});
        }
    }
    return spots;
}

// Window: the stops shown while capturing is off.
void PlanWork(Context& c) {
    const auto& v = c.shown;
    c.settings.spots.clear();
    if (v.has_position && v.world_ready) c.settings.spots = WorkRoute(c, c.settings, v.world, v.position);
}

// Game: the stops of the run that starts now, by the button or by the hotkey. False when there is nothing to
// catch. Going on after a loading screen keeps the stops, unless this map has none.
bool PlanRun(Context& c, std::int32_t world) {
    if (c.s.workPicks.empty()) {
        c.local.error = c.w.Text("work.none", "▲ Tick the kibo to catch in the Work kibo tab");
        return false;
    }
    if (std::exchange(c.work_planned, true) && StopCount(c.s, world)) return true;
    auto spots = WorkRoute(c, c.s, world, c.local.position);
    if (spots == c.s.spots) return true;
    c.s.spots = std::move(spots);
    std::scoped_lock guard(c.lock);
    c.published.spots = c.s.spots;
    c.edits.spots = c.published.spots;
    PersistDesired(c);
    return true;
}

std::string WorkBlocked(const Context& c) {
    if (c.settings.workPicks.empty()) return c.w.Text("work.none", "▲ Tick the kibo to catch in the Work kibo tab");
    if (!WorkPoints(c, c.shown.world)) return c.w.Text("work.no_points", "▲ The ticked work kibo do not appear on this map");
    return {};
}

const Json& WorkData(const Json& snap) {
    return snap.contains("work") && snap["work"].is_object() ? snap["work"] : Empty();
}

void DrawWorkCounts(Context& c, const Json& snap) {
    const auto& work = WorkData(snap);
    Text(c, c.w.Format("work.counts", "Work kibo: {0} at the mark, {1} below it, {2} released",
        {std::to_string(static_cast<int>(Num(work, "passed"))), std::to_string(static_cast<int>(Num(work, "missed"))),
         std::to_string(static_cast<int>(Num(work, "released")))}));
}
