#pragma once

// A deliberately small YAML reader for config.yaml. It supports what the
// runtime config needs — nested string maps, scalars and lists of scalars or
// maps — and rejects everything else (anchors, block scalars, multiple
// documents) with an error instead of guessing.

#include <string>

#include <nlohmann/json.hpp>

namespace mcode::config {

bool ParseYamlSubset(const std::string& text, nlohmann::json& out, std::string& error);

}  // namespace mcode::config
