#pragma once

// ZDSimulator as Steam installed it: the converter takes routes only from
// the game's own folder and from its Workshop items. Steam keeps a game's
// files and its DLC's only for
// an account that owns them, so a route there is one its user may play.
// An open program can always be changed to skip this; it keeps an honest
// user honest, and that is all it is meant to do.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace openrts::zds {

inline constexpr const char* zds_app_id = "3381120";

struct SteamInstall {
    std::filesystem::path steam;   // Steam's own folder
    std::filesystem::path library; // the library holding ZDSimulator
    std::filesystem::path game;    // steamapps/common/<installdir>
    std::filesystem::path workshop; // steamapps/workshop/content/3381120 (may be absent)
    std::string build_id;
    std::vector<std::string> dlc; // the DLC app ids of the depots Steam installed
};

struct RouteSource {
    std::string name;
    std::filesystem::path folder;
    std::string workshop_item; // empty: the game's own (base game or DLC)
};

// Steam's folder (the registry, else the usual places), its libraries and
// ZDSimulator's manifest in one of them; why not, when not found.
[[nodiscard]] std::optional<SteamInstall> find_zds(std::string& why);

// The routes in the game's folder and in its Workshop items.
[[nodiscard]] std::vector<RouteSource> zds_routes(const SteamInstall& install);

// A folder from the user: accepted only inside the game's routes or its
// Workshop items; why not otherwise.
[[nodiscard]] std::optional<RouteSource> accepted_route(const SteamInstall& install, const std::filesystem::path& folder, std::string& why);

} // namespace openrts::zds
