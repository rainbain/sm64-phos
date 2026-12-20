#include <ultra64.h>
#include <stdlib.h>

#include "gbi.h"
#include "sm64.h"
#include "audio/external.h"
#include "game_init.h"
#include "memory.h"
#include "sound_init.h"
#include "profiler.h"
#include "buffers/buffers.h"
#include "segments.h"
#include "segment_symbols.h"
#include "main.h"
#include "rumble_init.h"

#include "emu_fast3d.h"

#include "phos/system/rtos.h"
#include "phos/log.h"

static const char* TAG = "SM64_MAIN";

// Message IDs
#define MESG_VI_VBLANK 102
#define MESG_NMI_REQUEST 104

#define SOUND_THREAD_STACK_SIZE (4096)
#define GAME_THREAD_STACK_SIZE (4096)

#define POOL_SIZE DOUBLE_SIZE_ON_64_BIT(0x165000)

OSIoMesg gDmaIoMesg;

OSThread gGameLoopThread;
OSThread gSoundThread;


//OSIoMesg gDmaIoMesg;
OSMesg gMainReceivedMesg;

OSMesgQueue gDmaMesgQueue;
OSMesgQueue gSIEventMesgQueue;
OSMesgQueue gPIMesgQueue;
OSMesgQueue gSPTaskMesgQueue;

OSMesg gDmaMesgBuf[1];
OSMesg gPIMesgBuf[32];

struct VblankHandler *gVblankHandler1 = NULL;
struct VblankHandler *gVblankHandler2 = NULL;
s8 sAudioEnabled = TRUE;
u32 gNumVblanks = 0;
s8 gResetTimer = 0;
s8 gNmiResetBarsTimer = 0;
s8 gDebugLevelSelect = FALSE;

s8 gShowProfiler = FALSE;
s8 gShowDebugText = FALSE;

void setup_mesg_queues(void) {
    osCreateMesgQueue(&gDmaMesgQueue, NULL, 1);
    osCreateMesgQueue(&gSIEventMesgQueue, NULL, 1);
    osSetEventMesg(OS_EVENT_SI, &gSIEventMesgQueue, NULL);
    osCreateMesgQueue(&gSPTaskMesgQueue, NULL, 16);
}

// Initialize the games internal "heap". Works like a stack
void alloc_pool(void) {
    void* start = malloc(POOL_SIZE);
    main_pool_init(start, start + POOL_SIZE);

    // Allocate particle effects pool
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);
}

void handle_nmi_request(void) {
    gResetTimer = 1;
    gNmiResetBarsTimer = 0;
    stop_sounds_in_continuous_banks();
    sound_banks_disable(SEQ_PLAYER_SFX, SOUND_BANKS_BACKGROUND);
    fadeout_music(90);
#if defined(VERSION_SH) || defined(VERSION_CN)
    func_sh_802f69cc();
#endif
}

void handle_vblank(void) {
    UNUSED u8 filler[4];

    gNumVblanks++;
#if defined(VERSION_SH) || defined(VERSION_CN)
    if (gResetTimer > 0 && gResetTimer < 100) {
        gResetTimer++;
    }
#else
    if (gResetTimer > 0) {
        gResetTimer++;
    }
#endif

    // First try to kick off an audio task. If the gfx task is currently
    // running, we need to asynchronously interrupt it -- handle_sp_complete
    // will pick up on what we're doing and start the audio task for us.
    // If there is already an audio task running, there is nothing to do.
    // If there is no audio task available, try a gfx task instead.
#if ENABLE_RUMBLE
    rumble_thread_update_vi();
#endif

    // Notify the game loop about the vblank.
    if (gVblankHandler1 != NULL) {
        osSendMesg(gVblankHandler1->queue, gVblankHandler1->msg, OS_MESG_NOBLOCK);
    }
    if (gVblankHandler2 != NULL) {
        osSendMesg(gVblankHandler2->queue, gVblankHandler2->msg, OS_MESG_NOBLOCK);
    }
}

void set_vblank_handler(s32 index, struct VblankHandler *handler, OSMesgQueue *queue, OSMesg *msg) {
    handler->queue = queue;
    handler->msg = msg;

    switch (index) {
        case 1:
            gVblankHandler1 = handler;
            break;
        case 2:
            gVblankHandler2 = handler;
            break;
    }
}

void send_sp_task_message(OSMesg *msg) {
    osWritebackDCacheAll();
    osSendMesg(&gSPTaskMesgQueue, msg, OS_MESG_NOBLOCK);
}

void exec_display_list(Gfx* dl) {
    emu_fast3d_exec_display_list(dl);
    osSendMesg(&gGfxVblankQueue, (OSMesg) 2, OS_MESG_NOBLOCK);   // "frame done"
}

void turn_on_audio(void) {
    sAudioEnabled = TRUE;
}

void turn_off_audio(void) {
    sAudioEnabled = FALSE;
}

static void debug_heartbeat(void) {
    if (gGlobalTimer % 30 != 0) {
        return;
    }
    s32 dlCmds = gDisplayListHead - gGfxPool->buffer;
    phos_logd(TAG, "[t=%5u] level=%2d area=%d  dl=%4d cmds",
           gGlobalTimer, gCurrLevelNum, gCurrAreaIndex, dlCmds);
}

void main_func(void) {
    osInitialize();

    emu_fast3d_init();

    // Creating and calling into idle thread removed
    // It just initializes hardware from inside SM64's RTOS
    // PHOS's app entry point is already in a thread

    // Secondly, the thread1_idle() func just starts the main thread
    // So we will just do that directly here

    // All video interface code removed
    // As it would be here

    // The main thread also collapses into this one
    setup_mesg_queues();
    alloc_pool();
    load_engine_code_segment();

    osCreateThread(&gSoundThread, "SM64_SOUND", thread4_sound, NULL, SOUND_THREAD_STACK_SIZE, 20);
    osStartThread(&gSoundThread);

    phos_system_rtos_delay(100);

    osCreateThread(&gGameLoopThread, "SM64_GAME", thread5_game_loop, NULL, GAME_THREAD_STACK_SIZE, 10);
    osStartThread(&gGameLoopThread);

    while (TRUE) {
        handle_vblank();
        debug_heartbeat();
        phos_system_rtos_delay(1000 / 60);
    }
}
