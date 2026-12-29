#include "omsi_import.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <utility>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>

namespace openrts::zds {
namespace {

class Reader {
public:
    explicit Reader(const std::string& bytes) : bytes_(bytes) {}
    bool read_u8(std::uint8_t& v) { if (!need(1)) return false; v = static_cast<std::uint8_t>(bytes_[pos_++]); return true; }
    bool read_u16(std::uint16_t& v) { if (!need(2)) return false; v = u16(pos_); pos_ += 2; return true; }
    bool read_u32(std::uint32_t& v) { if (!need(4)) return false; v = u32(pos_); pos_ += 4; return true; }
    bool read_f32(float& v) { std::uint32_t n{}; if (!read_u32(n)) return false; v = std::bit_cast<float>(n); return std::isfinite(v); }
    bool skip(std::size_t n) { if (!need(n)) return false; pos_ += n; return true; }
    bool read_string8(std::string& s) {
        std::uint8_t n{}; if (!read_u8(n) || !need(n)) return false;
        s.assign(bytes_.data() + pos_, n); pos_ += n; return true;
    }
    [[nodiscard]] bool done() const { return pos_ >= bytes_.size(); }
    [[nodiscard]] std::size_t position() const { return pos_; }
private:
    bool need(std::size_t n) const { return n <= bytes_.size() - pos_; }
    std::uint16_t u16(std::size_t p) const {
        return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes_[p])) |
               static_cast<std::uint16_t>(static_cast<unsigned char>(bytes_[p + 1]) << 8);
    }
    std::uint32_t u32(std::size_t p) const {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes_[p])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes_[p + 1])) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes_[p + 2])) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes_[p + 3])) << 24);
    }
    const std::string& bytes_;
    std::size_t pos_{};
};

struct O3DVertex { float p[3]{}, n[3]{}, uv[2]{}; };

bool read_count(Reader& r, const std::uint8_t version, std::uint32_t& count) {
    if (version >= 3) return r.read_u32(count);
    std::uint16_t n{}; if (!r.read_u16(n)) return false; count = n; return true;
}

float fraction(float v) { return v - std::floor(v); }

void unscramble(std::vector<O3DVertex>& vertices, const std::uint8_t version,
                const std::uint8_t flags, const std::uint32_t key) {
    if (version < 4 || key == 0xffffffffu) return;
    std::uint32_t state = (key + version - 4u + ((flags & 2u) ? 0x17du : 0u)) % 0xfde8u;
    const std::uint32_t n = static_cast<std::uint32_t>(vertices.size()) % 0xfde8u;
    std::uint32_t b = 0;
    for (auto& v : vertices) {
        if (key == 0) state = (flags & 2u) ? 0x130u : 0u;
        state = (state * n + n * b) % 8000u;
        const float product = std::abs(fraction(v.p[0]) * fraction(v.p[1]) * fraction(v.p[2]));
        b = static_cast<std::uint32_t>(product * 600.0f) % 256u;

        if (state < 1000u) std::swap(v.p[0], v.p[1]);
        else if (state < 3000u) std::swap(v.p[0], v.p[2]);
        else if (state > 7000u) std::swap(v.p[1], v.p[2]);

        if (state % 4u == 0) v.n[0] = -v.n[0];
        if (state % 6u == 0) v.n[1] = -v.n[1];
        if (state % 7u == 0) v.n[2] = -v.n[2];
        if (state < 600u) std::swap(v.n[1], v.n[2]);
        else if (state > 4500u) std::swap(v.n[0], v.n[1]);
        else if (state > 6500u) std::swap(v.n[0], v.n[2]);

        if (state % 5u == 0) v.uv[0] += static_cast<float>((state % 100u) * (state % 100u)) / 10000.0f;
        if (state % 3u == 0) v.uv[1] += static_cast<float>((state % 50u) * (state % 50u)) / 2500.0f;
    }
}

