#pragma once

#include "phos/system/rtos.h"

#include "ultratypes.h"

#include <string.h>

void osInitialize();

/*
 * -------------- THREAD OPERATIONS -----------------
*/
typedef s32 OSPri;
typedef s32 OSId;

typedef struct {
    phos_system_rtos_thread_t handle;
    const char* name;
    OSPri priority;

    // When you call osCreateThread in libultra,
    // the thread is not started by default
    // When you do in PHOS, it is, so this waits
    // till the start is called to create the thread
    phos_system_rtos_thread_fn_t entry;
    void* arg;
    uint32_t stack_size;
    bool started;
} OSThread;

// Arguments Removed From Original
// Name Argument Added
void osCreateThread(OSThread *thread, const char* name,
                    void (*entry)(void *), void* arg, uint32_t stack_size,
                    OSPri pri);

OSPri osGetThreadPri(OSThread *thread);

void osSetThreadPri(OSThread *thread, OSPri pri);

void osStartThread(OSThread *thread);

void osStopThread(OSThread *thread);

/*
 * -------------- MESSAGE OPERATIONS -----------------
 */

typedef void* OSMesg;

typedef struct {
    phos_system_rtos_queue_t handle;
} OSMesgQueue;

#define	OS_MESG_NOBLOCK 0
#define	OS_MESG_BLOCK   1

void osCreateMesgQueue(OSMesgQueue * queue, OSMesg * msg, s32 count);
s32 osSendMesg(OSMesgQueue *queue, OSMesg msg, s32 block);
s32 osJamMesg(OSMesgQueue *queue, OSMesg msg, s32 block);
s32 osRecvMesg(OSMesgQueue *queue, OSMesg * msg, s32 block);


/*
 * -------------- PI OPERATIONS -----------------
 */

#define OS_READ 0  // device -> RDRAM
#define OS_WRITE 1 // device <- RDRAM

#define OS_MESG_PRI_NORMAL 0
#define OS_MESG_PRI_HIGH 1

typedef void* OSIoMesg;

s32 osPiStartDma(OSIoMesg *mb, s32 priority, s32 direction,
                 uintptr_t devAddr, void *vAddr,
                 size_t nbytes, OSMesgQueue *mq);

/*
 * -------------- CACHE AND MEMORY OPERATIONS -----------------
 */

// They do nothing here
#define osInvalDCache(...)
#define osInvalICache(...)
#define osWritebackDCache(...)
#define osWritebackDCacheAll(...)
#define osVirtualToPhysical(a) (a)


/*
 * -------------- EEPROM OPERATIONS -----------------
 */


#define EEPROM_TYPE_4K  0x01
#define EEPROM_TYPE_16K 0x02

s32 osEepromProbe(OSMesgQueue * mq);
s32 osEepromLongRead(OSMesgQueue * mq, u8 address, u8 * buffer, int nbytes);
s32 osEepromLongWrite(OSMesgQueue * mq, u8 address, u8 * buffer, int nbytes);

/*
 * -------------- TIME OPERATIONS -----------------
 */

typedef u64 OSTime;

#define    OS_CLOCK_RATE        62500000LL
#define    OS_CPU_COUNTER        (OS_CLOCK_RATE*3/4)
#define OS_NSEC_TO_CYCLES(n)    (((u64)(n)*(OS_CPU_COUNTER/15625000LL))/(1000000000LL/15625000LL))
#define OS_USEC_TO_CYCLES(n)    (((u64)(n)*(OS_CPU_COUNTER/15625LL))/(1000000LL/15625LL))
#define OS_CYCLES_TO_NSEC(c)    (((u64)(c)*(1000000000LL/15625000LL))/(OS_CPU_COUNTER/15625000LL))
#define OS_CYCLES_TO_USEC(c)    (((u64)(c)*(1000000LL/15625LL))/(OS_CPU_COUNTER/15625LL))

extern u64 osClockRate;

OSTime osGetTime(void);
void osSetTime(OSTime time);

/*
 * -------------- BYTE STRING OPERATIONS -----------------
 */

#define bcopy(src, dst, n) memmove((dst), (src), (n))
#define bzero(dst, n)      memset((dst), 0, (n))
#define bcmp(a, b, n)      memcmp((a), (b), (n))

/*
 * -------------- AUDIO INTERFACE -----------------
 */
u32 osAiGetLength(void);
s32 osAiSetFrequency(u32);
s32 osAiSetNextBuffer(void *, u32);
