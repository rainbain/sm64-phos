#include "os_cont.h"

#define NUM_PORTS 4

s32 osContInit(OSMesgQueue * mq, u8 * bitpattern, OSContStatus *status) {
    (void) mq;
    *bitpattern = 0x01;                           // controller in port 1
    for (int i = 0; i < NUM_PORTS; i++) {
        status[i].type   = (i == 0) ? CONT_TYPE_NORMAL : 0;
        status[i].status = 0;
        status[i].errnum = (i == 0) ? 0 : CONT_NO_RESPONSE_ERROR;
    }
    return 0;
}

s32 osContStartReadData(OSMesgQueue * mq) {
    osSendMesg(mq, (OSMesg) 0, OS_MESG_NOBLOCK);  // "read finished": the game waits for this
    return 0;
}

void osContGetReadData(OSContPad * pad) {
    for (int i = 0; i < NUM_PORTS; i++) {
        pad[i].button  = 0;                       // later: map PHOS input to A_BUTTON, START_BUTTON, ...
        pad[i].stick_x = 0;                       //        and the stick, range -80..80
        pad[i].stick_y = 0;
        pad[i].errnum  = (i == 0) ? 0 : CONT_NO_RESPONSE_ERROR;
    }
}
