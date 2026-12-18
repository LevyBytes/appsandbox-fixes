#include "headless_vm.h"
#include "../core/file_transfer.h"
#include "../../tools/transport/asb_transport.h"
#include <strings.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct AsbMacInput {
    atomic_int references,stop;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t thread;
    AsbMacHeadlessTarget target;
    AsbInputRouter router;
    AsbMacInputStatus labels;
    int fd,viewer,claiming,retired,connected;
    uint32_t keyboard,mouse,barrier_done,barrier_withheld,barrier_unreleased;
    uint32_t held_buttons; /* successful writes, independent of router resets */
};

static pthread_mutex_t registry_lock=PTHREAD_MUTEX_INITIALIZER;
static AsbMacInput *sessions[32];

uint64_t asb_mac_milliseconds(void)
{
    struct timespec now;clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000+now.tv_nsec/1000000;
}

static void wait_changed(AsbMacInput *s,unsigned ms)
{
    struct timespec until;clock_gettime(CLOCK_REALTIME,&until);
    until.tv_sec+=ms/1000;until.tv_nsec+=(long)(ms%1000)*1000000;
    if (until.tv_nsec>=1000000000) { ++until.tv_sec;until.tv_nsec-=1000000000; }
    pthread_cond_timedwait(&s->changed,&s->lock,&until);
}

static int emit(void *context,const InputPacket *packet)
{
    AsbMacInput *s=context;
    if (s->fd<0 || !s->connected) return 0;
    ssize_t n=send(s->fd,packet,sizeof(*packet),0);
    if (n==(ssize_t)sizeof(*packet)) {
        if (packet->type==INPUT_MOUSE_BUTTON && packet->param1<3) {
            if (packet->param2) s->held_buttons|=1u<<packet->param1;
            else s->held_buttons&=~(1u<<packet->param1);
        }
        return 1;
    }
    if (packet->type!=INPUT_PAD_REMOVE && n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) {
        if (s->router.write_blocked>=0) s->router.write_blocked=1;
        return 0;
    }
    s->router.write_blocked=-1;
    shutdown(s->fd,SHUT_RDWR);return 0;
}

void asb_mac_input_release(AsbMacInput *s)
{
    if (s && atomic_fetch_sub(&s->references,1)==1) {
        asb_mac_channel_release(s->target.channel);
        pthread_mutex_destroy(&s->lock);
        pthread_cond_destroy(&s->changed);free(s);
    }
}

static int input_stopped(void *context)
{
    return atomic_load(&((AsbMacInput *)context)->stop)!=0;
}

