#ifndef TUMBLEBUGS_REGISTRY_SHIM_H
#define TUMBLEBUGS_REGISTRY_SHIM_H

#include "../common/recomp_runtime.h"
#include <cstdint>
#include <string>

namespace tb {

// Initialize persisted Win32 registry store (backed by saveDir/registry.json)
// and pre-seed Tumblebugs OpenGL 1024x768 defaults.
void registryInit(const std::string& saveDir);
void registryFlush();

void registrySetString(const std::string& subKey, const std::string& name, const std::string& val);
void registrySetDword(const std::string& subKey, const std::string& name, uint32_t val);

}  // namespace tb

#endif  // TUMBLEBUGS_REGISTRY_SHIM_H
