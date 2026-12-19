#include "libultra_internal.h"
#include "os.h"

void __osSetGlobalIntMask(s32 mask) {
    register u32 saveMask = __osDisableInt();
    __OSGlobalIntMask |= mask;
    __osRestoreInt(saveMask);
}
