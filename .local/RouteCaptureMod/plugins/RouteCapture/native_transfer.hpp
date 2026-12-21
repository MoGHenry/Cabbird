#pragma once
#include "cabbird/plugin_support/native_runtime.hpp"
#include <cstdint>
#include <string>

// The game's own transfer to another map (the same request MapMarkers makes for a marker of another map).
namespace route_capture {
// Asks the server once; the map loads afterwards. Throws when the request could not be made.
inline void RequestMap(cabbird::plugins::native::Runtime& r, std::int32_t city) {
    constexpr auto kProxy = "Azur.Gameplay.World.Proxy.ProxyManager";
    constexpr auto kInt = "System.Int32", kBool = "System.Boolean";
    const auto* center = r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_proxyCenter", kProxy, {}, true);
    const auto* query = r.Method("Azur.Gameplay.Table.TDWorldBorthposTable", "QueryCityBirthPos", kBool, {kInt, "System.Int32&"}, true);
    const auto* request = r.Method(kProxy, "RequestTransfer", "System.Void",
        {kInt, kInt, "Azur.Gameplay.World.Proxy.ETranslateLoadingType", kBool, kBool, kInt, kInt, "Azur.Gameplay.Core.Net.OnNetMsgCallback"});
    auto* proxy = r.Invoke(center);
    cabbird::plugins::native::Require(proxy != nullptr, "The map transfer is unavailable");
    std::int32_t point{};
    const bool found = r.Value<bool>(r.Invoke(query, nullptr, {&city, &point}));
    cabbird::plugins::native::Require(found && point != 0, "Map " + std::to_string(city) + " has no arrival point");
    std::int32_t loading{}, zero{};
    bool no{};
    r.Invoke(request, proxy, {&city, &point, &loading, &no, &no, &zero, &zero, nullptr});
}
}
