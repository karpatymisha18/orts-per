#include <openrts/assets/container.hpp>
#include <openrts/assets/texture.hpp>

#include <cstring>
#include <type_traits>

#include <openrts/core/zip_archive.hpp>

namespace openrts::assets {

namespace {

constexpr std::size_t header_size = 64;
constexpr std::size_t entry_size = 48;
constexpr std::uint32_t stored = 0, zstd = 1;

class Writer {
public:
    template <class T>
    void put(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        out.append(reinterpret_cast<const char*>(&value), sizeof(T));
    }
    void text(std::string_view s) {
        put(static_cast<std::uint32_t>(s.size()));
        out.append(s);
    }
    template <class T>
    void pods(const std::vector<T>& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        put(static_cast<std::uint32_t>(v.size()));
        if (!v.empty()) out.append(reinterpret_cast<const char*>(v.data()), v.size() * sizeof(T));
    }
    std::string out;
};

class Reader {
public:
    explicit Reader(std::string_view bytes) : in_(bytes) {}
    template <class T>
    T get() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        if (at_ + sizeof(T) > in_.size()) {
            bad = true;
            return value;
        }
        std::memcpy(&value, in_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return value;
    }
    std::string text() {
        const auto n = get<std::uint32_t>();
        if (bad || at_ + n > in_.size()) {
            bad = true;
            return {};
        }
        std::string s(in_.substr(at_, n));
        at_ += n;
        return s;
    }
    template <class T>
    void pods(std::vector<T>& v) {
        const auto n = get<std::uint32_t>();
        if (bad || n > (in_.size() - at_) / (sizeof(T) ? sizeof(T) : 1)) {
            bad = true;
            return;
        }
        v.resize(n);
        if (n) std::memcpy(v.data(), in_.data() + at_, n * sizeof(T));
        at_ += n * sizeof(T);
    }
    [[nodiscard]] bool done() const { return !bad && at_ == in_.size(); }
    bool bad = false;

private:
    std::string_view in_;
    std::size_t at_ = 0;
};

void put_u16(std::string& s, std::size_t at, std::uint16_t v) { std::memcpy(s.data() + at, &v, 2); }
void put_u32(std::string& s, std::size_t at, std::uint32_t v) { std::memcpy(s.data() + at, &v, 4); }
void put_u64(std::string& s, std::size_t at, std::uint64_t v) { std::memcpy(s.data() + at, &v, 8); }
template <class T>
T get_at(std::string_view s, std::size_t at) {
    T v{};
    std::memcpy(&v, s.data() + at, sizeof(T));
    return v;
}

std::string align16(std::string s) {
    s.resize((s.size() + 15) / 16 * 16, '\0');
    return s;
}

} // namespace

const ContainerSection* Container::find(const std::uint32_t code) const noexcept {
    for (const auto& s : sections)
        if (s.fourcc == code) return &s;
    return nullptr;
}

std::string write_container(const Container& c, const int zstd_level) {
    std::string out(header_size + entry_size * c.sections.size(), '\0');
    put_u32(out, 0, container_magic);
    put_u16(out, 4, container_version);
    put_u16(out, 6, static_cast<std::uint16_t>(c.type));
    put_u32(out, 8, c.type_version);
    put_u32(out, 12, c.importer_version);
    std::memcpy(out.data() + 16, c.importer.data(), (std::min)(c.importer.size(), std::size_t{15}));
    put_u64(out, 32, c.key[0]);
    put_u64(out, 40, c.key[1]);
    put_u32(out, 48, static_cast<std::uint32_t>(c.sections.size()));
    put_u32(out, 52, static_cast<std::uint32_t>(header_size));
    out = align16(std::move(out));
    for (std::size_t i = 0; i < c.sections.size(); ++i) {
        const auto& s = c.sections[i];
        std::uint32_t method = stored;
        std::string body;
        if (s.compress && s.bytes.size() > 256) {
            if (auto packed = core::compress_bytes(s.bytes, core::ZipMethod::zstd, zstd_level); packed && packed->size() < s.bytes.size()) {
                body = std::move(*packed);
                method = zstd;
            }
        }
        if (method == stored) body = s.bytes;
        const std::size_t entry = header_size + i * entry_size;
        put_u32(out, entry, s.fourcc);
        put_u32(out, entry + 4, method);
        put_u64(out, entry + 8, out.size());
        put_u64(out, entry + 16, body.size());
        put_u64(out, entry + 24, s.bytes.size());
        put_u64(out, entry + 32, core::hash64(s.bytes));
        out += body;
        out = align16(std::move(out));
    }
    return out;
}

namespace {

std::optional<Container> read(const std::string_view bytes, std::string& error, const bool sections) {
    if (bytes.size() < header_size || get_at<std::uint32_t>(bytes, 0) != container_magic) {
        error = "not an .orc container";
        return std::nullopt;
    }
    if (get_at<std::uint16_t>(bytes, 4) != container_version) {
        error = "an .orc container of another version";
        return std::nullopt;
    }
    Container c;
    c.type = static_cast<AssetType>(get_at<std::uint16_t>(bytes, 6));
    c.type_version = get_at<std::uint32_t>(bytes, 8);
    c.importer_version = get_at<std::uint32_t>(bytes, 12);
    c.importer.assign(bytes.data() + 16, strnlen(bytes.data() + 16, 15));
    c.key = {get_at<std::uint64_t>(bytes, 32), get_at<std::uint64_t>(bytes, 40)};
    const auto count = get_at<std::uint32_t>(bytes, 48);
    const auto table = get_at<std::uint32_t>(bytes, 52);
    if (table < header_size || table + static_cast<std::uint64_t>(count) * entry_size > bytes.size()) {
        error = "the .orc container's section table is out of the file";
        return std::nullopt;
    }
    if (!sections) return c;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entry = table + i * entry_size;
        ContainerSection s;
        s.fourcc = get_at<std::uint32_t>(bytes, entry);
        const auto method = get_at<std::uint32_t>(bytes, entry + 4);
        const auto offset = get_at<std::uint64_t>(bytes, entry + 8);
        const auto size = get_at<std::uint64_t>(bytes, entry + 16);
        const auto real = get_at<std::uint64_t>(bytes, entry + 24);
        const auto check = get_at<std::uint64_t>(bytes, entry + 32);
        if (offset > bytes.size() || size > bytes.size() - offset) {
            error = "an .orc section is out of the file";
            return std::nullopt;
        }
        const auto body = bytes.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
        if (method == stored) {
            s.bytes.assign(body);
        } else if (method == zstd) {
            std::string why;
            auto unpacked = core::decompress_bytes(body, core::ZipMethod::zstd, real, why);
            if (!unpacked) {
                error = "an .orc section does not unpack: " + why;
                return std::nullopt;
            }
            s.bytes = std::move(*unpacked);
        } else {
            error = "an .orc section has an unknown compression";
            return std::nullopt;
        }
        if (s.bytes.size() != real || core::hash64(s.bytes) != check) {
            error = "an .orc section's checksum does not match";
            return std::nullopt;
        }
        s.compress = method == zstd;
        c.sections.push_back(std::move(s));
    }
    return c;
}

} // namespace

