// Included by RouteCapture/capture.cpp in the WorkKibo build: the tabs of its window.
std::string JobName(const Localizer& text, int job) {
    switch (job) {
    case 1: return text.Text("work.job.1", "Fire");
    case 2: return text.Text("work.job.2", "Handcraft");
    case 3: return text.Text("work.job.3", "Logging");
    case 4: return text.Text("work.job.4", "Element");
    case 5: return text.Text("work.job.5", "Farming");
    case 6: return text.Text("work.job.6", "Watering");
    case 7: return text.Text("work.job.7", "Mining");
    case 9: return text.Text("work.job.9", "Care");
    case 11: return text.Text("work.job.11", "Forging");
    default: return std::to_string(job);
    }
}

std::string JobPlaces(const Localizer& text, int job) {
    switch (job) {
    case 1: return text.Text("work.place.1", "furnace, cooking pot");
    case 2: return text.Text("work.place.2", "workbench, spinning wheel, tannery, mill");
    case 3: return text.Text("work.place.3", "orchard");
    case 4: return text.Text("work.place.4", "resonance table, element furnace, altar, alchemy");
    case 5: return text.Text("work.place.5", "farm lodge: sowing and harvest");
    case 6: return text.Text("work.place.6", "farm lodge: watering");
    case 7: return text.Text("work.place.7", "mines");
    case 9: return text.Text("work.place.9", "hatchery, feeder");
    case 11: return text.Text("work.place.11", "forge");
    default: return {};
    }
}

