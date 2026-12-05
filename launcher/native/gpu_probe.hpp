#pragma once

#include <string>

namespace mhf::launcher {

// The vendor of the GPU the game will render on: "amd", "nvidia", "intel", or "" when there is no Vulkan loader or no
// usable GPU. It asks the Vulkan loader the way the game picks its device (a discrete GPU over an integrated one).
std::string probe_gpu_vendor();

} // namespace mhf::launcher
