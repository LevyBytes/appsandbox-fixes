#define _CRT_RAND_S
#include "headless_vm.h"
#include "headless_ssh.h"
#include "../core/file_transfer.h"
#include "../../tools/transport/asb_transport.h"   /* ASB_CH_DISPLAY_CONTROL */
#include <stdlib.h>
#include <string.h>

struct AsbInputSession {
    volatile LONG refs;
    SRWLOCK lock;
    CONDITION_VARIABLE changed;
    AsbHeadlessTarget target;
    AsbInputRouter router;
    AsbInputStatus labels;
    SOCKET connection,negotiating;
    HANDLE thread,stop;
    UINT32 keyboard,mouse,barrier_done,barrier_withheld,barrier_unreleased;
    BOOL several;   /* the guest has had more than one display (display 1's window says) */
    BOOL several_unconfirmed;  /* display 1 closed before the guest showed its extras gone */
    ULONGLONG next_check;      /* when the guest's displays may be asked again */
    UINT pending_releases;     /* button releases not sent yet: sent before any other input */
    UINT32 press_owner[3];     /* who made each button's latest press: a window's token, ASB_PRESS_AGENT, or 0 */
    UINT32 pending_owner[3];   /* the press each pending release ends */
    unsigned episodes;         /* viewer windows attached so far */
    InputPacket replies[64];
    unsigned head,tail;
    unsigned viewers,claiming,retired;
};

/* The agent's presses; a window's token is odd, so never this. */
#define ASB_PRESS_AGENT 2u

static SRWLOCK registry_lock=SRWLOCK_INIT;
static AsbInputSession *sessions[ASB_MAX_VMS];

static void retire(AsbInputSession *s)
{
    AcquireSRWLockExclusive(&s->lock);
    s->retired=1;
    SetEvent(s->stop);
    if (s->connection!=INVALID_SOCKET) shutdown(s->connection,SD_BOTH);
    if (s->negotiating!=INVALID_SOCKET) shutdown(s->negotiating,SD_BOTH);
    asb_input_router_disconnect(&s->router);
    s->router.working=s->router.paused=0;
    WakeAllConditionVariable(&s->changed);
    ReleaseSRWLockExclusive(&s->lock);
    WaitForSingleObject(s->thread,INFINITE);
    CloseHandle(s->thread);CloseHandle(s->stop);
    asb_input_release(s);
}

static int emit(void *context,const InputPacket *packet)
{
    AsbInputSession *s=context;
    if (s->connection==INVALID_SOCKET) return 0;
    int n=send(s->connection,(const char *)packet,sizeof(*packet),0);
    if (n==sizeof(*packet)) {
        /* A hand over or batch cleanup can send a release the window
           queued. Only a complete write ends the press, even if the
           router resets its buttons before the worker disconnects. */
        if (packet->type==INPUT_MOUSE_BUTTON && packet->param1<3 && !packet->param2) {
            UINT32 button=packet->param1;
            s->press_owner[button]=s->pending_owner[button]=0;
            s->pending_releases&=~(1u<<button);
        }
        return 1;
    }
    if (packet->type!=INPUT_PAD_REMOVE && n==SOCKET_ERROR && WSAGetLastError()==WSAEWOULDBLOCK) {
        if (s->router.write_blocked>=0) s->router.write_blocked=1;
        return 0;
    }
    s->router.write_blocked=-1;
    shutdown(s->connection,SD_BOTH);
    return 0;
}