void DrawWork(Context& c, const Json& snap) {
    auto& s = c.settings;
    const bool running = c.enabled_ui;
    const auto picks = s.workPicks;
    Wrapped(c, c.w.Text("work.conflict", "▲ Do not run it together with another capture or kill plugin"));
    // The world level the ranges are for: read from the game, or set by hand.
    const int detected = std::clamp(static_cast<int>(Num(snap, "worldLevel")), 0, 7);
    const int world = s.workWorld ? s.workWorld : std::clamp(detected, 1, 4);
    const auto tier = [](int value) { return value >= 4 ? std::string("4-7") : std::to_string(value); };
    Text(c, c.w.Text("set.work_world", "Highest world level unlocked"));
    SameLine(c);
    if (Selected(c, c.w.Text("work.world_auto", "Automatic") + "##work-world0", s.workWorld == 0)) s.workWorld = 0;
    for (int value = 1; value <= 4; ++value) {
        SameLine(c);
        if (Selected(c, tier(value) + "##work-world" + std::to_string(value), s.workWorld == value)) s.workWorld = value;
    }
    if (!s.workWorld)
        Text(c, detected ? c.w.Format("work.world_found", "Detected: world {0}", {std::to_string(detected)})
                         : c.w.Text("work.world_unknown", "Not detected yet, counted as world 1: enter the open world, or pick it yourself"));
    SliderInt(c, c.w.Text("set.work_min", "Work score to reach"), s.workMinScore, 0, 100);
    Check(c, c.w.Text("set.work_release", "Release those below it (cannot be undone)"), s.workRelease);
    if (s.workRelease)
        Wrapped(c, c.w.Text("work.release_on", "Only this run's captures below the score are released. Specials, rare species, S aptitude, locked and working kibo are always kept"));

    const std::vector<std::int32_t> maps = s.dualMap && Transferable(c.shown.world)
        ? std::vector<std::int32_t>(kRotation.begin(), kRotation.end()) : std::vector<std::int32_t>{c.shown.world};
    const auto here = [&](const route_capture::WorkKibo& row) {
        return std::any_of(maps.begin(), maps.end(), [&](auto map) { return row.Points(map, s.skipBoss != 0) > 0; });
    };
    const auto picked = [&](int pick) { return std::find(s.workPicks.begin(), s.workPicks.end(), pick) != s.workPicks.end(); };
    constexpr std::size_t kShown = 6, kAway = 3;  // the best of each job on this map and on others
    if (running) Wrapped(c, c.w.Text("work.stop_first", "Stop capturing before changing the ticks"));
    // One click for every job: the best kibo here, in place of the ticks so far.
    bool automatic{};
    if (Button(c, c.w.Text("work.auto", "One-click setup: the best kibo of every job") + "##work-auto", !running && c.shown.world_ready)) {
        s.workPicks = route_capture::BestPicks(c.work, maps, s.skipBoss != 0, world, s.workMinScore, kMaximumSpots, kMaximumWorkPicks);
        automatic = true;
        c.work_without.clear();
        for (const auto& row : c.work) {
            if (std::find(c.work_without.begin(), c.work_without.end(), row.job) != c.work_without.end() ||
                std::any_of(s.workPicks.begin(), s.workPicks.end(), [&](int pick) { return pick / route_capture::kWorkPickStep == row.job; }))
                continue;
            c.work_without.push_back(row.job);
        }
    }
    Wrapped(c, c.w.Text("work.auto_hint", "Replaces the ticks: the T0 of each job, or its T1 where it has no T0"));
    if (!c.work_without.empty()) {
        std::string names;
        for (const auto without : c.work_without) names += (names.empty() ? "" : ", ") + JobName(c.text, without);
        Wrapped(c, c.w.Format("work.auto_without", "No good kibo here for: {0}", {names}));
    }
    // One job at a time, with the number of ticked kibo of each.
    std::vector<int> jobs;
    for (const auto& row : c.work)
        if (jobs.empty() || jobs.back() != row.job) jobs.push_back(row.job);
    if (std::find(jobs.begin(), jobs.end(), c.work_job) == jobs.end()) c.work_job = jobs.empty() ? 0 : jobs.front();
    constexpr std::size_t kColumns = 5;
    if (c.ui->begin_table(c.ui->user, StringView("work-jobs"), static_cast<int>(kColumns), 0, 0, 0)) {
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            if (i % kColumns == 0) c.ui->table_next_row(c.ui->user);
            c.ui->table_next_column(c.ui->user);
            const auto count = std::count_if(s.workPicks.begin(), s.workPicks.end(),
                [&](int pick) { return pick / route_capture::kWorkPickStep == jobs[i]; });
            if (Selected(c, JobName(c.text, jobs[i]) + (count ? " (" + std::to_string(count) + ")" : "") + "##work-job" +
                                std::to_string(jobs[i]), c.work_job == jobs[i]))
                c.work_job = jobs[i];
        }
        c.ui->end_table(c.ui->user);
    }
    const int job = c.work_job;
    const auto of_job = [job](int pick) { return pick / route_capture::kWorkPickStep == job; };
    if (job) Text(c, c.w.Format("work.job_title", "{0} ({1})", {JobName(c.text, job), JobPlaces(c.text, job)}));
    // The kibo of this map come first; in the rotation those of both maps.
    std::vector<const route_capture::WorkKibo*> mine, away;
    for (const auto& row : c.work) if (row.job == job) (here(row) ? mine : away).push_back(&row);
    const auto reaches = [&](const route_capture::WorkKibo& row) { return row.High(world) >= s.workMinScore; };
    const auto tick = [&](const route_capture::WorkKibo& row) {
        if (reaches(row) && s.workPicks.size() < kMaximumWorkPicks) s.workPicks.push_back(row.Pick());
    };
    if (Button(c, c.w.Format("work.all", "Tick all {0} on this map", {JobName(c.text, job)}) + "##work-all", !running && job)) {
        std::erase_if(s.workPicks, of_job);
        for (std::size_t i{}; i < mine.size() && (i < kShown || c.work_all); ++i) tick(*mine[i]);
    }
    SameLine(c);
    if (Button(c, c.w.Text("work.top", "Tick T0 and T1 on this map") + "##work-top", !running && job)) {
        std::erase_if(s.workPicks, of_job);
        for (const auto* row : mine) if (row->Tier() < 2) tick(*row);
    }
    if (WindowWidth(c) >= 520) SameLine(c);
    if (Button(c, c.w.Format("work.clear", "Clear {0}", {JobName(c.text, job)}) + "##work-clear",
               !running && std::any_of(s.workPicks.begin(), s.workPicks.end(), of_job)))
        std::erase_if(s.workPicks, of_job);
    SameLine(c);
    if (Button(c, c.w.Text("work.clear_all", "Clear every job") + "##work-clear-all", !running && !s.workPicks.empty())) s.workPicks.clear();
    Check(c, c.w.Text("work.show_all", "Show every kibo"), c.work_all);
    Wrapped(c, c.w.Text("work.tier_hint", "T0 is the best and T3 the worst, by the middle of the score range"));
    const bool on_map = !mine.empty();
    if (c.shown.world_ready && job && std::none_of(mine.begin(), mine.end(), [&](const auto* row) { return reaches(*row); }))
        Wrapped(c, c.w.Format("work.none_here", "▲ No {0} kibo of this map can reach {1}: catch them on another map",
            {JobName(c.text, job), std::to_string(s.workMinScore)}));
    const bool tw = c.text.Locale() == "zh-TW";
    const auto list = [&](const std::vector<const route_capture::WorkKibo*>& rows, std::size_t shown) {
        std::size_t rank{};
        for (const auto* entry : rows) {
            const auto& row = *entry;
            const bool ticked = picked(row.Pick());
            if (rank++ >= shown && !c.work_all && !ticked) continue;
            int on = ticked;
            const auto label = "[T" + std::to_string(row.Tier()) + "] " + (tw && !row.name_tw.empty() ? row.name_tw : row.name_zh) +
                               (row.name_ja.empty() ? "" : " (" + row.name_ja + ")");
            Check(c, label + "##work" + std::to_string(row.Pick()), on);
            if (!running && on && !ticked && s.workPicks.size() < kMaximumWorkPicks) s.workPicks.push_back(row.Pick());
            else if (!running && !on && ticked) std::erase(s.workPicks, row.Pick());
            std::string places;
            std::vector<std::int32_t> scenes(kRotation.begin(), kRotation.end());
            for (const auto* of : {&row.points, &row.bosses})
                for (const auto& [map, count] : *of)
                    if (std::find(scenes.begin(), scenes.end(), map) == scenes.end()) scenes.push_back(map);
            for (const auto map : scenes)
                if (const auto count = row.Points(map, false))
                    places += (places.empty() ? "" : ", ") + MapName(c, map) + " x" + std::to_string(count);
            if (row.High(world) < s.workMinScore) places += c.w.Text("work.too_low", " (cannot reach the score)");
            if (row.BossOnly()) places += c.w.Text("work.boss", " (boss)");
            Text(c, "      " + c.w.Format("work.row", "score {0}-{1}  {2}  {3}",
                {std::to_string(row.Low(world)), std::to_string(row.High(world)),
                 row.size == 1 ? c.w.Text("work.size.1", "small") : row.size == 2 ? c.w.Text("work.size.2", "medium")
                     : row.size == 3 ? c.w.Text("work.size.3", "large") : c.w.Text("work.size.4", "huge"), places}));
        }
    };
    // The best few fit the page; every kibo of a job scrolls.
    const bool scroll = c.work_all != 0;
    if (!scroll || c.ui->begin_child(c.ui->user, StringView("work-list"), 0, 300, 0)) {
        if (on_map) {
            const auto count = std::to_string(mine.size());
            Text(c, maps.size() > 1 ? c.w.Format("work.on_both", "On the two maps ({0})", {count})
                                    : c.w.Format("work.on_map", "On this map ({0})", {count}));
            list(mine, kShown);
            if (!away.empty()) Text(c, c.w.Format("work.off_map", "On other maps ({0})", {std::to_string(away.size())}));
        }
        list(away, on_map ? kAway : kShown);
    }
    if (scroll) c.ui->end_child(c.ui->user);
    if (s.skipBoss) Wrapped(c, c.w.Text("work.skip_boss", "\"Never capture bosses\" is on in the settings, so boss points are left out"));
    Wrapped(c, c.w.Text("work.big", "Large and huge kibo cannot be posted to every building: first-level workshops take small and medium ones"));
    if (picks != s.workPicks) {
        PlanWork(c);
        if (!automatic) c.work_without.clear();  // ticked by hand since
    }
    std::string stops;
    for (const auto map : maps)
        stops += (stops.empty() ? "" : ", ") + MapName(c, map) + " " + std::to_string(StopCount(s, map));
    Text(c, c.w.Format("work.stops", "Stops: {0} (planned again at every start)", {stops}));
}

