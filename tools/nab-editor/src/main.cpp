#include <openrts/core/core.hpp>
#include <openrts/core/installation.hpp>
#include <openrts/core/vfs.hpp>
#include <openrts/core/virtual_path.hpp>
#include <openrts/formats/route_database.hpp>
#include <openrts/signalling/route_line.hpp>
#include <openrts/signalling/derive_stations.hpp>
#include <openrts/simulation/track_network.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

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

void show_graph(const sg::Infrastructure& in, const std::vector<openrts::formats::RouteBlockSystem>& settings) {
    std::cout << "\n================ ГРАФ ПЕРЕГОНІВ ================\n";
    if (in.stretches.empty()) {
        std::cout << "Перегони не знайдені. Перевірте розпізнавання станцій і колій маршруту.\n";
        return;
    }
    for (std::size_t i = 0; i < in.stretches.size(); ++i) {
        const auto& stretch = in.stretches[i];
        const auto a = station_name(in, stretch.a);
        const auto b = station_name(in, stretch.b);
        std::cout << "[" << (i + 1) << "] " << a << "  <====>  " << b << "\n";
        for (const auto& track : stretch.tracks) {
            const auto found = std::find_if(settings.begin(), settings.end(), [&](const auto& s) {
                return same_ends(s, a, b, track.name);
            });
            const auto system = found == settings.end() ? track.block_system
                : found->system == 0 ? sg::StretchBlockSystem::automatic : sg::StretchBlockSystem::semi_automatic;
            std::cout << "      Колія " << track.name << " | " << system_name(system)
                      << " | блокових сигналів: " << track.automatic_signal_count
                      << " | ознак НАБ: " << track.nab_signal_count << "\n";
        }
    }
    std::cout << "=================================================\n";
}


void show_nab_audit(const sg::RouteTrack& track, const sg::RouteLine& line,
                    const openrts::simulation::TrackNetwork& network) {
    const auto& infra = *line.infra;
    const auto& items = network.database().items;
    std::size_t total = 0, assigned = 0;
    std::cout << "\n================ АУДИТ СИГНАЛІВ НАБ ================\n";
    for (const auto& signal : track.signals) {
        if (!signal.nab_evidence) continue;
        ++total;
        std::cout << "\nTDB-вузол " << track.pieces[signal.piece].tdb
                  << ", координата " << signal.offset << " м"
                  << ", літера: " << (signal.name.empty() ? "(без літери)" : signal.name)
                  << ", напрямок: " << (signal.dir > 0 ? "+":"-")
                  << ", UnitFlags: " << signal.unit_flags << "\n";
        std::cout << "  Елементи TDB:";
        for (const auto item : signal.items) {
            std::cout << " [" << item << ":";
            if (item < items.size()) std::cout << items[item].name;
            else std::cout << "невідомий";
            std::cout << "]";
        }
        std::cout << "\n";
        bool found = false;
        for (std::size_t si = 0; si < line.binding.signal_items.size() && si < infra.signals.size(); ++si) {
            const auto& bound = line.binding.signal_items[si];
            const bool matches = std::any_of(signal.items.begin(), signal.items.end(),
                [&](const auto id) { return std::find(bound.begin(), bound.end(), id) != bound.end(); });
            if (!matches) continue;
            found = true;
            ++assigned;
            const auto& is = infra.signals[si];
            if (is.stretch == sg::StretchId::none || sg::ix(is.stretch) >= infra.stretches.size()) {
                std::cout << "  Прив'язка графа: сигнал розпізнано, але він не віднесений до перегону.\n";
                continue;
            }
            const auto& stretch = infra.at(is.stretch);
            std::cout << "  Перегін: " << station_name(infra, stretch.a) << " — "
                      << station_name(infra, stretch.b);
            if (is.stretch_track < stretch.tracks.size())
                std::cout << ", колія " << stretch.tracks[is.stretch_track].name;
            else std::cout << ", колія не визначена";
            std::cout << ", SignalId " << si << "\n";
        }
        if (!found) std::cout << "  Прив'язка графа: сигнал не потрапив до інфраструктурних SignalId.\n";
    }
    std::cout << "\nПідсумок: попереджувальних головок " << total
              << ", знайдено відповідностей у графі " << assigned
              << ". Якщо відповідність відсутня — перевіряти треба зв'язок TDB signal object → RouteBinding, "
                 "а не назву перегону.\n"
              << "=====================================================\n";
}