static BOOL negotiate(AsbInputSession *session,SOCKET fd,UINT32 *keyboard,UINT32 *mouse,UINT32 *pad,InputPacket *reply,int *got)
{
    static volatile LONG request_id;
    UINT32 ready=0;
    if (asb_channel_read(fd,&ready,sizeof(ready)) || ready!=INPUT_READY_MAGIC) return FALSE;
    u_long nonblock=1;DWORD timeout=0;
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,(char *)&timeout,sizeof(timeout));
    if (ioctlsocket(fd,FIONBIO,&nonblock)) return FALSE;
    UINT32 request=(UINT32)InterlockedIncrement(&request_id)&INPUT_MOUSE_QUERY_SEQUENCE;
    InputPacket queries[]={{INPUT_MAGIC,INPUT_KEYBOARD_QUERY,INPUT_KEYBOARD_VERSION,request,0},
        {INPUT_MAGIC,INPUT_MOUSE_QUERY,INPUT_MOUSE_DISPLAY_VERSION,request,0}};
    if (!_wcsicmp(session->target.os_type,L"Windows") || !_wcsicmp(session->target.os_type,L"Linux")) {
        InputPacket query={INPUT_MAGIC,INPUT_PAD_QUERY,INPUT_PAD_VERSION,request,0};
        if (send(fd,(const char *)&query,sizeof(query),0)!=sizeof(query)) return FALSE;
    }
    if (send(fd,(const char *)queries,sizeof(queries),0)!=sizeof(queries)) return FALSE;
    BOOL keyboard_reply=FALSE,mouse_reply=FALSE;
    ULONGLONG deadline=GetTickCount64()+500;
    while ((!keyboard_reply || !mouse_reply) && WaitForSingleObject(session->stop,0)!=WAIT_OBJECT_0) {
        LONGLONG remaining=(LONGLONG)(deadline-GetTickCount64());
        if (remaining<=0) break;
        fd_set reads;FD_ZERO(&reads);FD_SET(fd,&reads);
        struct timeval wait={0,(long)min(remaining,50)*1000};
        int result=select(0,&reads,NULL,NULL,&wait);
        if (result==SOCKET_ERROR) return FALSE;
        if (!result) continue;
        int n=recv(fd,(char *)reply+*got,(int)sizeof(*reply)-*got,0);
        if (n==SOCKET_ERROR && WSAGetLastError()==WSAEWOULDBLOCK) continue;
        if (n<=0) return FALSE;
        *got+=n;
        if (*got!=(int)sizeof(*reply)) continue;
        if (reply->magic==INPUT_MAGIC && reply->param2==request && !reply->param3) {
            if (reply->type==INPUT_PAD_REPLY && reply->param1==INPUT_PAD_VERSION) *pad=reply->param1;
            else if (reply->type==INPUT_KEYBOARD_REPLY) {
                keyboard_reply=TRUE;
                if (reply->param1==INPUT_KEYBOARD_VERSION) *keyboard=INPUT_KEYBOARD_VERSION;
            } else if (reply->type==INPUT_MOUSE_REPLY) {
                mouse_reply=TRUE;
                if (reply->param1>=INPUT_MOUSE_VERSION && reply->param1<=INPUT_MOUSE_DISPLAY_VERSION) *mouse=reply->param1;
            }
        }
        *got=0;
    }
    return WaitForSingleObject(session->stop,0)!=WAIT_OBJECT_0;
}

static DWORD send_pending_releases(AsbInputSession *s);

static DWORD WINAPI worker(void *context)
{
    AsbInputSession *s=context;
    while (WaitForSingleObject(s->stop,0)!=WAIT_OBJECT_0) {
        AcquireSRWLockShared(&s->lock);
        BOOL needed=s->viewers || s->claiming || s->router.working || s->router.transition || s->pending_releases;
        ReleaseSRWLockShared(&s->lock);
        if (!needed) { WaitForSingleObject(s->stop,100);continue; }
        SOCKET fd=asb_channel_connect(&s->target,3,1000);
        InputPacket packet={0};int count=0;
        UINT32 keyboard=1,mouse=0,pad=0;
        if (fd==INVALID_SOCKET) goto retry;
        AcquireSRWLockExclusive(&s->lock);
        if (s->retired) { ReleaseSRWLockExclusive(&s->lock);closesocket(fd);break; }
        s->negotiating=fd;ReleaseSRWLockExclusive(&s->lock);
        BOOL connected=negotiate(s,fd,&keyboard,&mouse,&pad,&packet,&count);
        AcquireSRWLockExclusive(&s->lock);s->negotiating=INVALID_SOCKET;ReleaseSRWLockExclusive(&s->lock);
        if (!connected) goto close;
        AcquireSRWLockExclusive(&s->lock);
        s->router.gamepads.version=pad;
        s->connection=fd;s->keyboard=keyboard;s->mouse=mouse;
        send_pending_releases(s);
        WakeAllConditionVariable(&s->changed);
        ReleaseSRWLockExclusive(&s->lock);
        while (WaitForSingleObject(s->stop,0)!=WAIT_OBJECT_0) {
            /* Retry on the receive loop's next tick even if no further
               input arrives. The owner check and send share the lock. */
            AcquireSRWLockExclusive(&s->lock);
            if (s->pending_releases) send_pending_releases(s);
            needed=s->viewers || s->claiming || s->router.working || s->router.transition || s->pending_releases;
            ReleaseSRWLockExclusive(&s->lock);
            if (!needed) break;
            int n=recv(fd,(char *)&packet+count,sizeof(packet)-count,0);
            if (n==SOCKET_ERROR && WSAGetLastError()==WSAEWOULDBLOCK) {
                fd_set reads;FD_ZERO(&reads);FD_SET(fd,&reads);
                struct timeval wait={0,50000};
                if (select(0,&reads,NULL,NULL,&wait)==SOCKET_ERROR) break;
                continue;
            }
            if (n<=0) break;
            count+=n;
            if (count!=sizeof(packet)) continue;
            count=0;
            if (packet.magic!=INPUT_MAGIC) break;
            AcquireSRWLockExclusive(&s->lock);
            int handled=asb_input_router_reply(&s->router,&packet);
            if (handled<0) { ReleaseSRWLockExclusive(&s->lock);break; }
            if (packet.type==INPUT_MOUSE_REPLY && (packet.param2&0x80000000u)) {
                s->barrier_withheld=packet.param3&INPUT_MOUSE_REPLY_WITHHELD;
                s->barrier_unreleased=(packet.param3&INPUT_MOUSE_REPLY_UNRELEASED)!=0;
                s->barrier_done=packet.param2;
            } else if (!handled) {
                /* Full: the oldest reply goes, so a fresh one is never lost. */
                if (s->tail-s->head>=ARRAYSIZE(s->replies)) ++s->head;
                s->replies[s->tail++%ARRAYSIZE(s->replies)]=packet;
            }
            WakeAllConditionVariable(&s->changed);
            ReleaseSRWLockExclusive(&s->lock);
        }
        AcquireSRWLockExclusive(&s->lock);
        s->connection=INVALID_SOCKET;s->keyboard=1;s->mouse=0;
        /* An older guest helper keeps a button down when its connection
           ends: each press still held is released on the next connection,
           before any other input, unless a newer press replaces it. */
        for (uint32_t button=0;button<3;++button)
            if (s->press_owner[button]) {
                s->pending_releases|=1u<<button;
                s->pending_owner[button]=s->press_owner[button];
            }
        asb_input_router_disconnect(&s->router);
        WakeAllConditionVariable(&s->changed);
        ReleaseSRWLockExclusive(&s->lock);
close:
        closesocket(fd);
retry:
        if (WaitForSingleObject(s->stop,1000)==WAIT_OBJECT_0) break;
    }
    return 0;
}

