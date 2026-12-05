// KERNEL32's module resources, INI files, thread-local slots and system facts, and the device enumeration Windows
// has and Linux doesn't (SetupAPI, the registry, DXGI): what HelixSR's helixsr.dll imports beyond AMD's DLLs.
#pragma once

#include <string>

namespace ffxvk {

// a Microsoft x64 ABI entry point, or nullptr for an unknown import
void* servicesStandIn(const std::string& dll, const std::string& name);

} // namespace ffxvk