static void *input_worker(void *context)
{
    AsbMacInput *s=context;
    int native=!strcasecmp(s->target.os_type,"macOS");
    while (!atomic_load(&s->stop)) {
        pthread_mutex_lock(&s->lock);
        int needed=s->viewer>=0 || s->claiming || s->router.working || s->router.transition || s->held_buttons;
        if (!needed) wait_changed(s,100);
        pthread_mutex_unlock(&s->lock);
        if (!needed) continue;
        int fd=native?asb_mac_native_input_connect(&s->target):asb_mac_channel_connect(&s->target,ASB_CH_INPUT,1000);
        if (fd<0) { usleep(100000);continue; }
        int keyboard=1,mouse=0,pad=0;
        pthread_mutex_lock(&s->lock);
        if (s->retired) { pthread_mutex_unlock(&s->lock);close(fd);break; }
        s->fd=fd;pthread_mutex_unlock(&s->lock);
        int good=asb_mac_input_versions(fd,input_stopped,s,&keyboard,&mouse,native?NULL:&pad);
        /* A legacy version 2 router can set the handover bit by counting.
           Advertise refusal handling separately, before any input. */
        if (good && mouse==INPUT_MOUSE_NORMALIZED_VERSION && !strcasecmp(s->target.os_type,"Windows")) {
            InputPacket caps={INPUT_MAGIC,INPUT_MOUSE_CAPABILITIES,INPUT_MOUSE_REPLY_WITHHELD|INPUT_MOUSE_REPLY_UNRELEASED,0,0};
            good=send(fd,&caps,sizeof(caps),0)==(ssize_t)sizeof(caps);
        }
        if (!good) {
            pthread_mutex_lock(&s->lock);s->fd=-1;pthread_mutex_unlock(&s->lock);
            close(fd);usleep(100000);continue;
        }
        fcntl(fd,F_SETFL,fcntl(fd,F_GETFL)|O_NONBLOCK);
        pthread_mutex_lock(&s->lock);
        s->router.gamepads.version=pad;
        s->fd=fd;s->connected=1;s->keyboard=keyboard;s->mouse=mouse;
        /* Before publishing this connection, finish presses left down in
           older helpers. A failed write leaves the remaining bits intact. */
        for (uint32_t button=0;button<3;++button) {
            InputPacket up={INPUT_MAGIC,INPUT_MOUSE_BUTTON,button,0,0};
            if ((s->held_buttons&(1u<<button)) && !emit(s,&up)) {
                s->connected=0;s->fd=-1;
                break;
            }
        }
        if (!s->connected) {
            pthread_mutex_unlock(&s->lock);
            close(fd);usleep(100000);continue;
        }
        pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
        InputPacket response;size_t count=0;
        while (!atomic_load(&s->stop)) {
            pthread_mutex_lock(&s->lock);
            needed=s->viewer>=0 || s->claiming || s->router.working || s->router.transition;
            pthread_mutex_unlock(&s->lock);
            if (!needed) break;
            struct pollfd pending={fd,POLLIN,0};
            int result=poll(&pending,1,10);
            if (result<0 && errno==EINTR) continue;
            if (result<0) break;
            if (!result) continue;
            ssize_t n=recv(fd,(char *)&response+count,sizeof(response)-count,0);
            if (n<0 && (errno==EINTR || errno==EAGAIN)) continue;
            if (n<=0) break;
            count+=(size_t)n;
            if (count<sizeof(response)) continue;
            count=0;
            if (response.magic!=INPUT_MAGIC) break;
            pthread_mutex_lock(&s->lock);
            int handled=asb_input_router_reply(&s->router,&response);
            if (handled<0) { pthread_mutex_unlock(&s->lock);break; }
            if (response.type==INPUT_MOUSE_REPLY && (response.param2&0x80000000u)) {
                s->barrier_withheld=response.param3&INPUT_MOUSE_REPLY_WITHHELD;
                s->barrier_unreleased=(response.param3&INPUT_MOUSE_REPLY_UNRELEASED)!=0;
                s->barrier_done=response.param2;
            }
            else if (!handled && s->viewer>=0 && send(s->viewer,&response,sizeof(response),0)!=(ssize_t)sizeof(response))
                shutdown(s->viewer,SHUT_RDWR);
            pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
        }
        pthread_mutex_lock(&s->lock);
        s->fd=-1;s->connected=0;s->keyboard=1;s->mouse=0;
        asb_input_router_disconnect(&s->router);
        if (s->viewer>=0) shutdown(s->viewer,SHUT_RDWR);
        pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
        close(fd);
    }
    return NULL;
}

static void retire(AsbMacInput *s)
{
    pthread_mutex_lock(&s->lock);s->retired=1;atomic_store(&s->stop,1);
    if (s->fd>=0) shutdown(s->fd,SHUT_RDWR);
    if (s->viewer>=0) shutdown(s->viewer,SHUT_RDWR);
    asb_input_router_disconnect(&s->router);s->router.working=s->router.paused=0;
    pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
    pthread_join(s->thread,NULL);asb_mac_input_release(s);
}

AsbMacInput *asb_mac_input_session(const AsbMacHeadlessTarget *target)
{
    AsbMacInput *result=NULL,*old=NULL;
    pthread_mutex_lock(&registry_lock);
    int empty=-1;
    for (int i=0;i<32;++i) {
        if (!sessions[i]) { if (empty<0) empty=i;continue; }
        if (sessions[i]->target.id!=target->id) continue;
        if (sessions[i]->target.run_id==target->run_id) result=sessions[i];
        else { old=sessions[i];sessions[i]=NULL;empty=i; }
        break;
    }
    if (!result && empty>=0) {
        result=calloc(1,sizeof(*result));
        if (result) {
            atomic_init(&result->references,1);result->fd=result->viewer=-1;
            pthread_mutex_init(&result->lock,NULL);pthread_cond_init(&result->changed,NULL);
            result->target=*target;asb_mac_channel_retain(target->channel);
            asb_input_router_init(&result->router,emit,result);
            result->router.mouse_offer=INPUT_MOUSE_NORMALIZED_VERSION;
            if (pthread_create(&result->thread,NULL,input_worker,result)) { asb_mac_input_release(result);result=NULL; }
            else sessions[empty]=result;
        }
    }
    if (result) atomic_fetch_add(&result->references,1);
    pthread_mutex_unlock(&registry_lock);
    if (old) retire(old);
    return result;
}

