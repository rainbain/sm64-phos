#include "os.h"

#include "phos/log.h"
#include "phos/system/rtos.h"

#include <stdlib.h>
#include <string.h>

static const char* TAG = "SM64_OS";

void osInitialize() {
    phos_logi(TAG, "osInitialize called");
}

/*
 * -------------- THREAD OPERATIONS -----------------
 */

void osCreateThread(OSThread *thread, const char* name,
                    void (*entry)(void *), void* arg, uint32_t stack_size,
                    OSPri pri) {
    thread->name = name;
    thread->priority = pri;
    thread->entry = entry;
    thread->arg = arg;
    thread->stack_size = stack_size;
    thread->started = false;
}

OSPri osGetThreadPri(OSThread *thread) {
    return thread->priority;
}

void osSetThreadPri(OSThread *thread, OSPri pri) {
    thread->priority = pri;
}

void osStartThread(OSThread *thread) {
    if(!thread->started) {
        // Create thread if its not been started before
        thread->handle = phos_system_rtos_thread_create(
            thread->entry,
            thread->arg,
            thread->name,
            thread->stack_size,
            PHOS_SYSTEM_RTOS_THREAD_PRIO_NORMAL,
            0 /* CORE 0 */
        );

        if(thread->handle == NULL) {
            phos_logf(TAG, "Failed to create thread \"%s\" of stack size %d words", thread->name, thread->stack_size);
            exit(-1); // get out of here
        }

        thread->started = true;
    } else{
        phos_logw(TAG, "Attempt to start already started thread \"%s\"",
                  thread->name);
    }
}

void osStopThread(OSThread *thread) {
    phos_loge(TAG, "Attempt to stop thread \"%s\". Unsupported", thread->name);
}

/*
 * -------------- MESSAGE OPERATIONS -----------------
 */

void osCreateMesgQueue(OSMesgQueue * queue, OSMesg * msg, s32 count) {
    queue->handle = phos_system_rtos_queue_create(count, sizeof(OSMesg));

    // No static allocation, if they gave us an actual buffer, flag it
    if(msg != NULL) {
        phos_logw(TAG, "osCreateMesgQueue called with non-null static buffer. You may remove it.");
    }
}

s32 osSendMesg(OSMesgQueue *queue, OSMesg msg, s32 block) {
    if(block == OS_MESG_BLOCK) {
        if(!phos_system_rtos_queue_send(queue->handle, &msg, 0))
            return -1;
    } else
        if(!phos_system_rtos_queue_try_send(queue->handle, &msg))
            return -1;

    return 0;
}

s32 osJamMesg(OSMesgQueue *queue, OSMesg msg, s32 block) {
    phos_loge(TAG, "Call to osJamMesg unsupported.");
    return -1;
}

s32 osRecvMesg(OSMesgQueue *queue, OSMesg * msg, s32 block) {
    // libultra allows null, meaning get a message then throw it away
    void* tmp;
    if(msg == NULL) {
        msg = &tmp;
    }

    if(block == OS_MESG_BLOCK) {
        if(!phos_system_rtos_queue_receive(queue->handle, msg, 0))
            return -1;
    } else
        if(!phos_system_rtos_queue_try_receive(queue->handle, msg))
            return -1;
    return 0;
}

/*
 * -------------- PI OPERATIONS -----------------
 */

s32 osPiStartDma(OSIoMesg *mb, s32 priority, s32 direction,
                 uintptr_t devAddr, void *vAddr,
                 size_t nbytes, OSMesgQueue *mq) {
    (void) priority;
    (void) mb;

    if (direction == OS_READ) {
        memcpy(vAddr, (const void *) devAddr, nbytes);
    }

    osSendMesg(mq, (OSMesg) mb, OS_MESG_NOBLOCK);
    return 0;
}


/*
 * -------------- EEPROM OPERATIONS -----------------
 */

#define EEPROM_BYTES 512
static u8   sEeprom[EEPROM_BYTES];

s32 osEepromProbe(OSMesgQueue * mq) {
    (void) mq;
    return EEPROM_TYPE_4K;
}

s32 osEepromLongRead(OSMesgQueue * mq, u8 address, u8 * buffer, int nbytes) {
    (void) mq;
    u32 off = (u32) address * 8;
    if (off + nbytes > EEPROM_BYTES) return -1;
    memcpy(buffer, sEeprom + off, nbytes);
    return 0;
}

s32 osEepromLongWrite(OSMesgQueue * mq, u8 address, u8 * buffer, int nbytes) {
    (void) mq;
    u32 off = (u32) address * 8;
    if (off + nbytes > EEPROM_BYTES) return -1;
    memcpy(sEeprom + off, buffer, nbytes);
    return 0;
}

/*
 * -------------- TIME OPERATIONS -----------------
 */

u64 osClockRate = 62500000LL;

OSTime osGetTime(void) {
    u64 ticks_us = phos_system_rtos_ticks() * 1000;
    return OS_USEC_TO_CYCLES(ticks_us);
}

void osSetTime(OSTime time) {
    phos_logw(TAG, "osSetTime() called, unimplemented.");
}


/*
 * -------------- AUDIO INTERFACE -----------------
 */

u32 osAiGetLength(void) {
    return 0;
}

s32 osAiSetFrequency(u32 frequency) {
    return frequency;
}

s32 osAiSetNextBuffer(void * buffer, u32 len) {
    return 0;
}