std::optional<Container> read_container(const std::string_view bytes, std::string& error) { return read(bytes, error, true); }
std::optional<Container> read_container_header(const std::string_view bytes, std::string& error) { return read(bytes, error, false); }

// --- the model -----------------------------------------------------------------

namespace {

constexpr auto sec_vertices = fourcc("VERT");
constexpr auto sec_indices = fourcc("INDX");
constexpr auto sec_nodes = fourcc("NODE");
constexpr auto sec_materials = fourcc("MATL");
constexpr auto sec_images = fourcc("IMAG");
constexpr auto sec_draws = fourcc("DRAW");
constexpr auto sec_animations = fourcc("ANIM");
constexpr auto sec_pickup = fourcc("PICK"); // the .sd's ESD_Pickup_Object, when it has one
constexpr auto sec_misc = fourcc("MISC"); // level distances, wheels, bounds, tangents
constexpr auto sec_description = fourcc("DESC");
constexpr auto sec_origin = fourcc("ORIG");

struct PackedDraw {
    std::uint32_t first_index, index_count, material;
    std::int32_t node;
    std::uint32_t level;
};

} // namespace

Container model_container(const Model& m) {
    Container c;
    c.type = AssetType::model;
    c.type_version = model_container_version;
    c.importer = m.origin.importer;
    c.importer_version = m.origin.importer_version;
    c.key = m.origin.key;
    {
        Writer w;
        w.pods(m.vertices);
        c.sections.push_back({sec_vertices, std::move(w.out)});
    }
    {
        Writer w;
        w.pods(m.indices);
        c.sections.push_back({sec_indices, std::move(w.out)});
    }
    {
        Writer w;
        w.put(static_cast<std::uint32_t>(m.nodes.size()));
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            w.text(m.nodes[i].name);
            for (const float v : m.nodes[i].values) w.put(v);
            w.put(i < m.parents.size() ? m.parents[i] : -1);
        }
        c.sections.push_back({sec_nodes, std::move(w.out)});
    }
    {
        Writer w;
        w.put(static_cast<std::uint32_t>(m.materials.size()));
        for (const auto& x : m.materials) {
            w.text(x.name);
            w.text(x.shader);
            w.put(x.flags);
            w.put(x.z_bias);
            w.put(x.alpha_test);
            w.put(x.z_buffer);
            w.put(x.texture_count);
            w.put(static_cast<std::uint32_t>(x.textures.size()));
            for (const auto& t : x.textures) {
                w.put(t.image);
                w.text(t.filter);
                w.put(t.mip_bias);
            }
            w.put(static_cast<std::uint8_t>(x.vertex_state));
            w.put(x.node);
            w.put(x.light_material);
            w.put(x.light_config);
            w.put(x.vertex_flags);
        }
        c.sections.push_back({sec_materials, std::move(w.out)});
    }
    {
        Writer w;
        w.put(static_cast<std::uint32_t>(m.images.size()));
        for (const auto& s : m.images) w.text(s);
        c.sections.push_back({sec_images, std::move(w.out)});
    }
    {
        Writer w;
        std::vector<PackedDraw> draws;
        draws.reserve(m.draws.size());
        for (const auto& d : m.draws) draws.push_back({d.first_index, d.index_count, d.material, d.node, d.level});
        w.pods(draws);
        c.sections.push_back({sec_draws, std::move(w.out)});
    }
    {
        Writer w;
        w.put(static_cast<std::uint32_t>(m.animations.size()));
        for (const auto& a : m.animations) {
            w.put(a.frame_count);
            w.put(a.frame_rate);
            w.put(static_cast<std::uint32_t>(a.nodes.size()));
            for (const auto& n : a.nodes) {
                w.text(n.name);
                w.put(n.matrix_index);
                w.pods(n.positions);
                w.pods(n.rotations);
            }
        }
        c.sections.push_back({sec_animations, std::move(w.out)});
    }
    {
        Writer w;
        w.pods(m.level_distances);
        w.pods(m.wheels);
        w.put(m.bounds_low);
        w.put(m.bounds_high);
        w.pods(m.tangents);
        c.sections.push_back({sec_misc, std::move(w.out)});
    }
    {
        Writer w;
        w.put(m.description.alternative_texture);
        w.put(static_cast<std::uint32_t>(m.description.lights.size()));
        for (const auto& l : m.description.lights) {
            w.put(l.position);
            w.put(l.points_to);
            w.put(l.radius);
            w.put(l.colour);
            w.text(l.flags);
            w.put(l.distance);
            w.put(l.attenuation);
            w.put(l.spot_exponent);
            w.put(l.source_radius);
            w.put(l.auto_when_world_lit);
            w.put(l.light_fade);
            w.put(l.array_count);
            w.put(l.array_step);
            w.put(l.candela);
            w.put(l.lumens);
            w.put(l.kelvin);
            w.text(l.name);
            w.put(static_cast<std::int32_t>(l.shadow_priority));
        }
        w.put(m.description.dyntrack_length);
        w.put(m.description.dyntrack_subdivision);
        c.sections.push_back({sec_description, std::move(w.out)});
    }
    {
        Writer w;
        const auto& p = m.description.pickup;
        w.put(static_cast<std::uint32_t>(p ? 1u : 0u));
        if (p) {
            w.put(p->type);
            w.put(p->type_value);
            w.put(p->speed_min);
            w.put(p->speed_max);
            w.put(p->capacity);
            w.put(p->speed);
            w.text(p->cargo);
            w.put(p->length);
            w.put(p->margin);
            w.pods(p->points);
            w.put(static_cast<std::uint32_t>(p->area ? 1u : 0u));
            if (p->area) {
                w.put(p->area->low);
                w.put(p->area->high);
            }
            w.put(static_cast<std::uint32_t>(p->table.size()));
            for (const auto& item : p->table) {
                w.put(item.loading);
                w.text(item.cargo);
                w.text(item.object);
                w.put(static_cast<std::int32_t>(item.count));
                w.put(item.mass);
            }
            w.put(static_cast<std::int32_t>(p->crane_type));
            w.put(static_cast<std::int32_t>(p->crane_oriented));
            w.put(static_cast<std::uint32_t>(p->crane_nodes ? 1u : 0u));
            if (p->crane_nodes) {
                w.text(p->crane_nodes->bridge);
                w.text(p->crane_nodes->cabin);
                w.text(p->crane_nodes->winch);
                w.text(p->crane_nodes->hook);
                w.put(p->crane_nodes->hook_height);
            }
            w.put(static_cast<std::uint32_t>(p->from_world ? 1u : 0u));
        }
        c.sections.push_back({sec_pickup, std::move(w.out)});
    }
    {
        Writer w;
        w.text(m.origin.source);
        w.put(static_cast<std::uint32_t>(m.origin.dependencies.size()));
        for (const auto& d : m.origin.dependencies) w.text(d);
        c.sections.push_back({sec_origin, std::move(w.out), false});
    }
    return c;
}

