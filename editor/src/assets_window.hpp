#pragma once

// The editor's Assets window (stage 1.11): the game's files as the VFS
// sees them, a folder at a time, each file with the layer and the source
// it comes from (a folder of the installation, a pack, a mod).

#include <openrts/core/vfs.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace openrts::editor {

class ProjectWork;

struct AssetsBrowser {
    core::VirtualPath folder; // shown; the root at first
    char filter[128]{};
    // The folder's listing as last read (again when the VFS changes).
    struct Row {
        core::VfsEntry entry;
        std::string source; // the layer and the source's name
    };
    std::vector<Row> rows;
    core::VirtualPath listed;
    std::uint64_t listed_generation = ~std::uint64_t{0};
    const core::Vfs* listed_vfs = nullptr;
    int chosen = -1;
    // The project's sources (docs/editor.md, 2.3), listed again after a
    // build or a change.
    std::vector<std::string> sources;
    std::uint64_t sources_listed_at = 0;
    char source_filter[128]{};
};

// With a project open: its sources (state, import again, Explorer) in a
// tab beside the installation's files.
void draw_assets_window(const char* title, bool* open, AssetsBrowser& browser, const core::Vfs* vfs, ProjectWork* work = nullptr);

} // namespace openrts::editor