ASB_API AsbInputSession *asb_input_session(const AsbHeadlessTarget *target)
{
    AsbInputSession *result=NULL;
    AsbInputSession *previous=NULL;
    AcquireSRWLockExclusive(&registry_lock);
    int free_slot=-1;
    for (int i=0;i<ASB_MAX_VMS;++i) {
        if (!sessions[i]) { if (free_slot<0) free_slot=i;continue; }
        if (sessions[i]->target.id==target->id) {
            if (IsEqualGUID(&sessions[i]->target.runtime,&target->runtime)) result=sessions[i];
            else { previous=sessions[i];sessions[i]=NULL;free_slot=i; }
            break;
        }
    }
    if (!result && free_slot>=0) {
        result=calloc(1,sizeof(*result));
        if (result) {
            result->target=*target;
            result->refs=1;
            result->connection=result->negotiating=INVALID_SOCKET;
            InitializeSRWLock(&result->lock);
            InitializeConditionVariable(&result->changed);
            asb_input_router_init(&result->router,emit,result);
            result->stop=CreateEventW(NULL,TRUE,FALSE,NULL);
            result->thread=result->stop?CreateThread(NULL,0,worker,result,0,NULL):NULL;
            if (!result->thread) {
                if (result->stop) CloseHandle(result->stop);
                free(result);result=NULL;
            } else sessions[free_slot]=result;
        }
    }
    if (result) InterlockedIncrement(&result->refs);
    ReleaseSRWLockExclusive(&registry_lock);
    if (previous) retire(previous);
    return result;
}

ASB_API void asb_input_release(AsbInputSession *s)
{
    if (s && !InterlockedDecrement(&s->refs)) free(s);
}

ASB_API void asb_input_status(AsbInputSession *s,AsbInputStatus *out)
{
    memset(out,0,sizeof(*out));
    out->connection=INVALID_SOCKET;
    out->flags=ASB_STATUS_AGENT_FINISHED|ASB_STATUS_USER_HAS_CONTROL;
    out->x=out->y=UINT32_MAX;out->keyboard_version=1;
    if (!s) return;
    AcquireSRWLockShared(&s->lock);
    *out=s->labels;
    out->flags=asb_input_router_flags(&s->router);
    out->generation=s->router.generation;out->work_id=s->router.work_id;
    out->x=s->router.cursor_x;out->y=s->router.cursor_y;
    out->gamepads=s->router.gamepads;
    out->connection=s->connection;out->keyboard_version=s->keyboard;out->mouse_version=s->mouse;
    ReleaseSRWLockShared(&s->lock);
}