void asb_mac_input_status(AsbMacInput *s,AsbMacInputStatus *out)
{
    memset(out,0,sizeof(*out));out->flags=ASB_STATUS_AGENT_FINISHED|ASB_STATUS_USER_HAS_CONTROL;
    out->x=out->y=UINT32_MAX;out->keyboard_version=1;
    if (!s) return;
    pthread_mutex_lock(&s->lock);*out=s->labels;
    out->flags=asb_input_router_flags(&s->router);out->generation=s->router.generation;out->work_id=s->router.work_id;
    out->x=s->router.cursor_x;out->y=s->router.cursor_y;out->keyboard_version=s->keyboard;out->mouse_version=s->mouse;
    out->gamepads=s->router.gamepads;
    out->connected=s->connected;pthread_mutex_unlock(&s->lock);
}

void asb_mac_input_context(uint64_t id,AsbMacInputStatus *out)
{
    pthread_mutex_lock(&registry_lock);AsbMacInput *s=NULL;
    for (int i=0;i<32;++i) if (sessions[i] && sessions[i]->target.id==id) { s=sessions[i];break; }
    asb_mac_input_status(s,out);pthread_mutex_unlock(&registry_lock);
}

uint32_t asb_mac_input_claim(AsbMacInput *s,const AsbMacInputStatus *labels)
{
    if (!s) return ASB_MEMORY;
    pthread_mutex_lock(&s->lock);
    uint32_t error=s->retired?ASB_NOT_READY:s->router.cancelled?ASB_CANCELLED:0;
    uint64_t deadline=asb_mac_milliseconds()+10000;++s->claiming;
    while (!error && !s->connected && !s->retired && asb_mac_milliseconds()<deadline) wait_changed(s,100);
    if (!error && (s->retired || !s->connected)) error=ASB_NOT_READY;
    int fresh=!s->router.working;
    if (!error) {
        uint32_t work=s->router.work_id;
        if (fresh) {
            work=arc4random_uniform(0x7ffffffe)+1;
            uint32_t width=s->labels.width,height=s->labels.height;s->labels=*labels;
            s->labels.width=width;s->labels.height=height;
        }
        error=asb_input_router_request(&s->router,work);
        /* Reset the stream. The worker retries outstanding button releases. */
        if (error==ASB_WRITE && s->fd>=0) shutdown(s->fd,SHUT_RDWR);
    }
    while (!error && !s->retired && s->router.transition && asb_mac_milliseconds()<deadline) wait_changed(s,100);
    if (!error && s->retired) error=ASB_NOT_READY;
    if (!error && s->router.transition) {
        error=ASB_TIMEOUT;if (s->fd>=0) shutdown(s->fd,SHUT_RDWR);
        asb_input_router_disconnect(&s->router);if (fresh) s->router.working=s->router.paused=0;
    }
    --s->claiming;pthread_mutex_unlock(&s->lock);return error;
}

uint32_t asb_mac_input_control(AsbMacInput *s,uint32_t command,uint32_t work)
{
    if (!s) return ASB_NOT_READY;
    pthread_mutex_lock(&s->lock);
    uint32_t error=s->retired?ASB_NOT_READY:asb_input_router_control(&s->router,command,work);
    /* As in claiming: a failed hand over ends the connection. */
    if (error==ASB_WRITE && s->fd>=0) shutdown(s->fd,SHUT_RDWR);
    if (error==ASB_WRITE && s->fd<0 && command!=ASB_INPUT_USER_GRANT) error=0;
    pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);return error;
}

static uint32_t flush_releases_locked(AsbMacInput *s,uint32_t lease,unsigned timeout);

uint32_t asb_mac_input_send(AsbMacInput *s,int agent,uint32_t lease,const InputPacket *packet)
{
    if (!s) return ASB_NOT_READY;
    pthread_mutex_lock(&s->lock);
    uint32_t error=s->retired?ASB_NOT_READY:0;
    if (!error && agent && s->router.unreleased && !s->router.cancelled &&
        !s->router.transition && s->router.owner==ASB_CONTROL_AGENT &&
        s->router.generation==lease && s->router.working)
        error=flush_releases_locked(s,lease,10000);
    if (!error) error=asb_input_router_send(&s->router,agent,lease,packet);
    /* An agent's input that could not all be written ends the connection:
       the guest's helper then starts afresh, so a press it held back is not
       reported to the next batch's barrier. */
    if (s->fd>=0 && ((error==ASB_WRITE && agent) ||
        (error && packet->type==INPUT_PAD_REMOVE && !s->router.transition &&
         s->router.owner==ASB_CONTROL_USER && !agent))) shutdown(s->fd,SHUT_RDWR);
    pthread_mutex_unlock(&s->lock);return error;
}

