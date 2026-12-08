// openrts-build: builds an openRTS project into a route (docs/editor.md, 2.3).
//
//   openrts-build <project folder> [--root <installation>] [--output <folder>]
//                 [--jobs N] [--pack]
//   openrts-build --new <project folder> --id <route id> [--name <name>]
//
// Without --output it builds into <installation>/ROUTES_OPENRTS/<id>, which
// the game mounts as ROUTES/<id>; --pack makes <id>.zip of it beside.

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <openrts/core/installation.hpp>
#include <openrts/project/build.hpp>
#include <openrts/project/project.hpp>

namespace {

namespace fs = std::filesystem;

fs::path to_path(const std::string_view text) { return fs::path(std::u8string(text.begin(), text.end())); }

std::string utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

void usage() {
    std::cout << "usage:\n"
                 "  openrts-build <project folder> [--root <installation>] [--output <folder>] [--jobs N] [--pack]\n"
                 "  openrts-build --new <project folder> --id <route id> [--name <name>]\n";
}

} // namespace

int main(int argc, char* argv[]) {
    fs::path folder, root, output, made;
    std::string id, name;
    unsigned jobs = 0;
    bool pack = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        const auto next = [&]() -> std::string_view { return i + 1 < argc ? std::string_view(argv[++i]) : std::string_view{}; };
        if (a == "--root") root = to_path(next());
        else if (a == "--output") output = to_path(next());
        else if (a == "--jobs") jobs = static_cast<unsigned>(std::stoul(std::string(next())));
        else if (a == "--pack") pack = true;
        else if (a == "--new") made = to_path(next());
        else if (a == "--id") id = std::string(next());
        else if (a == "--name") name = std::string(next());
        else if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (!a.empty() && a[0] != '-' && folder.empty()) folder = to_path(a);
        else {
            usage();
            return 64;
        }
    }
    std::string error;
    if (!made.empty()) {
        const auto p = openrts::project::create_project(made, name, id, error);
        if (!p) {
            std::cerr << "error: " << error << "\n";
            return 1;
        }
        std::cout << "project " << p->id << " made in " << utf8(made) << "\n";
        return 0;
    }
    if (folder.empty()) {
        usage();
        return 64;
    }
    const auto project = openrts::project::load_project(folder, error);
    if (!project) {
        std::cerr << "error: " << error << "\n";
        return 1;
    }
    if (root.empty() && output.empty() && project->output.empty()) {
        if (const auto found = openrts::core::find_installation_root(fs::current_path())) root = *found;
        else if (const auto registered = openrts::core::registered_installation()) root = *registered;
    }
    openrts::project::BuildOptions options{.installation = root, .output = output, .jobs = jobs};
    std::size_t shown = 0;
    options.progress = [&](std::size_t done, std::size_t total) {
        if (done == total || done - shown >= 200) {
            shown = done;
            std::printf("\r%zu / %zu", done, total);
            std::fflush(stdout);
        }
    };
    const auto report = openrts::project::build_project(*project, options);
    std::printf("\n");
    if (!report.error.empty()) {
        std::cerr << "error: " << report.error << "\n";
        return 1;
    }
    for (const auto& s : report.sources)
        if (s.state == openrts::project::SourceState::State::failed) std::cerr << "failed: " << s.source << ": " << s.message << "\n";
    std::cout << utf8(report.output) << ": " << report.built << " built, " << report.skipped << " unchanged, " << report.failed << " failed, "
              << report.deleted.size() << " deleted\n";
    if (pack) {
        if (!openrts::project::pack_built_route(report.output, error)) {
            std::cerr << "error: " << error << "\n";
            return 1;
        }
        std::cout << utf8(report.output) << ".zip made\n";
    }
    return report.failed ? 2 : 0;
}