ASB_API void asb_input_viewer(AsbInputSession *s,BOOL attached)
{
    if (!s) return;
    AcquireSRWLockExclusive(&s->lock);
    if (attached) { ++s->viewers;++s->episodes; }
    else if (s->viewers) --s->viewers;
    ReleaseSRWLockExclusive(&s->lock);
}

ASB_API DWORD asb_input_claim(AsbInputSession *s,const AsbInputStatus *labels)
{
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    AcquireSRWLockExclusive(&s->lock);
    if (s->retired) { ReleaseSRWLockExclusive(&s->lock);return ERROR_NOT_READY; }
    if (s->router.cancelled) { ReleaseSRWLockExclusive(&s->lock);return ERROR_CANCELLED; }
    ULONGLONG deadline=GetTickCount64()+10000;
    ++s->claiming;
    BOOL new_work=!s->router.working;
    while (!s->retired && s->connection==INVALID_SOCKET && GetTickCount64()<deadline)
        SleepConditionVariableSRW(&s->changed,&s->lock,100,0);
    DWORD error=s->retired || s->connection==INVALID_SOCKET?ERROR_NOT_READY:0;
    if (!error) {
        UINT32 work=s->router.work_id;
        if (!s->router.working) {
            unsigned random=0;
            if (rand_s(&random)) random=(unsigned)GetTickCount64();
            work=random%0x7ffffffe+1;
            s->labels=*labels;
        }
        error=asb_input_router_request(&s->router,work);
        /* End a failed hand over's connection. The worker retries unsent
           button releases for older helpers on the next connection. */
        if (error==ERROR_WRITE_FAULT && s->connection!=INVALID_SOCKET) shutdown(s->connection,SD_BOTH);
    }
    while (!error && !s->retired && s->router.transition && GetTickCount64()<deadline)
        SleepConditionVariableSRW(&s->changed,&s->lock,100,0);
    if (!error && s->retired) error=ERROR_NOT_READY;
    if (!error && s->router.transition) {
        error=ERROR_TIMEOUT;
        if (s->connection!=INVALID_SOCKET) shutdown(s->connection,SD_BOTH);
        asb_input_router_disconnect(&s->router);
        if (new_work) s->router.working=s->router.paused=0;
        WakeAllConditionVariable(&s->changed);
    }
    --s->claiming;
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

ASB_API DWORD asb_input_control(AsbInputSession *s,UINT32 command,UINT32 work)
{
    if (!s) return ERROR_INVALID_HANDLE;
    AcquireSRWLockExclusive(&s->lock);
    DWORD error=s->retired?ERROR_NOT_READY:asb_input_router_control(&s->router,command,work);
    /* As in asb_input_claim: a failed hand over ends the connection. */
    if (error==ERROR_WRITE_FAULT && s->connection!=INVALID_SOCKET) shutdown(s->connection,SD_BOTH);
    if (error==ERROR_WRITE_FAULT && s->connection==INVALID_SOCKET && command!=ASB_INPUT_USER_GRANT) error=0;
    WakeAllConditionVariable(&s->changed);
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

/* Under the session lock. A viewer that opened and closed during recovery
   may have changed the display set even though no viewer remains. */
static BOOL recovery_allowed(AsbInputSession *s,UINT32 lease,unsigned episode)
{
    return !s->retired && s->several && s->several_unconfirmed && !s->viewers &&
        s->episodes==episode && !s->router.cancelled && s->router.working &&
        !s->router.transition && s->router.owner==ASB_CONTROL_AGENT && s->router.generation==lease;
}

static BOOL recovery_send(AsbInputSession *s,UINT32 lease,unsigned episode,SOCKET fd,
                          const DisplayControlPacket *packet,ULONGLONG deadline)
{
    int sent=0;
    while (sent<(int)sizeof(*packet)) {
        /* Only the nonblocking write shares the lock with viewer attachment
           and control changes. Recheck after every wait or partial write. */
        if (!TryAcquireSRWLockShared(&s->lock)) return FALSE;
        if (!recovery_allowed(s,lease,episode) || GetTickCount64()>=deadline) {
            ReleaseSRWLockShared(&s->lock);
            return FALSE;
        }
        int n=send(fd,(const char *)packet+sent,(int)sizeof(*packet)-sent,0);
        int error=n==SOCKET_ERROR?WSAGetLastError():0;
        ReleaseSRWLockShared(&s->lock);
        if (n>0) { sent+=n;continue; }
        if (error!=WSAEWOULDBLOCK) return FALSE;
        ULONGLONG now=GetTickCount64();
        if (now>=deadline) return FALSE;
        fd_set writes;FD_ZERO(&writes);FD_SET(fd,&writes);
        struct timeval wait={0,(long)min(deadline-now,100)*1000};
        if (select(0,NULL,&writes,NULL,&wait)==SOCKET_ERROR) return FALSE;
    }
    return TRUE;
}

/* Asks the guest's display driver which displays it has, as display 1's
   window would, and unplugs the extras it shows: with no window open none is
   wanted. TRUE once a STATE taken after those UNPLUGs were handled shows no
   extra display present or asked for. An UNPLUG for display 0, which the
   driver refuses at once, marks that point. */
static BOOL guest_extras_gone(AsbInputSession *s,const AsbHeadlessTarget *target,UINT32 lease,unsigned episode)
{
    const uint32_t extras=(1u<<ASB_DISPLAY_MAX)-2u;
    DisplayControlPacket packet={0},sent;
    int have=0;
    BOOL unplugged=FALSE,marked=FALSE,gone=FALSE;
    ULONGLONG deadline=GetTickCount64()+3000;
    SOCKET fd=asb_channel_connect(target,ASB_CH_DISPLAY_CONTROL,1000);
    if (fd==INVALID_SOCKET) return FALSE;
    memset(&sent,0,sizeof(sent));
    sent.magic=DISPLAY_CONTROL_MAGIC;sent.version=DISPLAY_CONTROL_VERSION;sent.type=DISPLAY_CONTROL_HELLO;
    BOOL ok=recovery_send(s,lease,episode,fd,&sent,deadline);
    while (ok && !gone) {
        ULONGLONG now=GetTickCount64();
        if (now>=deadline) break;
        fd_set reads;FD_ZERO(&reads);FD_SET(fd,&reads);
        struct timeval wait={0,(long)min(deadline-now,100)*1000};
        int n=select(0,&reads,NULL,NULL,&wait);
        if (n==SOCKET_ERROR) break;
        if (!n) continue;
        n=recv(fd,(char *)&packet+have,(int)sizeof(packet)-have,0);
        if (n==SOCKET_ERROR && WSAGetLastError()==WSAEWOULDBLOCK) continue;
        if (n<=0) break;
        have+=n;
        if (have<(int)sizeof(packet)) continue;
        have=0;
        if (packet.magic!=DISPLAY_CONTROL_MAGIC) break;
        if (packet.version!=DISPLAY_CONTROL_VERSION) continue;
        if (packet.type==DISPLAY_CONTROL_RESULT && !packet.index) marked=TRUE;
        if (packet.type!=DISPLAY_CONTROL_STATE) continue;
        /* The first STATE answers this connection's HELLO: it is current. */
        if (!unplugged || marked) gone=((packet.status|packet.width)&extras)==0;
        if (gone || unplugged) continue;
        unplugged=TRUE;
        for (uint32_t i=1;ok && i<ASB_DISPLAY_MAX;++i)
            if ((packet.status|packet.width)&(1u<<i)) {
                sent.type=DISPLAY_CONTROL_UNPLUG;sent.index=i;
                ok=recovery_send(s,lease,episode,fd,&sent,deadline);
            }
        sent.type=DISPLAY_CONTROL_UNPLUG;sent.index=0;
        if (ok) ok=recovery_send(s,lease,episode,fd,&sent,deadline);
    }
    closesocket(fd);
    return gone;
}

/* An agent's mouse input while display 1 closed without seeing its extras
   gone: the guest is asked again (every 2 seconds at most, with no window
   open to ask it), and the hold ends once it shows them gone. */
static void confirm_single_display(AsbInputSession *s,UINT32 lease)
{
    AsbHeadlessTarget target;
    unsigned episode;
    AcquireSRWLockShared(&s->lock);
    target=s->target;
    episode=s->episodes;
    BOOL ask=recovery_allowed(s,lease,episode) && GetTickCount64()>=s->next_check;
    ReleaseSRWLockShared(&s->lock);
    if (!ask) return;
    BOOL gone=guest_extras_gone(s,&target,lease,episode);
    AcquireSRWLockExclusive(&s->lock);
    if (recovery_allowed(s,lease,episode)) {
        s->next_check=GetTickCount64()+2000;
        if (gone) s->several=s->several_unconfirmed=FALSE;
    }
    ReleaseSRWLockExclusive(&s->lock);
}

/* Under the session lock: sends the button releases not sent yet, before any
   other input. Each ends one press; a newer press of that button cancels it,
   so it never ends a press made after it. ERROR_NOT_READY when no connection
   can carry them yet. */
static DWORD send_pending_releases(AsbInputSession *s)
{
    for (uint32_t button=0;s->pending_releases && button<3;++button) {
        InputPacket release={INPUT_MAGIC,INPUT_MOUSE_BUTTON,button,0,0};
        if (!(s->pending_releases&(1u<<button))) continue;
        if (s->press_owner[button]!=s->pending_owner[button]) { s->pending_releases&=~(1u<<button);continue; }
        if (s->connection==INVALID_SOCKET) return ERROR_NOT_READY;
        s->router.write_blocked=0;
        if (!emit(s,&release)) return s->router.write_blocked>0?ASB_BUSY:ERROR_WRITE_FAULT;
        asb_input_router_observe(&s->router,0,&release);
    }
    return 0;
}

/* Under the session lock, after `p` was sent: records who made a button's
   latest press, which replaces any release still pending for that button. */
static void note_press(AsbInputSession *s,UINT32 owner,const InputPacket *p)
{
    if (p->type!=INPUT_MOUSE_BUTTON || p->param1>=3) return;
    if (p->param2) {
        s->press_owner[p->param1]=owner;
        s->pending_releases&=~(1u<<p->param1);
    }
}

static DWORD flush_releases_locked(AsbInputSession *s,UINT32 lease,DWORD timeout);

ASB_API DWORD asb_input_send(AsbInputSession *s,BOOL agent,UINT32 lease,const InputPacket *p)
{
    if (!s) return ERROR_INVALID_HANDLE;
    if (agent && (p->type==INPUT_MOUSE_MOVE || (p->type==INPUT_MOUSE_BUTTON && p->param2) || p->type==INPUT_MOUSE_WHEEL))
        confirm_single_display(s,lease);
    AcquireSRWLockExclusive(&s->lock);
    DWORD error=s->retired?ERROR_NOT_READY:send_pending_releases(s);
    if (!error && agent && s->router.unreleased && !s->router.cancelled &&
        !s->router.transition && s->router.owner==ASB_CONTROL_AGENT &&
        s->router.generation==lease && s->router.working)
        error=flush_releases_locked(s,lease,10000);
    /* With more than one display, an agent's mouse input needs a helper that
       places it by display (mouse version 3); an older one would put a
       click meant for display 1 on whichever monitor is primary. A button
       release still goes: it ends a press already delivered, wherever it
       landed, so that click is not reported as withheld. */
    if (!error && agent && s->several && s->mouse<INPUT_MOUSE_DISPLAY_VERSION &&
        (p->type==INPUT_MOUSE_MOVE || (p->type==INPUT_MOUSE_BUTTON && p->param2) || p->type==INPUT_MOUSE_WHEEL)) {
        /* Only a batch that still has control releases what is held: after
           the user takes control back, the held keys are the user's. */
        error=s->router.cancelled?ERROR_CANCELLED:
            s->router.transition || s->router.owner!=ASB_CONTROL_AGENT ||
            lease!=s->router.generation || !s->router.working?ERROR_ACCESS_DENIED:
            flush_releases_locked(s,lease,10000)?ASB_WITHHELD_UNRELEASED:ASB_WITHHELD;
    }
    if (!error) error=asb_input_router_send(&s->router,agent,lease,p);
    if (!error && agent) note_press(s,ASB_PRESS_AGENT,p);
    /* An agent's input that could not all be written ends the connection:
       the guest's helper then starts afresh, so a press it held back is not
       reported to the next batch's barrier, and it releases what it
       injected. */
    if (s->connection!=INVALID_SOCKET && ((error==ERROR_WRITE_FAULT && agent) ||
        (error && p->type==INPUT_PAD_REMOVE && !s->router.transition &&
         s->router.owner==ASB_CONTROL_USER && !agent))) shutdown(s->connection,SD_BOTH);
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

ASB_API void asb_input_set_several_displays(AsbInputSession *s,BOOL several)
{
    if (!s) return;
    AcquireSRWLockExclusive(&s->lock);
    s->several=several;s->several_unconfirmed=FALSE;
    ReleaseSRWLockExclusive(&s->lock);
}

/* Display 1 closed without seeing the extras gone: the hold stays until the
   guest shows them gone (confirm_single_display) or a window sets the flag. */
ASB_API void asb_input_several_unconfirmed(AsbInputSession *s)
{
    if (!s) return;
    AcquireSRWLockExclusive(&s->lock);
    if (s->several) { s->several_unconfirmed=TRUE;s->next_check=0; }
    ReleaseSRWLockExclusive(&s->lock);
}

/* A viewer window's button release. It ends only that window's own press,
   and only while that press is the button's latest: otherwise there is
   nothing of its own to end, and 0. On the current connection, whichever it
   is; kept and sent before any other input when none can carry it.
   ERROR_ACCESS_DENIED while the agent has control, whose hand over released
   the buttons. The decision and the send are one step under the lock, so no
   newer input comes between them. */
ASB_API DWORD asb_input_release_for(AsbInputSession *s,UINT32 owner,UINT32 button)
{
    InputPacket release={INPUT_MAGIC,INPUT_MOUSE_BUTTON,button,0,0};
    DWORD error=0;
    if (!s || button>=3) return ERROR_INVALID_PARAMETER;
    AcquireSRWLockExclusive(&s->lock);
    if (s->press_owner[button]!=owner || (s->pending_releases&(1u<<button))) error=0;
    else if (s->router.transition || s->router.owner==ASB_CONTROL_AGENT) {
        s->press_owner[button]=0;
        error=ERROR_ACCESS_DENIED;
    } else if (s->retired || send_pending_releases(s) || !emit(s,&release)) {
        s->pending_releases|=1u<<button;
        s->pending_owner[button]=owner;
    } else {
        asb_input_router_observe(&s->router,0,&release);
    }
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

ASB_API BOOL asb_input_several_displays(AsbInputSession *s)
{
    BOOL several=FALSE;
    if (!s) return FALSE;
    AcquireSRWLockShared(&s->lock);
    several=s->several;
    ReleaseSRWLockShared(&s->lock);
    return several;
}

ASB_API DWORD asb_input_send_on(AsbInputSession *s,SOCKET connection,UINT32 generation,UINT32 owner,const InputPacket *p)
{
    if (!s) return ERROR_INVALID_HANDLE;
    AcquireSRWLockExclusive(&s->lock);
    DWORD error=s->retired || s->connection!=connection || s->router.generation!=generation?ERROR_NOT_READY:
        send_pending_releases(s);
    if (!error) error=asb_input_router_send(&s->router,FALSE,0,p);
    if (!error) note_press(s,owner,p);
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

/* Takes the queued reply of this type whose param3 is `id`, leaving the
   others: each of a VM's display windows waits for its own replies. */
ASB_API BOOL asb_input_take_reply(AsbInputSession *s,UINT32 type,UINT32 id,InputPacket *p)
{
    if (!s) return FALSE;
    AcquireSRWLockExclusive(&s->lock);
    BOOL result=FALSE;
    for (unsigned i=s->head;i!=s->tail;++i) {
        InputPacket *reply=&s->replies[i%ARRAYSIZE(s->replies)];
        if (reply->type!=type || reply->param3!=id) continue;
        *p=*reply;
        for (unsigned j=i;j!=s->head;--j)
            s->replies[j%ARRAYSIZE(s->replies)]=s->replies[(j-1)%ARRAYSIZE(s->replies)];
        ++s->head;
        result=TRUE;
        break;
    }
    ReleaseSRWLockExclusive(&s->lock);
    return result;
}

static DWORD barrier_locked(AsbInputSession *s,UINT32 lease,DWORD timeout)
{
    DWORD error=s->retired?ERROR_NOT_READY:s->router.cancelled?ERROR_CANCELLED:
        s->router.generation!=lease || s->router.owner!=ASB_CONTROL_AGENT?ERROR_ACCESS_DENIED:0;
    UINT32 id=0;
    if (!error) {
        id=((++s->router.sequence)&INPUT_MOUSE_QUERY_SEQUENCE)|INPUT_MOUSE_QUERY_ROUTER;
        InputPacket packet={INPUT_MAGIC,INPUT_MOUSE_QUERY,INPUT_MOUSE_DISPLAY_VERSION,id,0};
        /* Unsent, it would leave a held-back press to the next batch's
           barrier: the connection ends instead, as in asb_input_send. */
        if (!emit(s,&packet)) {
            error=ERROR_WRITE_FAULT;
            if (s->connection!=INVALID_SOCKET) shutdown(s->connection,SD_BOTH);
        }
    }
    ULONGLONG deadline=GetTickCount64()+timeout;
    while (!error && s->barrier_done!=id && GetTickCount64()<deadline && s->router.generation==lease)
        SleepConditionVariableSRW(&s->changed,&s->lock,50,0);
    if (!error) error=s->router.cancelled?ERROR_CANCELLED:s->router.generation!=lease?ERROR_ACCESS_DENIED:
        s->barrier_done!=id?ERROR_TIMEOUT:
        s->barrier_withheld?(s->barrier_unreleased?ASB_WITHHELD_UNRELEASED:ASB_WITHHELD):0;  /* the guest held back a press: not delivered; or a release it refused is still outstanding */
    /* The guest held something back, perhaps the move itself: the position
       the router recorded when the move was written is not known to be the
       pointer's, so it is reported as unknown. */
    if (error==ASB_WITHHELD || error==ASB_WITHHELD_UNRELEASED) s->router.cursor_x=s->router.cursor_y=UINT32_MAX;
    return error;
}

/* Drain even a partially written set of releases. A rejected cleanup
   button belongs to this batch, never to the next action's barrier. */
static DWORD flush_releases_locked(AsbInputSession *s,UINT32 lease,DWORD timeout)
{
    UINT32 buttons=s->router.buttons;
    s->router.write_blocked=0;
    DWORD error=asb_input_router_release(&s->router)?0:
        s->router.write_blocked>0?ASB_BUSY:ASB_WRITE;
    if (buttons!=s->router.buttons) {
        DWORD reply=barrier_locked(s,lease,timeout);
        if (reply) return reply==ASB_WITHHELD?ASB_BUSY:reply;
    }
    return error;
}

ASB_API DWORD asb_input_barrier(AsbInputSession *s,UINT32 lease,UINT32 devices,DWORD timeout)
{
    if (!s) return ERROR_INVALID_HANDLE;
    AcquireSRWLockExclusive(&s->lock);
    DWORD error;
    if (devices==ASB_BATCH_DESKTOP) {
        error=barrier_locked(s,lease,timeout);
        if ((error==ASB_WITHHELD || error==ASB_WITHHELD_UNRELEASED) && flush_releases_locked(s,lease,timeout))
            error=ASB_WITHHELD_UNRELEASED;
    } else {
        uint32_t *pending=NULL;
        error=s->retired?ERROR_NOT_READY:asb_input_router_barrier(&s->router,lease,devices,&pending);
        if (!error) {
            ULONGLONG deadline=GetTickCount64()+timeout;
            while (*pending && GetTickCount64()<deadline && s->router.generation==lease)
                SleepConditionVariableSRW(&s->changed,&s->lock,50,0);
            error=asb_input_router_result(&s->router,lease,devices,pending);
        }
    }
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

ASB_API DWORD asb_input_begin_batch(AsbInputSession *s,UINT32 lease,UINT32 devices)
{
    if (!s) return ERROR_INVALID_HANDLE;
    AcquireSRWLockExclusive(&s->lock);
    ULONGLONG deadline=GetTickCount64()+10000;
    DWORD error;
    while ((error=s->retired?ASB_NOT_READY:asb_input_router_begin_batch(&s->router,lease,devices))==ASB_BUSY &&
           devices!=ASB_BATCH_DESKTOP) {
        ULONGLONG now=GetTickCount64();
        if (now>=deadline) { error=ASB_TIMEOUT;break; }
        SleepConditionVariableSRW(&s->changed,&s->lock,(DWORD)(deadline-now),0);
    }
    ReleaseSRWLockExclusive(&s->lock);
    return error;
}

ASB_API void asb_input_end_batch(AsbInputSession *s,UINT32 devices)
{
    AcquireSRWLockExclusive(&s->lock);
    s->router.batches&=~devices;
    WakeAllConditionVariable(&s->changed);
    ReleaseSRWLockExclusive(&s->lock);
}

ASB_API void asb_input_context(AsbVmId id,AsbInputStatus *context)
{
    memset(context,0,sizeof(*context));
    context->flags=ASB_STATUS_AGENT_FINISHED|ASB_STATUS_USER_HAS_CONTROL;
    context->x=context->y=UINT32_MAX;
    AcquireSRWLockShared(&registry_lock);
    for (int i=0;i<ASB_MAX_VMS;++i)
        if (sessions[i] && sessions[i]->target.id==id) { asb_input_status(sessions[i],context);break; }
    ReleaseSRWLockShared(&registry_lock);
}

ASB_API void asb_headless_forget(AsbVmId id)
{
    AsbInputSession *removed[ASB_MAX_VMS];
    unsigned count=0;
    AcquireSRWLockExclusive(&registry_lock);
    for (int i=0;i<ASB_MAX_VMS;++i) if (sessions[i] && (!id || sessions[i]->target.id==id)) {
        removed[count++]=sessions[i];
        sessions[i]=NULL;
    }
    ReleaseSRWLockExclusive(&registry_lock);
    for (unsigned i=0;i<count;++i) retire(removed[i]);
    asb_ssh_shutdown(id);
}

ASB_API void asb_headless_shutdown(void)
{
    asb_headless_forget(0);
    asb_file_forget(0);
}
