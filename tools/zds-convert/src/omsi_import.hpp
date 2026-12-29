#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <openrts/formats/zds_scenery.hpp>

namespace openrts::zds {

struct OmsiImportResult {
    formats::ZdsModel model;
    std::vector<std::string> warnings;
    std::string error;
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};

// Reads an unencrypted OMSI 2 O3D mesh or a SCO/CFG file and its [mesh]
// references. Encrypted O3D payloads are rejected explicitly.
[[nodiscard]] OmsiImportResult import_omsi_model(const std::filesystem::path& source,
                                                 float scale = 1.0f);

} // namespace openrts::zds