void DrawWorkOverview(Context& c, const Json& snap) {
    const auto& list = Array(WorkData(snap), "list");
    if (Button(c, c.w.Text("action.reset", "Reset visits and counters"))) c.outbox.push_back({Kind::Reset});
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("work.results", "Judged captures"));
    if (list.empty() || !c.ui->begin_table(c.ui->user, StringView("work-results"), 4, 0, 0, 0)) return;
    for (const auto& row : list) {
        c.ui->table_next_row(c.ui->user);
        Cell(c, Str(row, "name"));
        Cell(c, JobName(c.text, static_cast<int>(Num(row, "job"))));
        Cell(c, std::to_string(static_cast<int>(Num(row, "score"))));
        const auto state = Str(row, "state");
        Cell(c, state == "passed" ? c.w.Text("work.state.passed", "At the mark")
              : state == "released" ? c.w.Text("work.state.released", "Released")
              : state == "protected" ? c.w.Format("work.state.protected", "Below, kept: {0}", {Str(row, "reason")})
                                     : c.w.Text("work.state.missed", "Below the mark"));
    }
    c.ui->end_table(c.ui->user);
}

void DrawWorkCards(Context& c, const Json& snap) {
    auto& s = c.settings;
    DrawCards(c, snap);
    c.ui->separator(c.ui->user);
    Check(c, c.w.Text("set.auto_craft", "Craft cards when the count is low"), s.autoCraft);
    if (s.autoCraft) SliderInt(c, c.w.Text("set.craft_threshold", "Card threshold"), s.craftThreshold, 0, 999999);
}

