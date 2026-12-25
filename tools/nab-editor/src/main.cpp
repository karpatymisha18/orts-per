#include <openrts/core/core.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/core/virtual_path.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/signalling/route_line.hpp>
#include <openrts/signalling/derive_stations.hpp>
#include <openrts/simulation/track_network.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;
namespace sg = openrts::signalling;

namespace {

std::string station_name(const sg::Infrastructure& in, const sg::StationId id) {
    return id != sg::StationId::none && sg::ix(id) < in.stations.size() ? in.at(id).name : "кінець лінії";
}

const char* system_name(const sg::StretchBlockSystem system) {
    switch (system) {
    case sg::StretchBlockSystem::automatic: return "АБ";
    case sg::StretchBlockSystem::semi_automatic: return "НАБ";
    case sg::StretchBlockSystem::unknown: return "не визначено";
    }
    return "не визначено";
}

bool same_ends(const openrts::formats::RouteBlockSystem& setting, const std::string& a, const std::string& b,
               const std::string& track) {
    return setting.track == track &&
           ((setting.station_a == a && setting.station_b == b) || (setting.station_a == b && setting.station_b == a));
}

} // namespace

int main(int argc, char** argv) {
    openrts::core::Utf8CommandLine command_line(argc, argv);
    openrts::core::utf8_console();
    if (argc < 3) {
        std::cerr << "Використання: openrts-nab-editor <папка-гри> <папка-маршруту-в-ROUTES>\n"
                     "Наприклад: openrts-nab-editor D:\\MSTS Savelovo_2_OR\n";
        return 2;
    }

    const fs::path root = openrts::core::utf8_path(argv[1]);
    const std::string route = argv[2];
    std::error_code ec;
    if (!fs::is_directory(root / "ROUTES", ec)) {
        std::cerr << "Не знайдено папку ROUTES у: " << root.string() << "\n";
        return 1;
    }

    openrts::core::Vfs vfs;
    openrts::core::mount_installation(vfs, root, openrts::core::load_installation_config(root));
    vfs.build_index();
    const auto route_path = openrts::core::VirtualPath::parse("ROUTES/" + route);
    if (!route_path) {
        std::cerr << "Некоректний шлях маршруту.\n";
        return 1;
    }

    std::string error;
    const auto network = openrts::simulation::TrackNetwork::load(vfs, *route_path, &error);
    if (!network) {
        std::cerr << "Не вдалося прочитати TDB маршруту: " << error << "\n";
        return 1;
    }
    const auto db_path = openrts::formats::route_database_file(vfs, *route_path);
    if (!db_path) {
        std::cerr << "У маршруті немає .rtsdb. Спочатку додайте його до папки маршруту.\n";
        return 1;
    }
    const auto origin = vfs.origin(*db_path);
    if (!origin || origin->archive) {
        std::cerr << "Редагування .rtsdb усередині ZIP/пакета не підтримується. Розпакуйте маршрут у ROUTES.\n";
        return 1;
    }
    const auto original = vfs.read(*db_path, &error);
    if (!original) {
        std::cerr << "Не вдалося прочитати .rtsdb: " << error << "\n";
        return 1;
    }

    auto database = openrts::formats::parse_route_database(*original);
    if (!database.ok()) {
        std::cerr << "Помилка формату .rtsdb: " << database.error << "\n";
        return 1;
    }
    auto built = sg::build_route_line(*network, database);
    if (!built.ok()) {
        // Show the TDB-derived evidence so a route without recognized station
        // tracks can be diagnosed without changing its RTSDB.
        const auto route_track = sg::route_track(*network, database);
        const auto stations = sg::derive_stations(route_track, *network, database);
        std::cerr << "Не вдалося побудувати перегони: " << built.error << "\n"
                  << "Діагностика: вузлів колії " << route_track.nodes.size()
                  << ", ділянок " << route_track.pieces.size()
                  << ", сигналів " << route_track.signals.size()
                  << ", розпізнаних станцій " << stations.stations.size() << ".\n";
        for (const auto& station : stations.stations)
            std::cerr << "  Станція: " << station.name << ", колій: " << station.tracks.size() << "\n";
        for (const auto& item : stations.unparsed) std::cerr << "  Не розпізнано: " << item << "\n";
        for (const auto& note : stations.notes) std::cerr << "  Примітка: " << note << "\n";
        std::cerr << "Файл .rtsdb не змінено. Без розпізнаних станційних колій редактор поки не має меж перегонів.\n";
        return 1;
    }

    const auto& in = *built.line->infra;
    std::cout << "Налаштування системи блокування: " << route << "\n"
                 "Для кожної колії введіть: 0 — авто/за сигналами, 1 — АБ, 2 — НАБ, Enter — залишити.\n"
                 "Вибір записується в .rtsdb як OpenRTSBlockSystem; вихідні SignalUnits не змінюються.\n\n";

    auto settings = database.block_systems;
    bool changed = false;
    for (std::size_t si = 0; si < in.stretches.size(); ++si) {
        const auto& stretch = in.stretches[si];
        const auto a = station_name(in, stretch.a);
        const auto b = station_name(in, stretch.b);
        std::cout << "[" << (si + 1) << "] " << a << " — " << b << "\n";
        for (const auto& track : stretch.tracks) {
            const auto existing = std::find_if(settings.begin(), settings.end(), [&](const auto& s) {
                return same_ends(s, a, b, track.name);
            });
            const auto current = existing == settings.end() ? track.block_system
                : existing->system == 0 ? sg::StretchBlockSystem::automatic : sg::StretchBlockSystem::semi_automatic;
            std::cout << "  Колія " << track.name << " | зараз: " << system_name(current)
                      << " | сигнали АБ: " << track.automatic_signal_count
                      << " | ознаки НАБ: " << track.nab_signal_count << "\n";
            std::cout << "  Ваш вибір [0/1/2, Enter — без змін]: " << std::flush;
            std::string answer;
            if (!std::getline(std::cin, answer)) answer.clear();
            if (answer.empty()) continue;
            if (answer != "0" && answer != "1" && answer != "2") {
                std::cout << "  Некоректний вибір — залишено без змін.\n";
                continue;
            }
            std::erase_if(settings, [&](const auto& s) { return same_ends(s, a, b, track.name); });
            if (answer != "0") settings.push_back({a, b, track.name, static_cast<std::uint8_t>(answer == "1" ? 0 : 1)});
            changed = true;
        }
    }

    if (!changed) {
        std::cout << "\nЗмін немає. Файл не перезаписувався.\n";
        return 0;
    }
    database.block_systems = std::move(settings);
    const auto bytes = openrts::formats::write_route_database(*original, database, error);
    if (bytes.empty()) {
        std::cerr << "Не вдалося сформувати .rtsdb: " << error << "\n";
        return 1;
    }
    std::ofstream out(origin->location, std::ios::binary | std::ios::trunc);
    if (!out || !out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        std::cerr << "Не вдалося записати файл: " << origin->location.string() << "\n";
        return 1;
    }
    std::cout << "\nЗбережено: " << origin->location.string() << "\n"
                 "Перебудуйте лінію/перезапустіть сервер, щоб застосувати зміни.\n";
    return 0;
}
