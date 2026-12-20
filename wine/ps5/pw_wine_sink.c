/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pw_wine_sink.h"
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static PwWinePresentSink sink;
static void *sink_context;
static PwWineDisplayRelease display_release;
static void *display_context;
static pthread_mutex_t release_lock=PTHREAD_MUTEX_INITIALIZER;
static PwWineInput queue[PW_WINE_INPUT_QUEUE];
static uint32_t head,count;
static PwWineSinkStats stats;
static pthread_once_t wake_once=PTHREAD_ONCE_INIT;
static int wake[2]={-1,-1};
static PwWinePad pad_state[PW_WINE_PADS];
static PwWinePadExtra pad_extra[PW_WINE_PADS];
static uint32_t pad_changes;
static uint32_t rumble_left[PW_WINE_PADS],rumble_right[PW_WINE_PADS],rumble_changed[PW_WINE_PADS];
/* The strongest since the last read: a pulse that ended before it. */
static uint32_t rumble_peak_left[PW_WINE_PADS],rumble_peak_right[PW_WINE_PADS];
static uint32_t pads_wanted;
/* Indexes a driver attached (pw_wine_attach_pad), with their info. */
static uint32_t pads_attached;
static PwWinePadInfo pad_info[PW_WINE_PADS];
static struct pw_title_menu menu_state={.version=PW_TITLE_MENU_VERSION};
static PwWineNotify notify_sink;
static void *notify_context;
/* The invite question: open while invite_deadline is set, its answer kept
 * in invite_answer until it is read. Each question asked or forgotten gets
 * a new invite_generation, so an accept meant for one never answers the
 * next. */
static uint32_t invite_enabled,invite_answer;
static uint64_t invite_deadline,invite_generation;
/* Audio has its own lock: its sink blocks for a grain, which must not hold
 * up frames or input. */
static pthread_mutex_t audio_lock=PTHREAD_MUTEX_INITIALIZER;
static PwWineAudioSink audio_sink;
static void *audio_context;
static uint64_t grains,grains_dropped;
/* The microphone has its own: a read blocks for a grain, which must not
 * hold up the output. Only the driver's capture thread calls in. */
static pthread_mutex_t input_lock=PTHREAD_MUTEX_INITIALIZER;
static PwWineAudioInput audio_input;
static void *input_context;
static int input_set,input_open;
static uint64_t input_grains,input_failed;

static void create_wake_pipe(void)
{
    int pair[2];
    if(pipe(pair))return;
    for(int i=0;i<2;i++) {
        fcntl(pair[i],F_SETFL,fcntl(pair[i],F_GETFL)|O_NONBLOCK);
        fcntl(pair[i],F_SETFD,FD_CLOEXEC);
    }
    wake[0]=pair[0];wake[1]=pair[1];
}
int pw_wine_input_fd(void)
{
    pthread_once(&wake_once,create_wake_pipe);
    return wake[0];
}
/* A full pipe is already readable: nothing is lost. */
static void wake_driver(void)
{
    char byte=1;
    pthread_once(&wake_once,create_wake_pipe);
    if(wake[1]!=-1 && write(wake[1],&byte,1)<0){}
}