std::optional<Model> model_from_container(const Container& c, std::string& error) {
    if (c.type != AssetType::model || c.type_version != model_container_version) {
        error = "not a model of this version";
        return std::nullopt;
    }
    Model m;
    m.origin.importer = c.importer;
    m.origin.importer_version = c.importer_version;
    m.origin.key = c.key;
    const auto section = [&](std::uint32_t code) -> std::string_view {
        const auto* s = c.find(code);
        return s ? std::string_view(s->bytes) : std::string_view{};
    };
    bool ok = true;
    const auto finish = [&](Reader& r) { ok = ok && r.done(); };
    {
        Reader r(section(sec_vertices));
        r.pods(m.vertices);
        finish(r);
    }
    {
        Reader r(section(sec_indices));
        r.pods(m.indices);
        finish(r);
    }
    {
        Reader r(section(sec_nodes));
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) {
            NodeMatrix node;
            node.name = r.text();
            for (float& v : node.values) v = r.get<float>();
            m.nodes.push_back(std::move(node));
            m.parents.push_back(r.get<std::int32_t>());
        }
        finish(r);
    }
    {
        Reader r(section(sec_materials));
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) {
            Material x;
            x.name = r.text();
            x.shader = r.text();
            x.flags = r.get<std::uint32_t>();
            x.z_bias = r.get<float>();
            x.alpha_test = r.get<std::uint32_t>();
            x.z_buffer = r.get<std::uint32_t>();
            x.texture_count = r.get<std::uint32_t>();
            const auto slots = r.get<std::uint32_t>();
            for (std::uint32_t k = 0; k < slots && !r.bad; ++k) {
                TextureSlot t;
                t.image = r.get<std::uint32_t>();
                t.filter = r.text();
                t.mip_bias = r.get<float>();
                x.textures.push_back(std::move(t));
            }
            x.vertex_state = r.get<std::uint8_t>() != 0;
            x.node = r.get<std::int32_t>();
            x.light_material = r.get<std::int32_t>();
            x.light_config = r.get<std::uint32_t>();
            x.vertex_flags = r.get<std::uint32_t>();
            m.materials.push_back(std::move(x));
        }
        finish(r);
    }
    {
        Reader r(section(sec_images));
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) m.images.push_back(r.text());
        finish(r);
    }
    {
        Reader r(section(sec_draws));
        std::vector<PackedDraw> draws;
        r.pods(draws);
        for (const auto& d : draws)
            m.draws.push_back({.first_index = d.first_index, .index_count = d.index_count, .material = d.material, .node = d.node,
                               .level = static_cast<std::uint8_t>(d.level)});
        finish(r);
    }
    {
        Reader r(section(sec_animations));
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) {
            Animation a;
            a.frame_count = r.get<std::uint32_t>();
            a.frame_rate = r.get<std::uint32_t>();
            const auto nodes = r.get<std::uint32_t>();
            for (std::uint32_t k = 0; k < nodes && !r.bad; ++k) {
                formats::ShapeAnimationNode node;
                node.name = r.text();
                node.matrix_index = r.get<std::int32_t>();
                r.pods(node.positions);
                r.pods(node.rotations);
                a.nodes.push_back(std::move(node));
            }
            m.animations.push_back(std::move(a));
        }
        finish(r);
    }
    {
        Reader r(section(sec_misc));
        r.pods(m.level_distances);
        r.pods(m.wheels);
        m.bounds_low = r.get<std::array<float, 3>>();
        m.bounds_high = r.get<std::array<float, 3>>();
        r.pods(m.tangents);
        finish(r);
    }
    {
        Reader r(section(sec_description));
        m.description.alternative_texture = r.get<std::uint32_t>();
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) {
            formats::ShapeLight l;
            l.position = r.get<std::array<float, 3>>();
            l.points_to = r.get<std::array<float, 3>>();
            l.radius = r.get<std::array<float, 2>>();
            l.colour = r.get<std::uint32_t>();
            l.flags = r.text();
            l.distance = r.get<float>();
            l.attenuation = r.get<std::array<float, 3>>();
            l.spot_exponent = r.get<float>();
            l.source_radius = r.get<float>();
            l.auto_when_world_lit = r.get<float>();
            l.light_fade = r.get<float>();
            l.array_count = r.get<std::uint32_t>();
            l.array_step = r.get<std::array<float, 3>>();
            l.candela = r.get<float>();
            l.lumens = r.get<float>();
            l.kelvin = r.get<float>();
            l.name = r.text();
            l.shadow_priority = r.get<std::int32_t>();
            m.description.lights.push_back(std::move(l));
        }
        m.description.dyntrack_length = r.get<float>();
        m.description.dyntrack_subdivision = r.get<float>();
        finish(r);
    }
    {
        Reader r(section(sec_pickup));
        if (r.get<std::uint32_t>() != 0) {
            formats::PickupDescription p;
            p.type = r.get<std::uint16_t>();
            p.type_value = r.get<float>();
            p.speed_min = r.get<float>();
            p.speed_max = r.get<float>();
            p.capacity = r.get<float>();
            p.speed = r.get<float>();
            p.cargo = r.text();
            p.length = r.get<float>();
            p.margin = r.get<float>();
            r.pods(p.points);
            if (r.get<std::uint32_t>() != 0) {
                formats::CargoBox box;
                box.low = r.get<std::array<float, 3>>();
                box.high = r.get<std::array<float, 3>>();
                p.area = box;
            }
            const auto items = r.get<std::uint32_t>();
            for (std::uint32_t i = 0; i < items && !r.bad; ++i) {
                formats::PickupDescription::Item item;
                item.loading = r.get<std::uint32_t>();
                item.cargo = r.text();
                item.object = r.text();
                item.count = r.get<std::int32_t>();
                item.mass = r.get<float>();
                p.table.push_back(std::move(item));
            }
            p.crane_type = r.get<std::int32_t>();
            p.crane_oriented = r.get<std::int32_t>();
            if (r.get<std::uint32_t>() != 0) {
                formats::PickupDescription::CraneNodes nodes;
                nodes.bridge = r.text();
                nodes.cabin = r.text();
                nodes.winch = r.text();
                nodes.hook = r.text();
                nodes.hook_height = r.get<float>();
                p.crane_nodes = std::move(nodes);
            }
            p.from_world = r.get<std::uint32_t>() != 0;
            m.description.pickup = std::move(p);
        }
        finish(r);
    }
    {
        Reader r(section(sec_origin));
        m.origin.source = r.text();
        const auto n = r.get<std::uint32_t>();
        for (std::uint32_t i = 0; i < n && !r.bad; ++i) m.origin.dependencies.push_back(r.text());
        finish(r);
    }
    if (!ok) {
        error = "a model section is malformed";
        return std::nullopt;
    }
    return m;
}

} // namespace openrts::assets

