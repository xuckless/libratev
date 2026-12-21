// libratev's version (2.6), shared by every backend. It goes on from the numbering of the
// driver ABI it had inside ratio (1.0 to 2.6): a 2.x binding of that driver links unchanged
// once renamed.

#include "ratev.h"

uint32_t ratev_driver_version(void) {
    return (uint32_t)RATEV_DRIVER_VERSION_MAJOR << 16 | RATEV_DRIVER_VERSION_MINOR;
}