OmsiImportResult read_o3d(const std::filesystem::path& file, float scale) {
    OmsiImportResult result;
    std::ifstream in(file, std::ios::binary);
    if (!in) { result.error = "cannot open OMSI O3D file: " + file.string(); return result; }
    const std::string bytes(std::istreambuf_iterator<char>(in), {});
    if (bytes.size() < 3 || static_cast<unsigned char>(bytes[0]) != 0x84 ||
        static_cast<unsigned char>(bytes[1]) != 0x19) {
        result.error = "invalid O3D signature (expected 84 19)"; return result;
    }
    Reader r(bytes);
    std::uint8_t magic0{}, magic1{}, version{}, flags{};
    if (!r.read_u8(magic0) || !r.read_u8(magic1) || !r.read_u8(version) ||
        (version != 1 && version != 3 && version != 4 && version != 5 && version != 7)) {
        result.error = "unsupported or truncated OMSI O3D version"; return result;
    }
    if (version >= 3 && !r.read_u8(flags)) { result.error = "truncated O3D header"; return result; }
    std::uint32_t key = 0xffffffffu;
    if (version >= 4 && !r.read_u32(key)) { result.error = "truncated O3D key"; return result; }

    std::vector<O3DVertex> vertices;
    struct Face { std::uint32_t i[3]; std::uint16_t material; };
    std::vector<Face> faces;
    bool got_vertices = false, got_faces = false, got_materials = false;
    // Sections are tagged. Unknown bytes are skipped one at a time, as OMSI
    // content may contain padding/junk between known sections.
    while (!r.done()) {
        std::uint8_t tag{};
        if (!r.read_u8(tag)) break;
        if (tag == 0x17) {
            std::uint32_t count{};
            if (!read_count(r, version, count) || count > 20'000'000u) { result.error = "invalid O3D vertex count"; return result; }
            vertices.resize(count);
            for (auto& v : vertices) {
                for (float& value : v.p) if (!r.read_f32(value)) { result.error = "truncated O3D vertex positions"; return result; }
                for (float& value : v.n) if (!r.read_f32(value)) { result.error = "truncated O3D vertex normals"; return result; }
                for (float& value : v.uv) if (!r.read_f32(value)) { result.error = "truncated O3D UV coordinates"; return result; }
            }
            got_vertices = true;
        } else if (tag == 0x49) {
            std::uint32_t count{};
            if (!read_count(r, version, count) || count > 40'000'000u) { result.error = "invalid O3D triangle count"; return result; }
            faces.resize(count);
            const bool wide = version >= 3 && (flags & 1u);
            for (auto& f : faces) {
                for (auto& index : f.i) {
                    if (wide) { if (!r.read_u32(index)) { result.error = "truncated O3D indices"; return result; } }
                    else { std::uint16_t n{}; if (!r.read_u16(n)) { result.error = "truncated O3D indices"; return result; } index = n; }
                }
                if (!r.read_u16(f.material)) { result.error = "truncated O3D material index"; return result; }
            }
            got_faces = true;
        } else if (tag == 0x26) {
            std::uint16_t count{};
            if (!r.read_u16(count) || count > 4096) { result.error = "invalid O3D material count"; return result; }
            for (std::uint16_t i = 0; i < count; ++i) {
                if (!r.skip(11u * sizeof(float))) { result.error = "truncated O3D material data"; return result; }
                std::string name;
                if (!r.read_string8(name)) { result.error = "truncated O3D material name"; return result; }
            }
            got_materials = true;
        } else if (tag == 0x79) {
            if (!r.skip(16u * sizeof(float))) { result.error = "truncated O3D pivot matrix"; return result; }
        } else if (tag == 0x54) {
            std::uint16_t bones{};
            if (!r.read_u16(bones) || bones > 4096) { result.error = "invalid O3D bone count"; return result; }
            for (std::uint16_t i = 0; i < bones; ++i) {
                std::string name; std::uint16_t weights{};
                if (!r.read_string8(name) || !r.read_u16(weights) || weights > 65535) { result.error = "invalid O3D bone record"; return result; }
                for (std::uint16_t j = 0; j < weights; ++j) {
                    std::uint32_t index{}; float weight{};
                    if (version >= 3 && (flags & 1u)) { if (!r.read_u32(index)) { result.error = "truncated O3D bone weights"; return result; } }
                    else { std::uint16_t n{}; if (!r.read_u16(n)) { result.error = "truncated O3D bone weights"; return result; } index = n; }
                    if (!r.read_f32(weight)) { result.error = "truncated O3D bone weights"; return result; }
                }
            }
            result.warnings.push_back("OMSI O3D bones were found; skeletal animation is not yet transferred to MSTS.");
        }
        // Unknown bytes are intentionally tolerated, matching the OMSI
        // loader's tagged-section scan.
    }
    if (!got_vertices || !got_faces) { result.error = "O3D is missing its vertex or triangle section"; return result; }
    unscramble(vertices, version, flags, key);
    formats::ZdsMesh mesh;
    for (const auto& f : faces) {
        if (f.i[0] >= vertices.size() || f.i[1] >= vertices.size() || f.i[2] >= vertices.size()) {
            result.error = "O3D triangle references a vertex outside the vertex array"; return result;
        }
        std::array<std::uint32_t, 3> face{}, uv{};
        for (std::size_t k = 0; k < 3; ++k) {
            const auto& v = vertices[f.i[k]];
            face[k] = static_cast<std::uint32_t>(mesh.vertices.size());
            uv[k] = static_cast<std::uint32_t>(mesh.uvs.size());
            // OMSI: X right, Y up, Z forward. ZDS writer then maps X/Z/Y
            // into MSTS axes, so store OMSI's axes here unchanged.
            mesh.vertices.push_back({v.p[0] * scale, v.p[2] * scale, v.p[1] * scale});
            mesh.uvs.push_back({v.uv[0], 1.0f - v.uv[1]});
        }
        mesh.faces.push_back(face);
        mesh.uv_faces.push_back(uv);
    }
    if (mesh.faces.empty()) { result.error = "O3D contains no triangles"; return result; }
    result.model.meshes.push_back(std::move(mesh));
    if (!got_materials) result.warnings.push_back("O3D has no embedded material section; exporting geometry without material assignments.");
    result.warnings.push_back("OMSI material properties and texture references are not yet mapped to MSTS ACE materials.");
    return result;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::vector<std::filesystem::path> config_meshes(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file, std::ios::binary);
    if (!in) { error = "cannot open OMSI config: " + file.string(); return {}; }
    std::string text(std::istreambuf_iterator<char>(in), {});
    // The standard OMSI object configs are ANSI/UTF-8 keyword blocks. A UTF-16
    // file is not silently misparsed; tell the user what needs conversion.
    if (text.size() >= 2 && static_cast<unsigned char>(text[0]) == 0xff &&
        static_cast<unsigned char>(text[1]) == 0xfe) {
        error = "UTF-16LE SCO/CFG is not supported yet; save the config as ANSI or UTF-8."; return {};
    }
    std::vector<std::filesystem::path> paths;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const auto end = text.find_first_of("\r\n", pos);
        const auto line_end = end == std::string::npos ? text.size() : end;
        std::string line = text.substr(pos, line_end - pos);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(line.begin());
        if (lower(line) == "[mesh]") {
            std::size_t value_start = line_end;
            while (value_start < text.size() && (text[value_start] == '\r' || text[value_start] == '\n')) ++value_start;
            const auto value_end = text.find_first_of("\r\n", value_start);
            std::string value = text.substr(value_start, value_end == std::string::npos ? std::string::npos : value_end - value_start);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) value.pop_back();
            if (!value.empty() && value[0] != ';') paths.push_back(file.parent_path() / std::filesystem::u8path(value));
        }
        pos = line_end == text.size() ? text.size() : line_end + 1;
    }
    if (paths.empty()) error = "no [mesh] references were found in this SCO/CFG file.";
    return paths;
}

} // namespace

