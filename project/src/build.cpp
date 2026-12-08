#include <openrts/project/build.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <openrts/assets/container.hpp>
#include <openrts/assets/msts_shape_import.hpp>
#include <openrts/assets/texture.hpp>
#include <openrts/core/json5.hpp>
#include <openrts/core/zip_archive.hpp>
#include <openrts/formats/shape_description.hpp>
#include <openrts/formats/shape_file.hpp>

namespace openrts::project {

namespace fs = std::filesystem;
namespace json5 = core::json5;

namespace {

std::string utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

fs::path from_utf8(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

std::string lower(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool ends_with(const std::string& s, const std::string& tail) { return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0; }

std::optional<std::string> read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream text;
    text << in.rdbuf();
    return std::move(text).str();
}

std::string hex(const core::Hash128& h) {
    char text[33];
    std::snprintf(text, sizeof(text), "%016llx%016llx", static_cast<unsigned long long>(h[1]), static_cast<unsigned long long>(h[0]));
    return text;
}

std::optional<core::Hash128> parse_hex(const std::string& text) {
    if (text.size() != 32) return std::nullopt;
    core::Hash128 h{};
    try {
        h[1] = std::stoull(text.substr(0, 16), nullptr, 16);
        h[0] = std::stoull(text.substr(16), nullptr, 16);
    } catch (...) {
        return std::nullopt;
    }
    return h;
}

constexpr const char* settings_suffix = ".import.json5";

// What the last build left: per source, its key and outputs (relative to
// the output folder).
struct Entry {
    core::Hash128 key{};
    std::vector<std::string> outputs;
    std::string error;
};
struct Database {
    std::string output;
    std::uint32_t build = 0;
    std::map<std::string, Entry> entries;
};

Database load_database(const fs::path& file) {
    Database db;
    const auto text = read_file(file);
    if (!text) return db;
    const auto parsed = json5::parse(*text);
    if (!parsed.ok() || !parsed.value->is_object()) return db;
    const auto& v = *parsed.value;
    if (const auto* f = v.find("format"); !f || f->string != "openrts-build-db/1") return db;
    if (const auto* o = v.find("output")) db.output = o->string;
    if (const auto* b = v.find("build")) db.build = static_cast<std::uint32_t>(b->number);
    if (const auto* files = v.find("files"); files && files->is_array()) {
        for (const auto& item : files->items) {
            const auto* source = item.find("source");
            const auto* key = item.find("key");
            if (!source || !key) continue;
            const auto parsed_key = parse_hex(key->string);
            if (!parsed_key) continue;
            Entry e;
            e.key = *parsed_key;
            if (const auto* outputs = item.find("outputs"))
                for (const auto& o : outputs->items) e.outputs.push_back(o.string);
            if (const auto* error = item.find("error")) e.error = error->string;
            db.entries[source->string] = std::move(e);
        }
    }
    return db;
}

std::string database_text(const Database& db) {
    std::ostringstream out;
    out << "// openRTS's build database (docs/editor.md, 2.3): may be deleted.\n{\n  format: \"openrts-build-db/1\",\n";
    out << "  output: " << json5::quote(db.output) << ",\n  build: " << db.build << ",\n  files: [\n";
    for (const auto& [source, e] : db.entries) {
        out << "    { source: " << json5::quote(source) << ", key: \"" << hex(e.key) << "\", outputs: [";
        for (std::size_t i = 0; i < e.outputs.size(); ++i) out << (i ? ", " : "") << json5::quote(e.outputs[i]);
        out << "]";
        if (!e.error.empty()) out << ", error: " << json5::quote(e.error);
        out << " },\n";
    }
    out << "  ],\n}\n";
    return out.str();
}

// A world tile's place from its file name, w-012345+014567.w (x then z).
std::optional<std::pair<std::int32_t, std::int32_t>> world_tile(const std::string& name) {
    const auto lowered = lower(name);
    if (lowered.size() != 17 || lowered[0] != 'w' || !ends_with(lowered, ".w")) return std::nullopt;
    const auto number = [&](std::size_t at) -> std::optional<std::int32_t> {
        const char sign = lowered[at];
        if (sign != '-' && sign != '+') return std::nullopt;
        std::int32_t value = 0;
        for (std::size_t k = at + 1; k < at + 7; ++k) {
            if (lowered[k] < '0' || lowered[k] > '9') return std::nullopt;
            value = value * 10 + (lowered[k] - '0');
        }
        return sign == '-' ? -value : value;
    };
    const auto x = number(1), z = number(8);
    if (!x || !z) return std::nullopt;
    return std::pair{*x, *z};
}

// A texture made smaller (import setting max_size): its own lower levels
// when it has them, else a 2x2 box.
void limit_texture(formats::AceRgbaImage& image, const std::uint32_t max_size) {
    if (max_size == 0) return;
    while ((std::max)(image.width, image.height) > max_size && (image.width > 1 || image.height > 1)) {
        const auto w = (std::max)(1u, image.width / 2), h = (std::max)(1u, image.height / 2);
        if (!image.mips.empty() && image.mips.front().size() == std::size_t{w} * h * 4) {
            image.pixels = std::move(image.mips.front());
            image.mips.erase(image.mips.begin());
        } else {
            std::vector<std::uint8_t> out(std::size_t{w} * h * 4);
            for (std::uint32_t y = 0; y < h; ++y)
                for (std::uint32_t x = 0; x < w; ++x)
                    for (int c = 0; c < 4; ++c) {
                        unsigned sum = 0, n = 0;
                        for (std::uint32_t dy = 0; dy < 2; ++dy)
                            for (std::uint32_t dx = 0; dx < 2; ++dx) {
                                const auto sx = (std::min)(image.width - 1, x * 2 + dx), sy = (std::min)(image.height - 1, y * 2 + dy);
                                sum += image.pixels[(std::size_t{sy} * image.width + sx) * 4 + c];
                                ++n;
                            }
                        out[(std::size_t{y} * w + x) * 4 + c] = static_cast<std::uint8_t>((sum + n / 2) / n);
                    }
            image.pixels = std::move(out);
            image.mips.clear();
        }
        image.width = w;
        image.height = h;
        // The file's blocks are of the old size.
        image.bc1.clear();
        image.blocks.clear();
    }
}

struct Job {
    std::string source; // relative to Content/, '/'
    fs::path file;
    Rule rule = Rule::copy;
};

struct Result {
    SourceState state;
    core::Hash128 key{};
};

} // namespace

Rule rule_for(const fs::path& file) {
    const auto name = lower(utf8(file.filename()));
    if (ends_with(name, settings_suffix)) return Rule::settings;
    const auto extension = lower(utf8(file.extension()));
    if (extension == ".s") return Rule::model;
    if (extension == ".ace" || extension == ".png" || extension == ".bmp" || extension == ".tga") return Rule::texture;
    return Rule::copy;
}

std::optional<ImportSettings> parse_import_settings(const std::string_view text, std::string& error) {
    const auto parsed = json5::parse(text);
    if (!parsed.ok()) {
        error = parsed.error;
        return std::nullopt;
    }
    if (!parsed.value->is_object()) {
        error = "an object expected";
        return std::nullopt;
    }
    ImportSettings s;
    s.text = std::string(text);
    const auto bad = [&](const json5::Value& at, const std::string& what) {
        error = at.where() + ": " + what;
        return std::nullopt;
    };
    for (const auto& [key, value] : parsed.value->members) {
        if (key == "scale") {
            if (!value.is_number() || !(value.number > 0.0)) return bad(value, "scale: a positive number expected");
            s.scale = static_cast<float>(value.number);
        } else if (key == "lod_distances") {
            if (!value.is_array()) return bad(value, "lod_distances: a list of metres expected");
            for (const auto& d : value.items) {
                if (!d.is_number()) return bad(d, "lod_distances: a number expected");
                s.lod_distances.push_back(static_cast<float>(d.number));
            }
        } else if (key == "max_size") {
            if (!value.is_number() || value.number < 0) return bad(value, "max_size: a size in texels expected");
            s.max_size = static_cast<std::uint32_t>(value.number);
        } else if (key == "mipmaps") {
            if (!value.is_boolean()) return bad(value, "mipmaps: true or false expected");
            s.mipmaps = value.boolean;
        } else if (key == "kind") {
            if (!value.is_string() || (value.string != "colour" && value.string != "data")) return bad(value, "kind: \"colour\" or \"data\" expected");
            s.kind = value.string;
        } else if (key == "compression") {
            if (!value.is_string() || (value.string != "auto" && value.string != "bc7" && value.string != "none"))
                return bad(value, "compression: \"auto\", \"bc7\" or \"none\" expected");
            s.compression = value.string;
        } else {
            return bad(value, "unknown setting \"" + key + "\"");
        }
    }
    return s;
}

bool write_file_atomically(const fs::path& file, const std::string_view bytes) {
    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    static std::atomic<unsigned> counter{0};
    std::ostringstream name;
    name << utf8(file.filename()) << ".tmp-" << std::hash<std::thread::id>{}(std::this_thread::get_id()) << "-" << counter++;
    const auto temporary = file.parent_path() / from_utf8(name.str());
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) {
            fs::remove(temporary, ec);
            return false;
        }
    }
    fs::rename(temporary, file, ec);
    if (ec) {
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

std::string manifest_bytes(const RouteManifest& m) {
    std::ostringstream out;
    out << "{ format: \"openrts-route/1\", id: " << json5::quote(m.id) << ", name: " << json5::quote(m.name)
        << ", version: " << json5::quote(m.version) << ", build: " << m.build << ", hash: \"" << hex(m.hash) << "\", start_tile: ["
        << m.start_tile_x << ", " << m.start_tile_z << "], tiles: [";
    for (std::size_t i = 0; i < m.tiles.size(); ++i) out << (i ? ", " : "") << "[" << m.tiles[i].first << ", " << m.tiles[i].second << "]";
    out << "], mounts: [";
    for (std::size_t i = 0; i < m.mounts.size(); ++i) out << (i ? ", " : "") << json5::quote(m.mounts[i]);
    out << "], converted_from: " << json5::quote(m.converted_from) << ", description: " << json5::quote(m.description) << " }\n";
    assets::Container c;
    c.type = assets::AssetType::route_manifest;
    c.type_version = manifest_version;
    c.importer = "project";
    c.importer_version = manifest_version;
    c.key = m.hash;
    c.sections.push_back({assets::fourcc("MANF"), out.str()});
    return assets::write_container(c);
}

std::optional<RouteManifest> read_manifest(const std::string_view bytes, std::string& error) {
    const auto c = assets::read_container(bytes, error);
    if (!c) return std::nullopt;
    if (c->type != assets::AssetType::route_manifest || c->type_version != manifest_version) {
        error = "not a route manifest of this version";
        return std::nullopt;
    }
    const auto* section = c->find(assets::fourcc("MANF"));
    if (!section) {
        error = "the manifest has no MANF section";
        return std::nullopt;
    }
    const auto parsed = json5::parse(section->bytes);
    if (!parsed.ok() || !parsed.value->is_object()) {
        error = "the manifest's text: " + parsed.error;
        return std::nullopt;
    }
    const auto& v = *parsed.value;
    RouteManifest m;
    const auto text = [&](const char* key) {
        const auto* x = v.find(key);
        return x && x->is_string() ? x->string : std::string{};
    };
    m.id = text("id");
    m.name = text("name");
    m.version = text("version");
    m.converted_from = text("converted_from");
    m.description = text("description");
    if (const auto* b = v.find("build")) m.build = static_cast<std::uint32_t>(b->number);
    if (const auto h = parse_hex(text("hash"))) m.hash = *h;
    if (const auto* t = v.find("start_tile"); t && t->items.size() == 2) {
        m.start_tile_x = static_cast<std::int32_t>(t->items[0].number);
        m.start_tile_z = static_cast<std::int32_t>(t->items[1].number);
    }
    if (const auto* tiles = v.find("tiles"))
        for (const auto& t : tiles->items)
            if (t.items.size() == 2) m.tiles.emplace_back(static_cast<std::int32_t>(t.items[0].number), static_cast<std::int32_t>(t.items[1].number));
    if (const auto* mounts = v.find("mounts"))
        for (const auto& x : mounts->items) m.mounts.push_back(x.string);
    return m;
}

BuildReport build_project(const Project& project, const BuildOptions& options) {
    BuildReport report;
    const auto content = project.content();
    std::error_code ec;
    if (!fs::is_directory(content, ec)) {
        report.error = utf8(content) + ": the project has no Content folder";
        return report;
    }
    report.output = !options.output.empty() ? options.output : project.output_for(options.installation);
    if (report.output.empty() || (options.output.empty() && project.output.empty() && options.installation.empty())) {
        report.error = "no installation given to build into";
        return report;
    }
    if (options.output.empty() && project.output.empty()) {
        // ROUTES_OPENRTS/<id> shows as ROUTES/<id>: not over an RTS route.
        if (fs::exists(options.installation / "ROUTES" / from_utf8(project.id), ec)) {
            report.error = "ROUTES/" + project.id + " is an installed route: give the project another id";
            return report;
        }
    }
    fs::create_directories(report.output, ec);
    if (ec) {
        report.error = utf8(report.output) + ": " + ec.message();
        return report;
    }

    const auto db_file = project.library() / "build.db";
    auto db = load_database(db_file);
    // Another output folder: nothing of the last build is there.
    if (db.output != utf8(report.output)) db.entries.clear();
    db.output = utf8(report.output);

    // The sources, and the import settings beside them.
    std::vector<Job> jobs;
    std::map<std::string, std::string> settings_text; // by the source they belong to (lower case)
    std::set<std::string> present;
    for (auto it = fs::recursive_directory_iterator(content, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto relative = utf8(fs::relative(it->path(), content, ec));
        if (relative.empty() || relative.find(".tmp-") != std::string::npos) continue;
        const auto rule = rule_for(it->path());
        if (rule == Rule::settings) {
            if (auto text = read_file(it->path())) {
                const auto target = lower(relative.substr(0, relative.size() - std::string(settings_suffix).size()));
                settings_text[target] = std::move(*text);
            }
            continue;
        }
        present.insert(relative);
        jobs.push_back({relative, it->path(), rule});
    }
    std::sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.source < b.source; });
    // A partial build: these sources only (the others keep their entries).
    std::set<std::string> only(options.only.begin(), options.only.end());
    std::vector<Job> wanted;
    for (const auto& job : jobs)
        if (only.empty() || only.contains(job.source)) wanted.push_back(job);

    std::vector<Result> results(wanted.size());
    std::atomic<std::size_t> next{0}, done{0};
    std::mutex progress_mutex;
    const auto run = [&](const Job& job) -> Result {
        Result r;
        r.state.source = job.source;
        const auto bytes = read_file(job.file);
        if (!bytes) {
            r.state.state = SourceState::State::failed;
            r.state.message = "cannot be read";
            return r;
        }
        core::HashBuilder key;
        key.add(std::uint64_t{static_cast<std::uint64_t>(job.rule)}).add(std::uint64_t{options.salt});
        key.add(core::hash128(*bytes));
        ImportSettings settings;
        if (const auto s = settings_text.find(lower(job.source)); s != settings_text.end()) {
            std::string error;
            const auto parsed = parse_import_settings(s->second, error);
            if (!parsed) {
                r.state.state = SourceState::State::failed;
                r.state.message = job.source + settings_suffix + ": " + error;
                return r;
            }
            settings = *parsed;
            key.add(std::string_view(settings.text));
        }
        // What it depends on: a shape's .sd.
        fs::path description;
        if (job.rule == Rule::model) {
            key.add(std::uint64_t{model_rule_version})
                .add(std::uint64_t{assets::msts_shape_importer_version})
                .add(std::uint64_t{assets::model_container_version});
            description = fs::path(job.file).replace_extension(".sd");
            if (!fs::exists(description, ec)) description = fs::path(job.file).replace_extension(".SD");
            if (const auto sd = fs::exists(description, ec) ? read_file(description) : std::nullopt) key.add(core::hash128(*sd));
            else description.clear();
        } else if (job.rule == Rule::texture) {
            key.add(std::uint64_t{texture_rule_version})
                .add(std::uint64_t{assets::ace_importer_version})
                .add(std::uint64_t{assets::image_importer_version})
                .add(std::uint64_t{assets::texture_container_version});
        } else {
            key.add(std::uint64_t{copy_rule_version});
        }
        key.add(std::uint64_t{assets::container_version});
        r.key = key.digest();
        const std::string output_name = job.rule == Rule::copy ? job.source : job.source + ".orc";
        const auto output = report.output / from_utf8(output_name);
        if (const auto old = db.entries.find(job.source);
            !options.rebuild && old != db.entries.end() && old->second.key == r.key && old->second.error.empty() && fs::exists(output, ec)) {
            r.state.state = SourceState::State::skipped;
            r.state.outputs = old->second.outputs;
            return r;
        }
        std::string written;
        if (job.rule == Rule::model) {
            const auto body = formats::load_binary_shape_body(std::string_view(*bytes));
            if (!body.ok()) {
                r.state.state = SourceState::State::failed;
                r.state.message = body.error;
                return r;
            }
            auto shape = formats::parse_binary_shape_model(*body.body);
            if (!shape.ok()) {
                r.state.state = SourceState::State::failed;
                r.state.message = shape.error;
                return r;
            }
            if (settings.scale != 1.0f) {
                for (auto& v : shape.vertices)
                    for (auto& p : v.position) p *= settings.scale;
                for (auto& m : shape.matrices)
                    for (int k = 9; k < 12; ++k) m.values[k] *= settings.scale;
            }
            auto model = assets::import_msts_shape(shape);
            if (!settings.lod_distances.empty()) model.level_distances = settings.lod_distances;
            if (!description.empty()) {
                if (const auto sd = formats::load_shape_description(description); sd.ok()) {
                    model.description.alternative_texture = sd.value->alternative_texture;
                    model.description.lights = sd.value->lights;
                    model.description.pickup = sd.value->pickup;
                    model.description.dyntrack_length = sd.value->dyntrack_length;
                    model.description.dyntrack_subdivision = sd.value->dyntrack_subdivision;
                }
                model.origin.dependencies.push_back(lower(utf8(fs::relative(description, content, ec))));
            }
            model.origin.source = lower(job.source);
            model.origin.key = r.key;
            written = assets::write_container(assets::model_container(model));
        } else if (job.rule == Rule::texture) {
            const auto extension = lower(utf8(job.file.extension()));
            auto texture = extension == ".ace" ? assets::import_ace(*bytes) : assets::import_image(*bytes, extension);
            if (!texture.ok()) {
                r.state.state = SourceState::State::failed;
                r.state.message = texture.error;
                return r;
            }
            limit_texture(texture.image, settings.max_size);
            if (!settings.mipmaps) {
                texture.image.mips.clear();
                texture.image.mips_from_file = false;
                texture.image.bc1.clear();
                texture.image.blocks.clear();
            }
            texture.origin.source = lower(job.source);
            texture.origin.key = r.key;
            written = assets::write_container(assets::texture_container(texture));
        } else {
            written = *bytes;
        }
        if (!write_file_atomically(output, written)) {
            r.state.state = SourceState::State::failed;
            r.state.message = utf8(output) + ": cannot be written";
            return r;
        }
        r.state.state = job.rule == Rule::copy ? SourceState::State::carried : SourceState::State::built;
        r.state.outputs = {output_name};
        return r;
    };
    const auto worker = [&] {
        for (;;) {
            if (options.cancel && options.cancel->load()) return;
            const auto i = next.fetch_add(1);
            if (i >= wanted.size()) return;
            results[i] = run(wanted[i]);
            const auto count = done.fetch_add(1) + 1;
            if (options.progress) {
                const std::lock_guard lock(progress_mutex);
                options.progress(count, wanted.size());
            }
        }
    };
    const unsigned threads = (std::max)(1u, (std::min)(options.jobs ? options.jobs : std::thread::hardware_concurrency(),
                                                       static_cast<unsigned>((std::max)(std::size_t{1}, wanted.size()))));
    {
        std::vector<std::jthread> pool;
        for (unsigned t = 1; t < threads; ++t) pool.emplace_back(worker);
        worker();
    }
    if (options.cancel && options.cancel->load()) {
        report.error = "the build was stopped";
        return report;
    }

    // The database, and what is no longer made.
    std::set<std::string> kept_outputs;
    std::set<std::string> old_outputs;
    for (const auto& [source, entry] : db.entries)
        for (const auto& o : entry.outputs) old_outputs.insert(o);
    for (const auto& r : results) {
        Entry e;
        e.key = r.key;
        e.outputs = r.state.outputs;
        if (r.state.state == SourceState::State::failed) {
            e.error = r.state.message.empty() ? "failed" : r.state.message;
            ++report.failed;
            // Its old output stays until it builds again.
            if (const auto old = db.entries.find(r.state.source); old != db.entries.end()) e.outputs = old->second.outputs;
        } else if (r.state.state == SourceState::State::skipped) {
            ++report.skipped;
        } else {
            ++report.built;
        }
        db.entries[r.state.source] = std::move(e);
        report.sources.push_back(r.state);
    }
    for (auto it = db.entries.begin(); it != db.entries.end();) {
        if (!present.contains(it->first)) it = db.entries.erase(it);
        else ++it;
    }
    for (const auto& [source, entry] : db.entries)
        for (const auto& o : entry.outputs) kept_outputs.insert(o);
    for (const auto& o : old_outputs) {
        if (kept_outputs.contains(o)) continue;
        const auto file = report.output / from_utf8(o);
        if (fs::remove(file, ec)) report.deleted.push_back(o);
        // Folders left empty go too.
        for (auto folder = file.parent_path(); folder != report.output && fs::is_directory(folder, ec) && fs::is_empty(folder, ec);
             folder = folder.parent_path())
            fs::remove(folder, ec);
    }

    // The build's hash: every source's key, in order.
    core::HashBuilder all;
    for (const auto& [source, entry] : db.entries) all.add(std::string_view(source)).add(entry.key);
    report.hash = all.digest();
    ++db.build;
    write_file_atomically(db_file, database_text(db));

    // The manifest, last.
    RouteManifest m;
    m.id = project.id;
    m.name = project.name;
    m.version = options.version;
    m.build = db.build;
    m.hash = report.hash;
    m.start_tile_x = project.start_tile_x;
    m.start_tile_z = project.start_tile_z;
    m.mounts = project.mounts;
    m.converted_from = project.converted_from;
    for (const auto& source : present) {
        const auto slash = source.find('/');
        const auto folder = lower(source.substr(0, slash == std::string::npos ? 0 : slash));
        const auto name = source.substr(source.rfind('/') + 1);
        if (folder == "world")
            if (const auto tile = world_tile(name)) m.tiles.push_back(*tile);
        if (slash == std::string::npos && m.description.empty() && ends_with(lower(source), ".trk"))
            if (const auto text = read_file(content / from_utf8(source))) m.description = *text;
    }
    std::sort(m.tiles.begin(), m.tiles.end());
    if (!write_file_atomically(report.output / "route.orc", manifest_bytes(m))) report.error = utf8(report.output / "route.orc") + ": cannot be written";
    return report;
}

bool pack_built_route(const fs::path& built, std::string& error) {
    std::error_code ec;
    if (!fs::is_directory(built, ec)) {
        error = utf8(built) + ": not built";
        return false;
    }
    auto archive = built;
    archive += ".zip";
    core::ZipWriter zip(archive);
    for (auto it = fs::recursive_directory_iterator(built, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto bytes = read_file(it->path());
        if (!bytes) {
            error = utf8(it->path()) + ": cannot be read";
            return false;
        }
        const auto name = utf8(fs::relative(it->path(), built, ec));
        // Built containers are compressed already.
        const auto method = ends_with(lower(name), ".orc") ? core::ZipMethod::stored : core::ZipMethod::zstd;
        if (!zip.add(name, *bytes, {.method = method})) {
            error = zip.error();
            return false;
        }
    }
    if (!zip.finish()) {
        error = zip.error();
        return false;
    }
    return true;
}

} // namespace openrts::project
