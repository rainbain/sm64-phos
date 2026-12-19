#include "ultra64.h"
//#include "libaudio_internal.h"

#define PATCH(SRC, BASE, TYPE) SRC = (TYPE)((uintptr_t) SRC + (uintptr_t) BASE)

void alSeqFileNew(ALSeqFile *f, u8 *base) {
    int i;
    for (i = 0; i < f->seqCount; i++) {
        f->seqArray[i].offset = (u8 *) ((uintptr_t) f->seqArray[i].offset + (uintptr_t) base);
    }
}
