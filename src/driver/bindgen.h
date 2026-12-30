// Bindings for native C headers.
#pragma once

#include <string>
#include <vector>

namespace azora {
int bindgen(const std::vector<std::string>& arguments);
}