static uint32_t barrier_locked(AsbMacInput *s,uint32_t lease,unsigned timeout)
{
    uint32_t error=s->retired?ASB_NOT_READY:s->router.cancelled?ASB_CANCELLED:
        s->router.generation!=lease || s->router.owner!=ASB_CONTROL_AGENT?ASB_DENIED:0;
    uint32_t id=0;
    if (!error) {
        id=((++s->router.sequence)&INPUT_MOUSE_QUERY_SEQUENCE)|INPUT_MOUSE_QUERY_ROUTER;
        InputPacket packet={INPUT_MAGIC,INPUT_MOUSE_QUERY,s->router.mouse_offer,id,0};
        if (!emit(s,&packet)) { error=ASB_WRITE;if (s->fd>=0) shutdown(s->fd,SHUT_RDWR); }
    }
    uint64_t deadline=asb_mac_milliseconds()+timeout;
    while (!error && s->barrier_done!=id && s->router.generation==lease && asb_mac_milliseconds()<deadline) wait_changed(s,50);
    if (!error) error=s->router.cancelled?ASB_CANCELLED:s->router.generation!=lease?ASB_DENIED:
        s->barrier_done!=id?ASB_TIMEOUT:s->barrier_withheld?(s->barrier_unreleased?ASB_WITHHELD_UNRELEASED:ASB_WITHHELD):0;
    /* A withheld move's recorded position is not known to be the pointer's. */
    if (error==ASB_WITHHELD || error==ASB_WITHHELD_UNRELEASED) s->router.cursor_x=s->router.cursor_y=UINT32_MAX;
    return error;
}

/* Keep cleanup replies separate from the next batch, as on Windows. */
static uint32_t flush_releases_locked(AsbMacInput *s,uint32_t lease,unsigned timeout)
{
    uint32_t buttons=s->router.buttons;
    s->router.write_blocked=0;
    uint32_t error=asb_input_router_release(&s->router)?0:
        s->router.write_blocked>0?ASB_BUSY:ASB_WRITE;
    if (buttons!=s->router.buttons) {
        uint32_t reply=barrier_locked(s,lease,timeout);
        if (reply) return reply==ASB_WITHHELD?ASB_BUSY:reply;
    }
    return error;
}

uint32_t asb_mac_input_barrier(AsbMacInput *s,uint32_t lease,uint32_t devices,unsigned timeout)
{
    if (!s) return ASB_NOT_READY;
    pthread_mutex_lock(&s->lock);
    uint32_t error;
    if (devices==ASB_BATCH_DESKTOP) {
        error=barrier_locked(s,lease,timeout);
        if ((error==ASB_WITHHELD || error==ASB_WITHHELD_UNRELEASED) && flush_releases_locked(s,lease,timeout))
            error=ASB_WITHHELD_UNRELEASED;
    } else {
        uint32_t *pending=NULL;
        error=s->retired?ASB_NOT_READY:asb_input_router_barrier(&s->router,lease,devices,&pending);
        if (!error) {
            uint64_t deadline=asb_mac_milliseconds()+timeout;
            while (*pending && s->router.generation==lease && asb_mac_milliseconds()<deadline) wait_changed(s,50);
            error=asb_input_router_result(&s->router,lease,devices,pending);
        }
    }
    pthread_mutex_unlock(&s->lock);return error;
}

uint32_t asb_mac_input_begin_batch(AsbMacInput *s,uint32_t lease,uint32_t devices)
{
    if (!s) return ASB_NOT_READY;
    pthread_mutex_lock(&s->lock);
    uint64_t deadline=asb_mac_milliseconds()+10000;
    uint32_t error;
    while ((error=s->retired?ASB_NOT_READY:asb_input_router_begin_batch(&s->router,lease,devices))==ASB_BUSY &&
           devices!=ASB_BATCH_DESKTOP) {
        uint64_t now=asb_mac_milliseconds();
        if (now>=deadline) { error=ASB_TIMEOUT;break; }
        wait_changed(s,(unsigned)(deadline-now));
    }
    pthread_mutex_unlock(&s->lock);return error;
}

