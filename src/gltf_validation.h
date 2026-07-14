#pragma once

#include <string>

namespace tinygltf {
class Model;
}

namespace gltf_validation {

// Validate references and byte ranges consumed by the OSGB writer. On failure,
// error contains the first exact glTF object path.
bool ValidateModel(const tinygltf::Model& model, std::string& error);

} // namespace gltf_validation
