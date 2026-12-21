// Included by RouteCapture/capture.cpp in the BossKibo build: the stops are the boss spawn points of the catalog.
bool BossPicked(const Settings& s, int species) {
    return std::find(s.bossSkip.begin(), s.bossSkip.end(), species) == s.bossSkip.end();
}

// The ticked boss points of `map`.
std::vector<std::size_t> BossSelection(const Context& c, const Settings& s, std::int32_t map) {
    std::vector<std::size_t> selected;
    const auto& points = c.catalog.Points();
    for (std::size_t index{}; index < points.size(); ++index)
        if (points[index].scene == map && points[index].kind == azur::kKiboBoss && BossPicked(s, points[index].species))
            selected.push_back(index);
    return selected;
}

// The maps of a run: this one, and both large maps with the two-map rotation.
std::vector<std::int32_t> BossMaps(const Settings& s, std::int32_t world) {
    std::vector<std::int32_t> maps{world};
    if (s.dualMap && Transferable(world))
        for (const auto map : kRotation) if (map != world) maps.push_back(map);
    return maps;
}

// The stops of a run, each map's bosses in nearest-neighbour order, and the species of those bosses.
void BossRoute(const Context& c, const Settings& s, std::int32_t world, azur::Vec3 position,
               std::vector<Spot>& spots, std::vector<int>& species) {
    for (const auto map : BossMaps(s, world)) {
        const auto selected = BossSelection(c, s, map);
        if (selected.empty()) continue;
        for (const auto index : selected) {
            const auto pet = c.catalog.Points()[index].species;
            if (std::find(species.begin(), species.end(), pet) == species.end() && species.size() < kMaximumBossSkip)
                species.push_back(pet);
        }
        const auto start = map == world ? position : c.catalog.Points()[selected.front()].position;
        for (const auto index : c.catalog.Route(selected, start)) {
            if (spots.size() >= kMaximumSpots) return;
            const auto& p = c.catalog.Points()[index].position;
            spots.push_back({map, p.x, p.y, p.z});
        }
    }
}

// Game: the stops of the run that starts now, by the button or by the hotkey. A new run counts its passes from
// zero; going on after a loading screen keeps the stops, unless this map has none. False when no boss is ticked.
bool BossRun(Context& c, std::int32_t world) {
    const bool fresh = !std::exchange(c.work_planned, true);
    if (!fresh && StopCount(c.s, world)) return true;
    std::vector<Spot> spots;
    std::vector<int> species;
    BossRoute(c, c.s, world, c.local.position, spots, species);
    if (spots.empty()) {
        c.local.error = c.w.Text("boss.no_points", "▲ No ticked boss on this map; tick them in the Bosses tab");
        return false;
    }
    if (fresh) {
        c.local.boss_pass = 0;
        c.boss_done.clear();
        c.plan = {};
        c.round_wait_until = {};
        c.engine.Resume();
    }
    if (spots == c.s.spots && species == c.s.bossSpecies) return true;
    c.s.spots = std::move(spots);
    c.s.bossSpecies = std::move(species);
    std::scoped_lock guard(c.lock);
    c.published.spots = c.s.spots;
    c.published.bossSpecies = c.s.bossSpecies;
    c.edits.spots = c.published.spots;
    c.edits.boss_species = c.published.bossSpecies;
    PersistDesired(c);
    return true;
}

// BossKibo: the round of this map ended. A pass is done once every map of the plan is; the last pass stops capturing.
void BossRoundDone(Context& c, const azur::Managed& m, native::Runtime& r) {
    c.boss_done.insert(c.local.world);
    const bool both = c.s.dualMap && std::all_of(kRotation.begin(), kRotation.end(), [&](auto map) { return StopCount(c.s, map) > 0; });
    if (both && !std::all_of(kRotation.begin(), kRotation.end(), [&](auto map) { return c.boss_done.contains(map); })) return;
    c.boss_done.clear();
    const auto pass = ++c.local.boss_pass;
    const auto done = c.w.Format("boss.pass_done", "Pass {0}/{1} finished", {std::to_string(pass), std::to_string(c.s.bossRounds)});
    c.engine.AddNote(done);
    if (pass < c.s.bossRounds) return;
    DisableCapture(c);
    StopCapture(c, m, r);
    c.plan = {};
    c.round_wait_until = {};
    c.local.status = done;
}

// bossGod: the hero takes no damage while the patrol runs; the game's own state comes back after it.
void Invincible(Context& c, native::Runtime& r, bool on) {
    if (!on && !c.god_before) return;
    constexpr std::string_view entities = "Lens.Gameplay.Modules.BigWorld.EntityManager";
    const auto current = r.Value<bool>(r.Invoke(r.Method(entities, "get_IsHeroIgnoreHurt", "System.Boolean", {}, true)));
    const auto* set = r.Method(entities, "SetHeroIgnoreHurt", "System.Void", {"System.Boolean"}, true);
    if (on) {
        if (!c.god_before) c.god_before = current;
        if (!current) { bool value = true; r.Invoke(set, nullptr, {&value}); }
        return;
    }
    if (!*c.god_before && current) { bool value{}; r.Invoke(set, nullptr, {&value}); }
    c.god_before.reset();
}

std::string BossBlocked(const Context& c) {
    for (const auto map : BossMaps(c.settings, c.shown.world))
        if (!BossSelection(c, c.settings, map).empty()) return {};
    return c.w.Text("boss.no_points", "▲ No ticked boss on this map; tick them in the Bosses tab");
}

void DrawBossSummary(Context& c) {
    const auto& v = c.shown;
    std::string counts;
    for (const auto map : BossMaps(c.settings, v.world)) {
        const auto count = BossSelection(c, c.settings, map).size();
        if (count) counts += (counts.empty() ? "" : ", ") + MapName(c, map) + " " + std::to_string(count);
    }
    if (!counts.empty()) Text(c, c.w.Format("boss.summary", "Bosses: {0}", {counts}));
    if (v.running || v.boss_pass)
        Text(c, c.w.Format("boss.passes", "Passes: {0}/{1}", {std::to_string(v.boss_pass), std::to_string(c.settings.bossRounds)}));
}
