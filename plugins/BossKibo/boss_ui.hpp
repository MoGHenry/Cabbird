// Included by RouteCapture/capture.cpp in the BossKibo build: the tabs of its window.
// The special types in the order of the specialMask bits.
std::array<std::string, 5> SpecialNames(const Localizer& text) {
    return {text.Text("special.colorful", "Color variant"), text.Text("special.shiny", "Shiny"),
            text.Text("special.shiny_colorful", "Shiny color variant"), text.Text("special.astral", "Astral"),
            text.Text("special.shiny_astral", "Shiny astral")};
}

void DrawBosses(Context& c) {
    auto& s = c.settings;
    SliderInt(c, c.w.Text("boss.rounds", "Passes over every boss"), s.bossRounds, 1, 99);
    Check(c, c.w.Text("boss.kill", "Kill the bosses that are not special"), s.bossKill);
    Check(c, c.w.Text("boss.god", "Take no damage while patrolling"), s.bossGod);
    Check(c, c.w.Text("boss.daily", "Also fight the bosses of the day the map lists (random daily bosses, once-a-day bosses)"), s.bossDaily);
    SliderInt(c, c.w.Text("boss.search", "Follow a boss that wandered off its point up to (m)"), s.bossSearch, 20, 150);
    SliderInt(c, c.w.Text("boss.linger_seconds", "Stay after a boss kill, for bosses with more HP bars (s)"), s.bossLinger, 0, 60);
    SliderInt(c, c.w.Text("boss.stall_seconds", "Give up a boss whose HP has not fallen for (s)"), s.bossStall, 5, 300);
    Text(c, c.w.Text("boss.capture_types", "Capture these special types (the others are only recorded)"));
    const auto types = SpecialNames(c.text);
    for (std::size_t i = 0; i < types.size(); ++i) {
        if (i % 3) SameLine(c);
        // specialMask holds the types that are only recorded.
        int on = !((s.specialMask >> i) & 1u);
        Check(c, types[i] + "##boss-special" + std::to_string(i), on);
        s.specialMask = on ? (s.specialMask & ~(1u << i)) : (s.specialMask | (1u << i));
    }
    c.ui->separator(c.ui->user);
    if (Button(c, c.w.Text("boss.all", "All") + "##boss-all")) s.bossSkip.clear();
    SameLine(c);
    const auto& points = c.catalog.Points();
    if (Button(c, c.w.Text("boss.none", "None") + "##boss-none")) {
        s.bossSkip.clear();
        for (const auto& point : points)
            if (point.kind == azur::kKiboBoss && BossPicked(s, point.species) && s.bossSkip.size() < kMaximumBossSkip)
                s.bossSkip.push_back(point.species);
    }
    for (const auto map : kRotation) {
        Text(c, MapName(c, map));
        std::size_t column{};
        for (const auto& point : points) {
            if (point.scene != map || point.kind != azur::kKiboBoss) continue;
            if (column++ % 3) SameLine(c);
            int on = BossPicked(s, point.species);
            Check(c, (point.name_zh.empty() ? point.name_ja : point.name_zh) + "##boss" + std::to_string(point.species), on);
            if (on) std::erase(s.bossSkip, point.species);
            else if (BossPicked(s, point.species) && s.bossSkip.size() < kMaximumBossSkip) s.bossSkip.push_back(point.species);
        }
    }
}

void DrawBossCards(Context& c, const Json& snap) {
    auto& s = c.settings;
    DrawCards(c, snap);
    c.ui->separator(c.ui->user);
    Check(c, c.w.Text("set.auto_craft", "Craft cards when the count is low"), s.autoCraft);
    if (s.autoCraft) SliderInt(c, c.w.Text("set.craft_threshold", "Card threshold"), s.craftThreshold, 0, 999999);
}

