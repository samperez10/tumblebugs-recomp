#ifndef TUMBLEBUGS_EXPAT_SHIM_H
#define TUMBLEBUGS_EXPAT_SHIM_H

#include "../common/recomp_runtime.h"

namespace tb {

// Reset any open XML parser handles (useful between test runs).
void expatResetAll();

}  // namespace tb

#endif  // TUMBLEBUGS_EXPAT_SHIM_H
