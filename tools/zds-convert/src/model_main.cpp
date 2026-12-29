// OpenRTS Model Studio: first command-line export milestone.
// Usage: openrts-model-studio <input.o3d|input.sco|input.cfg|input.glb|input.gltf> [--out <folder>]
//        [--name <shape-name>] [--scale <factor>]

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "model_studio.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;

namespace {
fs::path path_from_utf8(const std::string& value) {
    return fs::u8path(value.begin(), value.end());
}

int run(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        std::cout << "OpenRTS Model Studio (MVP)\n"
                     "Usage: openrts-model-studio <input.o3d|input.sco|input.cfg|input.glb|input.gltf> [--out <folder>] "
                     "[--name <shape-name>] [--scale <factor>]\n"
                     "Imports OMSI 2 O3D/SCO/CFG directly, or GLB/glTF, and exports MSTS .S/.SD.\n";
        return args.empty() ? 2 : 0;
    }

    const fs::path input = path_from_utf8(args[0]);
    fs::path output = input.parent_path() / (input.stem().string() + "_openrts");
    std::string name = input.stem().string();
    float scale = 1.0f;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) output = path_from_utf8(args[++i]);
        else if (args[i] == "--name" && i + 1 < args.size()) name = args[++i];
        else if (args[i] == "--scale" && i + 1 < args.size()) scale = std::strtof(args[++i].c_str(), nullptr);
        else {
            std::cerr << "Unknown or incomplete option: " << args[i] << '\n';
            return 2;
        }
    }

    const auto ext = input.extension().string();
    std::string lower_ext = ext;
    std::transform(lower_ext.begin(), lower_ext.end(), lower_ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto result = (lower_ext == ".o3d" || lower_ext == ".sco" || lower_ext == ".cfg")
        ? openrts::zds::export_omsi_shape(input, output, name, scale)
        : openrts::zds::export_gltf_shape(input, output, name, scale);
    if (!result.ok()) {
        std::cerr << "Model export failed: " << result.error << '\n';
        return 1;
    }
    std::cout << "Wrote: " << result.shape.string() << '\n'
              << "Vertices: " << result.vertices << ", triangles: " << result.triangles << '\n';
    for (const auto& warning : result.warnings) std::cout << "Warning: " << warning << '\n';
    return 0;
}
} // namespace

#ifdef _WIN32
int wmain() {
    int count = 0;
    wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) return 2;
    std::vector<std::string> args;
    for (int i = 1; i < count; ++i) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string value(static_cast<std::size_t>(size > 0 ? size : 0), '\0');
        if (size > 0) {
            WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, value.data(), size, nullptr, nullptr);
            value.resize(static_cast<std::size_t>(size - 1));
        }
        args.push_back(std::move(value));
    }
    LocalFree(wide);
    return run(args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return run(args);
}
#endif
