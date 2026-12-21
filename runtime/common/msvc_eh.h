#ifndef TUMBLEBUGS_MSVC_EH_H
#define TUMBLEBUGS_MSVC_EH_H

#include "recomp_runtime.h"
#include <cstdint>

namespace tb {

// Handle MSVC 6.0 32-bit C++ exception throw (RaiseException code 0xE06D7363).
// Walks guest fs:[0] EHRegistrationNode chain & 0x19930520 FuncInfo tables,
// runs unwind destructors, binds catch object, executes catch funclet, and
// longjmps back to the catching lifted function's RecompTryFrame.
// Returns true if handled (usually does not return because of longjmp).
bool handleMsvcCxxException(CpuContext* ctx, uint32_t numArgs, uint32_t argsVa);

}  // namespace tb

#endif  // TUMBLEBUGS_MSVC_EH_H
