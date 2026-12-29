#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace openrts::zds {

struct ModelStudioResult {
    std::filesystem::path shape;
    std::size_t vertices{};
    std::size_t triangles{};
    std::vector<std::string> warnings;
    std::string error;
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};

// First Model Studio export milestone: GLB/glTF to a static MSTS .S/.SD.
// The initial writer deliberately rejects transformed node hierarchies rather
// than silently exporting geometry in the wrong place. Materials and images
// are reported as not yet exported; they are the next writer milestone.
[[nodiscard]] ModelStudioResult export_gltf_shape(const std::filesystem::path& source,
                                                   const std::filesystem::path& output_folder,
                                                   const std::string& name,
                                                   float scale = 1.0f);

} // namespace openrts::zds