bool save_database(const fs::path& path, const std::string& original,
                   openrts::formats::RouteDatabase& database) {
    std::string error;
    const auto bytes = openrts::formats::write_route_database(original, database, error);
    if (bytes.empty()) {
        std::cerr << "Не вдалося сформувати .rtsdb: " << error << "\n";
        return false;
    }

    // Keep the previous database beside the edited one before replacing it.
    std::error_code ec;
    const auto backup = fs::path(path.string() + ".bak");
    fs::copy_file(path, backup, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "Не вдалося створити резервну копію " << backup.string() << ": " << ec.message() << "\n";
        return false;
    }

    const auto temporary = fs::path(path.string() + ".tmp");
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
            std::cerr << "Не вдалося записати тимчасовий файл: " << temporary.string() << "\n";
            return false;
        }
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        // Windows does not replace an existing destination with rename.
        ec.clear();
        fs::remove(path, ec);
        ec.clear();
        fs::rename(temporary, path, ec);
    }
    if (ec) {
        std::cerr << "Не вдалося замінити .rtsdb: " << ec.message()
                  << ". Стару копію збережено у " << backup.string() << "\n";
        return false;
    }
    std::cout << "\nЗбережено: " << path.string()
              << "\nРезервна копія: " << backup.string()
              << "\nПеребудуйте лінію або перезапустіть сервер, щоб застосувати зміни.\n";
    return true;
}

} // namespace

int main(int argc, char** argv) {
    openrts::core::Utf8CommandLine command_line(argc, argv);
    openrts::core::utf8_console();
    if (argc < 3) {
        std::cerr << "Використання: openrts-nab-editor <папка-гри> <папка-маршруту-в-ROUTES>\n"
                     "Наприклад: openrts-nab-editor D:\\RTS Savelovo_2_OR\n";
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
        std::cerr << "Файл .rtsdb не змінено: редактор не визначив межі перегонів.\n";
        return 1;
    }

    const auto& in = *built.line->infra;
    const auto audit_track = sg::route_track(*network, database);
    show_nab_audit(audit_track, *built.line, *network);
    auto settings = database.block_systems;
    bool changed = false;
    std::cout << "\nРедактор графа НАБ/АБ: " << route
              << "\nВиберіть номер перегону для редагування."
              << "\nУ режимі редагування: 0 — автоматично/за ознаками маршруту, 1 — АБ, 2 — НАБ."
              << "\nКоманди: G — показати граф, S — зберегти, Q — вихід без збереження.\n";

    for (;;) {
        show_graph(in, settings);
        std::cout << "\nПерегін [номер/G/S/Q]: " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer)) break;
        if (answer == "q" || answer == "Q") {
            std::cout << (changed ? "Зміни не збережені.\n" : "Вихід без змін.\n");
            return 0;
        }
        if (answer == "g" || answer == "G" || answer.empty()) continue;
        if (answer == "s" || answer == "S") {
            if (!changed) {
                std::cout << "Змін немає. Файл не перезаписувався.\n";
                continue;
            }
            if (save_database(origin->location, *original, database)) return 0;
            return 1;
        }

        char* end = nullptr;
        const auto index = std::strtoul(answer.c_str(), &end, 10);
        if (!end || *end != '\0' || index == 0 || index > in.stretches.size()) {
            std::cout << "Невірний номер перегону.\n";
            continue;
        }

        const auto& stretch = in.stretches[index - 1];
        const auto a = station_name(in, stretch.a);
        const auto b = station_name(in, stretch.b);
        std::cout << "\nПерегін " << a << " — " << b << "\n";
        for (const auto& track : stretch.tracks) {
            const auto found = std::find_if(settings.begin(), settings.end(), [&](const auto& s) {
                return same_ends(s, a, b, track.name);
            });
            const auto current = found == settings.end() ? track.block_system
                : found->system == 0 ? sg::StretchBlockSystem::automatic : sg::StretchBlockSystem::semi_automatic;
            std::cout << "\nКолія " << track.name << " | зараз " << system_name(current)
                      << " | сигнали АБ " << track.automatic_signal_count
                      << " | ознаки НАБ " << track.nab_signal_count
                      << "\nНовий режим [0/1/2, Enter — без змін]: " << std::flush;
            std::string mode;
            if (!std::getline(std::cin, mode)) return 0;
            if (mode.empty()) continue;
            if (mode != "0" && mode != "1" && mode != "2") {
                std::cout << "Некоректний режим — залишено без змін.\n";
                continue;
            }
            std::erase_if(settings, [&](const auto& s) { return same_ends(s, a, b, track.name); });
            if (mode != "0")
                settings.push_back({a, b, track.name, static_cast<std::uint8_t>(mode == "1" ? 0 : 1)});
            changed = true;
        }
        database.block_systems = settings;
    }

    if (changed) {
        std::cout << "Зміни не збережені. Запустіть редактор знову та виберіть S для збереження.\n";
        return 1;
    }
    return 0;
}