void pw_wine_set_present_sink(PwWinePresentSink new_sink,void *context)
{
    pthread_mutex_lock(&lock);
    sink=new_sink;sink_context=context;
    pthread_mutex_unlock(&lock);
}
void pw_wine_set_display_release(PwWineDisplayRelease release,void *context)
{
    pthread_mutex_lock(&lock);
    display_release=release;display_context=context;
    pthread_mutex_unlock(&lock);
}
int pw_wine_release_display(void)
{
    PwWineDisplayRelease release;
    void *context;
    int status=0,released;
    /* The title's callback waits for its main thread to close the video
     * output, and that thread posts input and the pad's state here while it
     * runs (the pad every frame): the callback must not hold the lock they
     * take, or the main thread blocks until the title gives up. Releases
     * are serialised by a lock of their own, so a second caller waits for
     * the first one's answer. */
    pthread_mutex_lock(&release_lock);
    pthread_mutex_lock(&lock);
    released=stats.display_released;release=display_release;context=display_context;
    pthread_mutex_unlock(&lock);
    if(!released && release)status=release(context);
    if(!status) {
        pthread_mutex_lock(&lock);
        stats.display_released=1;
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_unlock(&release_lock);
    return status;
}
int pw_wine_present(const void *bgra,uint32_t width,uint32_t height,uint32_t stride)
{
    int status=-1;
    /* The lock also serialises frames: the sink sees one at a time. */
    pthread_mutex_lock(&lock);
    if(sink && bgra && width && height && stride>=width*4u)
        status=sink(sink_context,bgra,width,height,stride);
    if(status)stats.frames_dropped++;
    else stats.frames++;
    pthread_mutex_unlock(&lock);
    return status;
}

static int valid(const PwWineInput *e)
{
    switch(e->type) {
    case PW_WINE_INPUT_KEY:return e->code>0 && e->code<256 && e->down<=1;
    case PW_WINE_INPUT_MOUSE_MOVE:return 1;
    case PW_WINE_INPUT_MOUSE_WHEEL:return e->x!=0 && e->code==0 && e->y==0 && e->down==0;
    case PW_WINE_INPUT_MOUSE_BUTTON:return e->code<=4 && e->down<=1;
    default:return 0;
    }
}
int pw_wine_post_input(const PwWineInput *event)
{
    int status=-1;
    pthread_mutex_lock(&lock);
    if(event && valid(event) && count<PW_WINE_INPUT_QUEUE) {
        queue[(head+count)%PW_WINE_INPUT_QUEUE]=*event;count++;
        stats.inputs_posted++;status=0;
    }
    else stats.inputs_dropped++;
    pthread_mutex_unlock(&lock);
    if(!status)wake_driver();
    return status;
}
int pw_wine_next_input(PwWineInput *event)
{
    int found=0;
    if(!event)return 0;
    pthread_mutex_lock(&lock);
    if(count) {
        *event=queue[head];head=(head+1)%PW_WINE_INPUT_QUEUE;count--;
        stats.inputs_delivered++;found=1;
    }
    pthread_mutex_unlock(&lock);
    return found;
}
void pw_wine_set_audio_sink(PwWineAudioSink new_sink,void *context)
{
    pthread_mutex_lock(&audio_lock);
    audio_sink=new_sink;audio_context=context;
    pthread_mutex_unlock(&audio_lock);
}
int pw_wine_audio_available(void)
{
    pthread_mutex_lock(&audio_lock);
    int available=audio_sink!=NULL;
    pthread_mutex_unlock(&audio_lock);
    return available;
}
int pw_wine_audio_output(const int16_t *frames)
{
    int status=-1;
    /* The lock also serialises grains: the sink sees one at a time. */
    pthread_mutex_lock(&audio_lock);
    if(audio_sink && frames)status=audio_sink(audio_context,frames);
    if(status)grains_dropped++;
    else grains++;
    pthread_mutex_unlock(&audio_lock);
    return status;
}

void pw_wine_set_audio_input(const PwWineAudioInput *input,void *context)
{
    pthread_mutex_lock(&input_lock);
    if(input_set && input_open && audio_input.close)audio_input.close(input_context);
    input_open=0;
    input_set=input && input->open && input->read && input->close;
    if(input_set){audio_input=*input;input_context=context;}
    else{memset(&audio_input,0,sizeof(audio_input));input_context=NULL;}
    pthread_mutex_unlock(&input_lock);
}
int pw_wine_audio_input_available(void)
{
    pthread_mutex_lock(&input_lock);
    int available=input_set;
    pthread_mutex_unlock(&input_lock);
    return available;
}
int pw_wine_audio_input_open(uint32_t *rate)
{
    int status=-1;
    pthread_mutex_lock(&input_lock);
    if(input_set && !input_open && rate) {
        status=audio_input.open(input_context,rate);
        input_open=status==0;
    }
    pthread_mutex_unlock(&input_lock);
    return status;
}
int pw_wine_audio_input_read(int16_t *frames)
{
    int status=-1;
    pthread_mutex_lock(&input_lock);
    if(input_set && input_open && frames)status=audio_input.read(input_context,frames);
    if(status)input_failed++;
    else input_grains++;
    pthread_mutex_unlock(&input_lock);
    return status;
}
void pw_wine_audio_input_close(void)
{
    pthread_mutex_lock(&input_lock);
    if(input_set && input_open)audio_input.close(input_context);
    input_open=0;
    pthread_mutex_unlock(&input_lock);
}

void pw_wine_sink_stats(PwWineSinkStats *out)
{
    if(!out)return;
    pthread_mutex_lock(&lock);
    *out=stats;
    pthread_mutex_unlock(&lock);
    pthread_mutex_lock(&audio_lock);
    out->grains=grains;out->grains_dropped=grains_dropped;
    pthread_mutex_unlock(&audio_lock);
    pthread_mutex_lock(&input_lock);
    out->input_grains=input_grains;out->input_failed=input_failed;
    pthread_mutex_unlock(&input_lock);
}

/* The pad has its own fields compared, not memcmp'd: padding stays out. */
static int same_pad(const PwWinePad *a,const PwWinePad *b)
{
    return a->buttons==b->buttons && a->left_trigger==b->left_trigger &&
           a->right_trigger==b->right_trigger && a->thumb_lx==b->thumb_lx &&
           a->thumb_ly==b->thumb_ly && a->thumb_rx==b->thumb_rx && a->thumb_ry==b->thumb_ry;
}
/* With lock held; the caller wakes the driver when it returns 1. */
static int store_pad(uint32_t index,const PwWinePad *pad)
{
    PwWinePad *state=&pad_state[index];
    int changed=(pad!=NULL)!=(state->connected!=0);
    if(changed)__atomic_add_fetch(&pad_changes,1,__ATOMIC_RELAXED);
    if(!pad)state->connected=0;
    else if(!state->connected || !same_pad(pad,state)) {
        uint32_t packet=state->packet+1;
        *state=*pad;state->connected=1;
        state->packet=packet?packet:1;   /* 0 is never a packet */
    }
    return changed;
}
static void reset_rumble(uint32_t index)
{
    rumble_left[index]=rumble_right[index]=rumble_changed[index]=0;
    rumble_peak_left[index]=rumble_peak_right[index]=0;
}
int pw_wine_attach_pad(const PwWinePadInfo *info)
{
    static const PwWinePad idle={0};
    int index=-1;
    pthread_mutex_lock(&lock);
    for(uint32_t i=PW_WINE_PADS-1;i>0 && index<0;i--) {
        if(pad_state[i].connected || (pads_attached&(1u<<i)))continue;
        index=(int)i;
        pads_attached|=1u<<i;
        if(info)pad_info[i]=*info;
        else memset(&pad_info[i],0,sizeof(pad_info[i]));
        pad_info[i].flags&=PW_WINE_PAD_INFO_NO_RUMBLE;
        memset(pad_info[i].reserved,0,sizeof(pad_info[i].reserved));
        reset_rumble(i);
        store_pad(i,&idle);
    }
    pthread_mutex_unlock(&lock);
    if(index>=0)wake_driver();
    return index;
}
void pw_wine_set_attached_pad(uint32_t index,const PwWinePad *pad)
{
    if(index>=PW_WINE_PADS || !pad)return;
    pthread_mutex_lock(&lock);
    if(pads_attached&(1u<<index))store_pad(index,pad);
    pthread_mutex_unlock(&lock);
}
void pw_wine_detach_pad(uint32_t index)
{
    int changed=0;
    if(index>=PW_WINE_PADS)return;
    pthread_mutex_lock(&lock);
    if(pads_attached&(1u<<index)) {
        pads_attached&=~(1u<<index);
        memset(&pad_info[index],0,sizeof(pad_info[index]));
        reset_rumble(index);
        changed=store_pad(index,NULL);
    }
    pthread_mutex_unlock(&lock);
    if(changed)wake_driver();
}
int pw_wine_pad_info_at(uint32_t index,PwWinePadInfo *info)
{
    int attached;
    if(!info)return 0;
    memset(info,0,sizeof(*info));
    if(index>=PW_WINE_PADS)return 0;
    pthread_mutex_lock(&lock);
    attached=(pads_attached&(1u<<index))!=0;
    if(attached)*info=pad_info[index];
    pthread_mutex_unlock(&lock);
    return attached;
}
void pw_wine_set_pad_at(uint32_t index,const PwWinePad *pad)
{
    int changed;
    if(index>=PW_WINE_PADS)return;
    pthread_mutex_lock(&lock);
    /* A driver's controller holds this index. */
    if(pads_attached&(1u<<index)){pthread_mutex_unlock(&lock);return;}
    changed=store_pad(index,pad);
    pthread_mutex_unlock(&lock);
    if(changed)wake_driver();   /* the driver tells the game's windows */
}
/* No lock: the driver asks at every ProcessEvents. */
uint32_t pw_wine_pad_changes(void)
{
    return __atomic_load_n(&pad_changes,__ATOMIC_RELAXED);
}
void pw_wine_set_pad(const PwWinePad *pad){pw_wine_set_pad_at(0,pad);}
int pw_wine_pad_at(uint32_t index,PwWinePad *pad)
{
    int connected;
    if(!pad)return 0;
    if(index>=PW_WINE_PADS){memset(pad,0,sizeof(*pad));return 0;}
    pthread_mutex_lock(&lock);
    pads_wanted|=1u<<index;
    connected=pad_state[index].connected!=0;
    if(connected)*pad=pad_state[index];
    else memset(pad,0,sizeof(*pad));
    pthread_mutex_unlock(&lock);
    return connected;
}
int pw_wine_pad(PwWinePad *pad){return pw_wine_pad_at(0,pad);}
void pw_wine_set_pad_extra_at(uint32_t index,const PwWinePadExtra *extra)
{
    PwWinePadExtra next={0};
    if(index>=PW_WINE_PADS)return;
    if(extra) {
        next.buttons=extra->buttons&(PW_WINE_PAD_TOUCHPAD|PW_WINE_PAD_SHARE);
        next.touching=extra->touching!=0;
        next.touch_x=extra->touch_x<PW_WINE_PAD_TOUCH_WIDTH?extra->touch_x:PW_WINE_PAD_TOUCH_WIDTH-1;
        next.touch_y=extra->touch_y<PW_WINE_PAD_TOUCH_HEIGHT?extra->touch_y:PW_WINE_PAD_TOUCH_HEIGHT-1;
    }
    pthread_mutex_lock(&lock);
    pad_extra[index]=next;
    pthread_mutex_unlock(&lock);
}
void pw_wine_set_pad_extra(const PwWinePadExtra *extra){pw_wine_set_pad_extra_at(0,extra);}
void pw_wine_pad_extra_at(uint32_t index,PwWinePadExtra *extra)
{
    if(!extra)return;
    if(index>=PW_WINE_PADS){memset(extra,0,sizeof(*extra));return;}
    pthread_mutex_lock(&lock);
    *extra=pad_extra[index];
    pthread_mutex_unlock(&lock);
}
void pw_wine_pad_extra(PwWinePadExtra *extra){pw_wine_pad_extra_at(0,extra);}
void pw_wine_set_rumble_at(uint32_t index,uint32_t left,uint32_t right)
{
    if(index>=PW_WINE_PADS)return;
    if(left>0xffffu)left=0xffffu;
    if(right>0xffffu)right=0xffffu;
    pthread_mutex_lock(&lock);
    if(left!=rumble_left[index] || right!=rumble_right[index]) {
        rumble_left[index]=left;rumble_right[index]=right;rumble_changed[index]=1;
        if(left>rumble_peak_left[index])rumble_peak_left[index]=left;
        if(right>rumble_peak_right[index])rumble_peak_right[index]=right;
    }
    pthread_mutex_unlock(&lock);
}
void pw_wine_set_rumble(uint32_t left,uint32_t right){pw_wine_set_rumble_at(0,left,right);}
/* With the lock held. */
static int take_rumble(uint32_t index,uint32_t *left,uint32_t *right,uint32_t *peak_left,uint32_t *peak_right)
{
    int changed=(int)rumble_changed[index];
    rumble_changed[index]=0;
    if(left)*left=rumble_left[index];
    if(right)*right=rumble_right[index];
    if(peak_left)*peak_left=rumble_peak_left[index];
    if(peak_right)*peak_right=rumble_peak_right[index];
    rumble_peak_left[index]=rumble_left[index];rumble_peak_right[index]=rumble_right[index];
    return changed;
}
int pw_wine_rumble_peak_at(uint32_t index,uint32_t *left,uint32_t *right,uint32_t *peak_left,uint32_t *peak_right)
{
    int changed;
    if(index>=PW_WINE_PADS)return 0;
    pthread_mutex_lock(&lock);
    changed=take_rumble(index,left,right,peak_left,peak_right);
    pthread_mutex_unlock(&lock);
    return changed;
}
int pw_wine_rumble_peak_owned_at(uint32_t index,int attached,uint32_t *left,uint32_t *right,
                                 uint32_t *peak_left,uint32_t *peak_right)
{
    if(index<PW_WINE_PADS) {
        int changed=0,owned;
        pthread_mutex_lock(&lock);
        owned=((pads_attached>>index)&1u)==(attached!=0);
        if(owned)changed=take_rumble(index,left,right,peak_left,peak_right);
        pthread_mutex_unlock(&lock);
        if(owned)return changed;
    }
    if(left)*left=0;
    if(right)*right=0;
    if(peak_left)*peak_left=0;
    if(peak_right)*peak_right=0;
    return 0;
}
static uint32_t rumble_scale=100;
void pw_wine_set_rumble_scale(uint32_t percent)
{
    __atomic_store_n(&rumble_scale,percent>100?100:percent,__ATOMIC_RELAXED);
}
uint32_t pw_wine_rumble_scale(void){return __atomic_load_n(&rumble_scale,__ATOMIC_RELAXED);}
int pw_wine_rumble_at(uint32_t index,uint32_t *left,uint32_t *right)
{
    return pw_wine_rumble_peak_at(index,left,right,NULL,NULL);
}
int pw_wine_rumble(uint32_t *left,uint32_t *right){return pw_wine_rumble_at(0,left,right);}
int pw_wine_pad_peek(uint32_t index,PwWinePad *pad)
{
    int connected;
    if(!pad)return 0;
    if(index>=PW_WINE_PADS){memset(pad,0,sizeof(*pad));return 0;}
    pthread_mutex_lock(&lock);
    connected=pad_state[index].connected!=0;
    if(connected)*pad=pad_state[index];
    else memset(pad,0,sizeof(*pad));
    pthread_mutex_unlock(&lock);
    return connected;
}
void pw_wine_pads_ask(uint32_t mask)
{
    pthread_mutex_lock(&lock);
    pads_wanted|=mask&((1u<<PW_WINE_PADS)-1u);
    pthread_mutex_unlock(&lock);
}
void pw_wine_pad_notify(void)
{
    __atomic_add_fetch(&pad_changes,1,__ATOMIC_RELAXED);
    wake_driver();
}
uint32_t pw_wine_pads_wanted(void)
{
    uint32_t wanted;
    pthread_mutex_lock(&lock);
    wanted=pads_wanted;
    pthread_mutex_unlock(&lock);
    return wanted;
}

/* No lock: the driver sets it as windows change and the title reads it
 * every tick. */
static int dialog_up;
void pw_wine_set_dialog(int up)
{
    __atomic_store_n(&dialog_up,up!=0,__ATOMIC_RELAXED);
}
int pw_wine_dialog(void)
{
    return __atomic_load_n(&dialog_up,__ATOMIC_RELAXED);
}

void pw_wine_set_menu(const struct pw_title_menu *menu)
{
    struct pw_title_menu next={.version=PW_TITLE_MENU_VERSION};
    if(menu && menu->open) {
        next.open=1;
        next.lines=menu->lines<PW_TITLE_MENU_LINES?menu->lines:PW_TITLE_MENU_LINES;
        next.selected=menu->selected>=0 && (uint32_t)menu->selected<next.lines?menu->selected:-1;
        memcpy(next.title,menu->title,sizeof(next.title));
        next.title[sizeof(next.title)-1]=0;
        for(uint32_t i=0;i<next.lines;i++) {
            memcpy(next.line[i],menu->line[i],sizeof(next.line[i]));
            next.line[i][sizeof(next.line[i])-1]=0;
        }
    }
    pthread_mutex_lock(&lock);
    next.sequence=menu_state.sequence;
    if(memcmp(&next,&menu_state,sizeof(next))) {
        next.sequence=menu_state.sequence+1;
        menu_state=next;
    }
    pthread_mutex_unlock(&lock);
}
void pw_wine_menu(struct pw_title_menu *menu)
{
    if(!menu)return;
    pthread_mutex_lock(&lock);
    *menu=menu_state;
    pthread_mutex_unlock(&lock);
}

void pw_wine_set_notify(PwWineNotify notify,void *context)
{
    pthread_mutex_lock(&lock);
    notify_sink=notify;notify_context=context;
    pthread_mutex_unlock(&lock);
}
int pw_wine_notify(const char *text)
{
    PwWineNotify notify;
    void *context;
    /* Called without the lock, as the display release is: the title's
     * sink talks to the system, and its main thread takes the lock every
     * frame. */
    pthread_mutex_lock(&lock);
    notify=notify_sink;context=notify_context;
    pthread_mutex_unlock(&lock);
    if(!notify || !text)return -1;
    return notify(context,text);
}

/* Closes a question whose deadline passed. Called with the lock held. */
static void invite_expire(uint64_t now_ms)
{
    if(invite_deadline && now_ms>=invite_deadline) {
        invite_deadline=0;invite_answer=PW_TITLE_INVITE_EXPIRED;
    }
}
void pw_wine_set_invite(uint32_t enabled)
{
    pthread_mutex_lock(&lock);
    invite_enabled=enabled!=0;
    if(!invite_enabled){invite_deadline=0;invite_answer=PW_TITLE_INVITE_NONE;invite_generation++;}
    pthread_mutex_unlock(&lock);
}
int pw_wine_invite_ask(uint32_t timeout_ms,uint64_t now_ms)
{
    int status=-1;
    pthread_mutex_lock(&lock);
    if(invite_enabled) {
        invite_deadline=timeout_ms?now_ms+timeout_ms:0;
        invite_answer=PW_TITLE_INVITE_NONE;
        invite_generation++;
        status=0;
    }
    pthread_mutex_unlock(&lock);
    return status;
}
int pw_wine_invite_answer(uint64_t now_ms)
{
    int answer=-1;
    pthread_mutex_lock(&lock);
    if(invite_enabled) {
        invite_expire(now_ms);
        answer=(int)invite_answer;
        invite_answer=PW_TITLE_INVITE_NONE;
    }
    pthread_mutex_unlock(&lock);
    return answer;
}
int pw_wine_invite_pending(uint64_t now_ms,uint64_t *generation)
{
    int pending;
    pthread_mutex_lock(&lock);
    invite_expire(now_ms);
    pending=invite_deadline!=0;
    if(generation)*generation=invite_generation;
    pthread_mutex_unlock(&lock);
    return pending;
}
int pw_wine_invite_accept(uint64_t now_ms,uint64_t generation)
{
    int accepted=0;
    pthread_mutex_lock(&lock);
    invite_expire(now_ms);
    if(invite_deadline && generation==invite_generation) {
        invite_deadline=0;invite_answer=PW_TITLE_INVITE_ACCEPTED;accepted=1;
    }
    pthread_mutex_unlock(&lock);
    return accepted;
}
