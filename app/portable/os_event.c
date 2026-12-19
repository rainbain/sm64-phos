#include "os_event.h"

#include "phos/log.h"

static const char* TAG = "SM64_OS_EVENT";

typedef struct {
    OSMesgQueue* queue;
    OSMesg message;
} event_registered_t;

static event_registered_t REGISTRY[OS_NUM_EVENTS] = {0};

void osSetEventMesg(OSEvent event, OSMesgQueue * queue, OSMesg message) {
    if(event >= OS_NUM_EVENTS) {
        phos_loge(TAG, "osSetEventMesg() invalid event %d", event);
        return;
    }

    phos_logd(TAG, "osSetEventMesg(%d)", event);
    REGISTRY[event].queue = queue;
    REGISTRY[event].message = message;
}
