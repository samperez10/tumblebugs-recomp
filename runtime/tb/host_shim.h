#ifndef TUMBLEBUGS_HOST_SHIM_H
#define TUMBLEBUGS_HOST_SHIM_H

#include "../common/recomp_runtime.h"
#include <cstdint>
#include <string>

namespace tb {

// Allocate and initialize the synthetic Wildfire HostInterface object in guest memory.
uint32_t hostShimCreate(uint32_t mainHwnd, uint32_t hInstance, const std::string& sourceDir);

// Bind the returned TumblebugsClient* guest VA so Host::getClient() returns it.
void hostShimSetClient(uint32_t clientVa);
uint32_t hostShimGetClient();

// Set/get host string parameters ("SourceDir", "CommandLine", etc.)
void hostShimSetParam(const std::string& key, const std::string& val);
bool hostShimExitRequested();
void hostShimClearExit();

// Forward a Win32 message into TumblebugsClient::vtable[12] (onMessage).
bool hostShimDispatchClientMessage(CpuContext* ctx, uint32_t hwnd, uint32_t msg,
                                   uint32_t wParam, uint32_t lParam);

}  // namespace tb

#endif  // TUMBLEBUGS_HOST_SHIM_H