// ---- textures ----------------------------------------------------------

namespace openrts::assets {

namespace {

constexpr auto sec_image = fourcc("TIMG"); // size, flags, level 0's RGBA8
constexpr auto sec_mips = fourcc("TMIP");  // RGBA8 levels 1..
constexpr auto sec_bc1 = fourcc("TBC1");   // a DXT1 ACE's own blocks
constexpr auto sec_blocks = fourcc("TBLK"); // openRTS's block-compressed levels
constexpr auto sec_texture_origin = fourcc("TORG");

void put_levels(Writer& w, const std::vector<std::vector<std::uint8_t>>& levels) {
    w.put(static_cast<std::uint32_t>(levels.size()));
    for (const auto& level : levels) w.pods(level);
}

void get_levels(Reader& r, std::vector<std::vector<std::uint8_t>>& levels) {
    const auto n = r.get<std::uint32_t>();
    if (n > 64) {
        r.bad = true;
        return;
    }
    levels.resize(n);
    for (auto& level : levels) r.pods(level);
}

} // namespace

Container texture_container(const Texture& t) {
    Container c;
    c.type = AssetType::texture;
    c.type_version = texture_container_version;
    c.importer = t.origin.importer;
    c.importer_version = t.origin.importer_version;
    c.key = t.origin.key;
    const auto& image = t.image;
    {
        Writer w;
        w.put(image.width);
        w.put(image.height);
        w.put(static_cast<std::uint32_t>(image.mips_from_file ? 1u : 0u));
        w.put(static_cast<std::uint32_t>(image.block_format));
        w.pods(image.pixels);
        c.sections.push_back({sec_image, std::move(w.out)});
    }
    {
        Writer w;
        put_levels(w, image.mips);
        c.sections.push_back({sec_mips, std::move(w.out)});
    }
    {
        Writer w;
        put_levels(w, image.bc1);
        c.sections.push_back({sec_bc1, std::move(w.out)});
    }
    {
        Writer w;
        put_levels(w, image.blocks);
        c.sections.push_back({sec_blocks, std::move(w.out)});
    }
    {
        Writer w;
        w.text(t.origin.source);
        c.sections.push_back({sec_texture_origin, std::move(w.out), false});
    }
    return c;
}

std::optional<Texture> texture_from_container(const Container& c, std::string& error) {
    if (c.type != AssetType::texture || c.type_version != texture_container_version) {
        error = "not a texture of this version";
        return std::nullopt;
    }
    Texture t;
    t.origin.importer = c.importer;
    t.origin.importer_version = c.importer_version;
    t.origin.key = c.key;
    bool ok = true;
    const auto section = [&](std::uint32_t code) -> std::string_view {
        const auto* s = c.find(code);
        if (!s) ok = false;
        return s ? std::string_view(s->bytes) : std::string_view{};
    };
    auto& image = t.image;
    {
        Reader r(section(sec_image));
        image.width = r.get<std::uint32_t>();
        image.height = r.get<std::uint32_t>();
        image.mips_from_file = r.get<std::uint32_t>() != 0;
        image.block_format = static_cast<formats::BlockFormat>(r.get<std::uint32_t>());
        r.pods(image.pixels);
        ok = ok && r.done() && image.pixels.size() == std::size_t{image.width} * image.height * 4;
    }
    {
        Reader r(section(sec_mips));
        get_levels(r, image.mips);
        ok = ok && r.done();
    }
    {
        Reader r(section(sec_bc1));
        get_levels(r, image.bc1);
        ok = ok && r.done();
    }
    {
        Reader r(section(sec_blocks));
        get_levels(r, image.blocks);
        ok = ok && r.done();
    }
    {
        Reader r(section(sec_texture_origin));
        t.origin.source = r.text();
        ok = ok && r.done();
    }
    if (!ok) {
        error = "a texture section is malformed";
        return std::nullopt;
    }
    return t;
}

} // namespace openrts::assets