void DrawBossSettings(Context& c) {
    auto& s = c.settings;
    Text(c, c.w.Text("boss.group.route", "Route"));
    std::uint32_t respawn = static_cast<std::uint32_t>(s.respawnSeconds);
    c.ui->set_next_item_width(c.ui->user, 160);
    c.ui->input_uint32(c.ui->user, StringView(c.w.Text("boss.respawn", "Wait between passes, counted from the start of the last one (s)")),
                       &respawn, 30, 60);
    s.respawnSeconds = static_cast<int>(std::min<std::uint32_t>(respawn, 7200));
    SliderInt(c, c.w.Text("set.spot_settle_seconds", "Wait for kibo to load (s)"), s.spotSettleSeconds, 2, 60);
    Slider(c, c.w.Text("set.spot_land_seconds", "Landing time before killing (s)"), s.spotLandSeconds, 0, 15);
    SliderInt(c, c.w.Text("set.spot_radius", "Point scan radius (m)"), s.spotRadius, 5, 500);
    SliderInt(c, c.w.Text("set.tp_retries", "Teleports per route stop until arrived"), s.tpRetries, 1, 100);
    Slider(c, c.w.Text("set.tp_retry_gap", "Wait before teleporting again (s)"), s.tpRetryGap, 0, 15);
    Slider(c, c.w.Text("set.tp_delay", "Wait after teleport (s)"), s.tpDelay, 0, 15);
    Slider(c, c.w.Text("set.tp_load_seconds", "Longest wait for the target area to load (s)"), s.tpLoadSeconds, 2, 30);
    Check(c, c.w.Text("set.dual_map", "Two-map rotation (Sprout Valley and Flis City)"), s.dualMap);
    if (s.dualMap) {
        SliderInt(c, c.w.Text("set.map_settle", "Wait on the new map (s)"), s.mapSettle, 1, 30);
        SliderInt(c, c.w.Text("set.map_timeout", "Stop when a change of map takes longer than (s)"), s.mapTimeout, 30, 300);
        Check(c, c.w.Text("set.map_arrive", "After a change of map, make sure the first stop is reached"), s.mapArrive);
    }
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("boss.group.fight", "Kill and weaken"));
    SliderInt(c, c.w.Text("set.spot_kill_hits", "Hits per kill at stops"), s.spotKillHits, 1, 64);
    Slider(c, c.w.Text("set.spot_kill_radius", "Kill radius at stops (m)"), s.spotKillRadius, 5, 120);
    Check(c, c.w.Text("boss.weaken", "Weaken an uncatchable special boss first (kept alive while weakening)"), s.weakenBoss);
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("boss.group.capture", "Capture"));
    Slider(c, c.w.Text("set.spot_stagger", "Delay between batch throws (s)"), s.spotStagger, 0.1f, 10);
    SliderInt(c, c.w.Text("set.spot_attempts", "Attempts per target"), s.spotAttempts, 1, 100);
    Check(c, c.w.Text("set.verify_capture", "Confirm the capture result"), s.verifyCapture);
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("group.other", "Other"));
    Check(c, c.w.Text("set.mute_toasts", "Mute game toast popups while capturing"), s.muteToasts);
    Check(c, c.w.Text("set.hide_damage_text", "Hide damage numbers while capturing"), s.hideDamageText);
    Check(c, c.w.Text("set.skip_month_card", "Skip the month card animation and reward window while capturing"), s.skipMonthCard);
    Check(c, c.w.Text("set.small_window", "Windowed 800 x 600 while capturing"), s.smallWindow);
    DrawPush(c);
}

template <class Tab>
void DrawBossTabs(Context& c, const Json& snap, Tab&& tab) {
    tab(c.w.Text("tab.bosses", "Bosses"), [&] { DrawBosses(c); });
    tab(c.w.Text("group.cards", "Star knot cards"), [&] { DrawBossCards(c, snap); });
    tab(c.w.Text("tab.settings", "Settings"), [&] { DrawBossSettings(c); });
}