void asb_mac_input_end_batch(AsbMacInput *s,uint32_t devices)
{
    pthread_mutex_lock(&s->lock);s->router.batches&=~devices;
    pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
}

static void *viewer_worker(void *context)
{
    AsbMacInput *s=context;int fd;
    pthread_mutex_lock(&s->lock);fd=s->viewer;uint64_t deadline=asb_mac_milliseconds()+2000;
    while (!s->connected && !s->retired && asb_mac_milliseconds()<deadline) wait_changed(s,50);
    int ready=s->connected;pthread_mutex_unlock(&s->lock);
    uint32_t magic=INPUT_READY_MAGIC;
    if (ready && !asb_mac_channel_write(fd,&magic,sizeof(magic))) {
        InputPacket packet;
        while (!atomic_load(&s->stop)) {
            struct pollfd pending={fd,POLLIN,0};
            int ready=poll(&pending,1,1000);
            if (ready<0 && errno==EINTR) continue;
            if (ready<0) break;
            if (!ready) continue;
            if (asb_mac_channel_read(fd,&packet,sizeof(packet)) || packet.magic!=INPUT_MAGIC) break;
            pthread_mutex_lock(&s->lock);
            if (packet.type==INPUT_KEYBOARD_QUERY || packet.type==INPUT_MOUSE_QUERY) {
                InputPacket response={INPUT_MAGIC,packet.type==INPUT_KEYBOARD_QUERY?INPUT_KEYBOARD_REPLY:INPUT_MOUSE_REPLY,
                    packet.type==INPUT_KEYBOARD_QUERY?s->keyboard:s->mouse,packet.param2,0};
                if (send(fd,&response,sizeof(response),0)!=(ssize_t)sizeof(response)) { pthread_mutex_unlock(&s->lock);break; }
            } else asb_input_router_send(&s->router,0,0,&packet);
            pthread_mutex_unlock(&s->lock);
        }
    }
    pthread_mutex_lock(&s->lock);s->viewer=-1;pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
    close(fd);asb_mac_input_release(s);return NULL;
}

int asb_mac_input_viewer(AsbMacInput *s)
{
    if (!s) return -1;
    int pair[2];if (socketpair(AF_UNIX,SOCK_STREAM,0,pair)) return -1;
    int yes=1;
    setsockopt(pair[0],SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));setsockopt(pair[1],SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
    fcntl(pair[0],F_SETFD,FD_CLOEXEC);fcntl(pair[1],F_SETFD,FD_CLOEXEC);
    fcntl(pair[0],F_SETFL,fcntl(pair[0],F_GETFL)|O_NONBLOCK);
    pthread_mutex_lock(&s->lock);
    if (s->viewer>=0 || s->retired) { pthread_mutex_unlock(&s->lock);close(pair[0]);close(pair[1]);return -1; }
    s->viewer=pair[0];atomic_fetch_add(&s->references,1);pthread_t thread;
    if (pthread_create(&thread,NULL,viewer_worker,s)) {
        s->viewer=-1;pthread_mutex_unlock(&s->lock);close(pair[0]);close(pair[1]);asb_mac_input_release(s);return -1;
    }
    pthread_detach(thread);pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);return pair[1];
}

void asb_mac_input_dimensions(uint64_t id,unsigned width,unsigned height)
{
    pthread_mutex_lock(&registry_lock);
    for (int i=0;i<32;++i) if (sessions[i] && sessions[i]->target.id==id) {
        pthread_mutex_lock(&sessions[i]->lock);sessions[i]->labels.width=width;sessions[i]->labels.height=height;
        pthread_mutex_unlock(&sessions[i]->lock);break;
    }
    pthread_mutex_unlock(&registry_lock);
}

void asb_mac_input_forget(uint64_t id)
{
    AsbMacInput *removed[32];unsigned count=0;
    pthread_mutex_lock(&registry_lock);
    for (int i=0;i<32;++i) if (sessions[i] && (!id || sessions[i]->target.id==id)) { removed[count++]=sessions[i];sessions[i]=NULL; }
    pthread_mutex_unlock(&registry_lock);
    for (unsigned i=0;i<count;++i) retire(removed[i]);
    asb_mac_ssh_shutdown(id);
    asb_file_forget(id);
}
