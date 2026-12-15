#pragma once
#include <stdint.h>
#include <stddef.h>
#include "protocol.h"
#include "../../tools/transport/asb_automation.h"

typedef int (*AsbInputEmit)(void *context,const InputPacket *packet);
typedef struct {
    uint32_t generation,work_id,cancelled_work,owner,working,paused,cancelled;
    uint32_t cursor_x,cursor_y,buttons,transition,transition_id,sequence;
    uint32_t unreleased;  /* a release could not all be sent: sent again before the next input */
    uint32_t mouse_offer; /* same version as negotiation and barriers */
    int write_blocked;    /* 1 for backpressure, -1 if any write in this retry broke the stream */
    uint8_t scan[2][256],vk[2][256],legacy[256];
    AsbInputEmit emit;
    void *context;
} AsbInputRouter;
void asb_input_router_init(AsbInputRouter *router,AsbInputEmit emit,void *context);
uint32_t asb_input_router_request(AsbInputRouter *router,uint32_t work);
uint32_t asb_input_router_control(AsbInputRouter *router,uint32_t command,uint32_t work);
uint32_t asb_input_router_send(AsbInputRouter *router,int agent,uint32_t generation,const InputPacket *packet);
void asb_input_router_observe(AsbInputRouter *router,int agent,const InputPacket *packet);
void asb_input_router_reply(AsbInputRouter *router,const InputPacket *packet);
void asb_input_router_disconnect(AsbInputRouter *router);
/* Releases every key and button the router saw held; 0 when a release could not be sent. */
int asb_input_router_release(AsbInputRouter *router);
uint32_t asb_input_router_flags(const AsbInputRouter *router);