void DrawWorkSettings(Context& c) {
    auto& s = c.settings;
    Text(c, c.w.Text("work.group.route", "Route"));
    std::uint32_t respawn = static_cast<std::uint32_t>(s.respawnSeconds);
    c.ui->set_next_item_width(c.ui->user, 160);
    c.ui->input_uint32(c.ui->user, StringView(c.w.Text("set.respawn_seconds", "Respawn wait after a round (s)")), &respawn, 30, 60);
    s.respawnSeconds = static_cast<int>(std::min<std::uint32_t>(respawn, 7200));
    SliderInt(c, c.w.Text("set.spot_settle_seconds", "Wait for kibo to load (s)"), s.spotSettleSeconds, 2, 60);
    Slider(c, c.w.Text("set.work_land", "Landing time before capturing (s)"), s.spotLandSeconds, 0, 15);
    SliderInt(c, c.w.Text("set.spot_radius", "Point scan radius (m)"), s.spotRadius, 5, 500);
    SliderInt(c, c.w.Text("set.tp_retries", "Teleports per route stop until arrived"), s.tpRetries, 1, 100);
    Slider(c, c.w.Text("set.tp_retry_gap", "Wait before teleporting again (s)"), s.tpRetryGap, 0, 15);
    Slider(c, c.w.Text("set.tp_delay", "Wait after teleport (s)"), s.tpDelay, 0, 15);
    Slider(c, c.w.Text("set.tp_load_seconds", "Longest wait for the target area to load (s)"), s.tpLoadSeconds, 2, 30);
    const int dual_map = s.dualMap;
    Check(c, c.w.Text("set.dual_map", "Two-map rotation (Sprout Valley and Flis City)"), s.dualMap);
    if (dual_map != s.dualMap && !c.enabled_ui) PlanWork(c);
    if (s.dualMap) {
        SliderInt(c, c.w.Text("set.map_settle", "Wait on the new map (s)"), s.mapSettle, 1, 30);
        SliderInt(c, c.w.Text("set.map_timeout", "Stop when a change of map takes longer than (s)"), s.mapTimeout, 30, 300);
        Check(c, c.w.Text("set.map_arrive", "After a change of map, make sure the first stop is reached"), s.mapArrive);
    }
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("work.group.capture", "Capture"));
    Slider(c, c.w.Text("set.spot_stagger", "Delay between batch throws (s)"), s.spotStagger, 0.1f, 10);
    SliderInt(c, c.w.Text("set.spot_attempts", "Attempts per target"), s.spotAttempts, 1, 100);
    Check(c, c.w.Text("set.spot_batch", "Batch capture at stops"), s.spotBatch);
    Check(c, c.w.Text("set.verify_capture", "Confirm the capture result"), s.verifyCapture);
    std::uint32_t limit = static_cast<std::uint32_t>(s.captureLimit);
    c.ui->set_next_item_width(c.ui->user, 160);
    c.ui->input_uint32(c.ui->user, StringView(c.w.Text("set.capture_limit", "Captures per run (0 is no limit)")), &limit, 1, 10);
    s.captureLimit = static_cast<int>(std::min<std::uint32_t>(limit, 9999));
    const int skip_boss = s.skipBoss;
    Check(c, c.w.Text("set.skip_boss", "Never capture bosses"), s.skipBoss);
    if (skip_boss != s.skipBoss && !c.enabled_ui) PlanWork(c);
    Check(c, c.w.Text("set.skip_special", "Record specials only (no capture, no kill)"), s.skipSpecial);
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("group.other", "Other"));
    Check(c, c.w.Text("set.mute_toasts", "Mute game toast popups while capturing"), s.muteToasts);
    Check(c, c.w.Text("set.hide_damage_text", "Hide damage numbers while capturing"), s.hideDamageText);
    Check(c, c.w.Text("set.skip_month_card", "Skip the month card animation and reward window while capturing"), s.skipMonthCard);
    Check(c, c.w.Text("set.small_window", "Windowed 800 x 600 while capturing"), s.smallWindow);
    DrawPush(c);
}

template <class Tab>
void DrawWorkTabs(Context& c, const Json& snap, Tab&& tab) {
    tab(c.w.Text("tab.work", "Work kibo"), [&] { DrawWork(c, snap); });
    tab(c.w.Text("group.cards", "Star knot cards"), [&] { DrawWorkCards(c, snap); });
    tab(c.w.Text("tab.settings", "Settings"), [&] { DrawWorkSettings(c); });
    tab(c.w.Text("tab.overview", "Overview"), [&] { DrawWorkOverview(c, snap); });
}