OmsiImportResult import_omsi_model(const std::filesystem::path& source, float scale) {
    if (!std::isfinite(scale) || scale <= 0.0f) return {.error = "scale must be a finite number greater than zero"};
    const auto ext = lower(source.extension().string());
    if (ext == ".o3d") return read_o3d(source, scale);
    if (ext != ".sco" && ext != ".cfg") return {.error = "expected an OMSI .O3D, .SCO or .CFG file"};
    OmsiImportResult result;
    std::string error;
    const auto meshes = config_meshes(source, error);
    if (!error.empty()) { result.error = error; return result; }
    for (const auto& path : meshes) {
        if (lower(path.extension().string()) != ".o3d") {
            result.warnings.push_back("Skipped non-O3D mesh reference: " + path.string());
            continue;
        }
        auto part = read_o3d(path, scale);
        if (!part.ok()) { result.error = path.filename().string() + ": " + part.error; return result; }
        for (auto& mesh : part.model.meshes) result.model.meshes.push_back(std::move(mesh));
        result.warnings.insert(result.warnings.end(), part.warnings.begin(), part.warnings.end());
    }
    if (result.model.meshes.empty()) result.error = "the SCO/CFG did not resolve to any importable O3D meshes";
    result.warnings.push_back("SCO/CFG mesh references were loaded; config transforms, animation commands and advanced material blocks are not yet applied.");
    return result;
}

} // namespace openrts::zds
