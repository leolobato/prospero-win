/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _DEFAULT_SOURCE  /* usleep, CLOCK_THREAD_CPUTIME_ID */
#include "../wine/ps5/pw_wine_sink.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int calls,fail_next;
static uint32_t seen_w,seen_h,seen_stride,first_pixel;
static void *seen_context;

static int sink(void *context,const void *bgra,uint32_t w,uint32_t h,uint32_t stride)
{
    calls++;seen_context=context;seen_w=w;seen_h=h;seen_stride=stride;
    memcpy(&first_pixel,bgra,4);
    if(fail_next){fail_next=0;return -7;}
    return 0;
}

static int release_calls,release_status;
static void *release_seen;
static int release(void *context)
{
    release_calls++;release_seen=context;
    return release_status;
}

/* The title's callback as native/wine64_main.c has it: it asks the main
 * thread to close the video output and waits, a bounded time, until it has.
 * Its main thread keeps posting input and the pad's state meanwhile. */
static int title_request,title_closed,title_calls,title_main_done;
static int title_release(void *context)
{
    (void)context;
    __atomic_add_fetch(&title_calls,1,__ATOMIC_ACQ_REL);
    __atomic_store_n(&title_request,1,__ATOMIC_RELEASE);
    for(int waited=0;waited<2000;waited++) {
        if(__atomic_load_n(&title_closed,__ATOMIC_ACQUIRE))return 0;
        usleep(1000);
    }
    return -1;
}
static uint64_t thread_cpu_ns(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t));
    return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;
}
/* CPU time each thread spent while the release was pending: a thread that
 * spins on the sink (a busy-wait or a trylock loop) uses all of it. */
enum { TITLE_FRAMES=200, BUSY_LIMIT_NS=40000000 };
static uint64_t title_main_cpu_ns;
static void *title_main(void *arg)
{
    uint32_t frame[4*3]={0};
    PwWinePad pad={0},seen;
    PwWineInput e={PW_WINE_INPUT_KEY,0x20,0,0,1},out;
    uint32_t left,right;
    (void)arg;
    while(!__atomic_load_n(&title_request,__ATOMIC_ACQUIRE))sched_yield();
    /* The main loop's frames while the request waits (here 200 of them, a
     * millisecond apart): the pad, keys, rumble, a GDI frame from a Wine
     * thread and the game reading the pad. Each of these waited for the
     * release to give up before the lock was split; none may spin either. */
    const uint64_t cpu=thread_cpu_ns();
    for(int i=0;i<TITLE_FRAMES;i++) {
        pad.buttons=(uint16_t)(0x1000+(i&1));pw_wine_set_pad(&pad);
        assert(pw_wine_pad(&seen) && seen.buttons==pad.buttons);
        assert(!pw_wine_post_input(&e) && pw_wine_next_input(&out) && out.code==0x20);
        (void)pw_wine_rumble(&left,&right);
        assert(pw_wine_present(frame,4,3,16)==0);
        usleep(1000);
    }
    title_main_cpu_ns=thread_cpu_ns()-cpu;
    __atomic_store_n(&title_closed,1,__ATOMIC_RELEASE);
    __atomic_store_n(&title_main_done,1,__ATOMIC_RELEASE);
    return NULL;
}
typedef struct { int status; uint64_t cpu_ns; } DriverRelease;
static void *driver_release(void *arg)
{
    DriverRelease *d=arg;
    const uint64_t cpu=thread_cpu_ns();
    d->status=pw_wine_release_display();
    d->cpu_ns=thread_cpu_ns()-cpu;
    return NULL;
}

/* Vulkan takes the video output once; frames stop reaching the title. Last
 * in main: the release lasts for the process. */
static void test_display_release(void)
{
    uint32_t frame[4*3]={0};
    PwWineSinkStats s;
    int context_tag;

    pw_wine_sink_stats(&s);assert(!s.display_released);
    const int before=calls;
    assert(pw_wine_present(frame,4,3,16)==0 && calls==before+1);
    /* A refusal is returned and changes nothing; the driver may ask again. */
    pw_wine_set_display_release(release,&context_tag);
    release_status=-5;assert(pw_wine_release_display()==-5 && release_calls==1);
    assert(release_seen==&context_tag);
    pw_wine_sink_stats(&s);assert(!s.display_released);
    assert(pw_wine_present(frame,4,3,16)==0 && calls==before+2);
    /* The title's main thread uses the sink while the callback waits for
     * it, and two surfaces asking at once get one release between them. */
    pw_wine_set_display_release(title_release,NULL);
    pthread_t main_thread,drivers[2];
    DriverRelease release_of[2]={{7,0},{7,0}};
    assert(!pthread_create(&main_thread,NULL,title_main,NULL));
    for(int i=0;i<2;i++)assert(!pthread_create(&drivers[i],NULL,driver_release,&release_of[i]));
    for(int i=0;i<2;i++)assert(!pthread_join(drivers[i],NULL));
    assert(!pthread_join(main_thread,NULL));
    assert(release_of[0].status==0 && release_of[1].status==0 && title_calls==1 && title_main_done);
    /* About 200 ms passed; nobody spun through them. The callback polls
     * every millisecond like the title's, the second driver sleeps on the
     * release lock. */
    assert(title_main_cpu_ns<BUSY_LIMIT_NS);
    assert(release_of[0].cpu_ns<BUSY_LIMIT_NS && release_of[1].cpu_ns<BUSY_LIMIT_NS);
    pw_wine_sink_stats(&s);assert(s.display_released);
    /* Frames still reach the title, which shows them while no swapchain
     * presents. */
    assert(pw_wine_present(frame,4,3,16)==0 && calls==before+3+TITLE_FRAMES);
    /* Once released, the title is not asked again. */
    assert(pw_wine_release_display()==0 && title_calls==1 && release_calls==1);
}

static int audio_calls,audio_fail;
static int16_t audio_first,audio_last;
static void *audio_seen;
static int audio_sink(void *context,const int16_t *frames)
{
    audio_calls++;audio_seen=context;
    audio_first=frames[0];audio_last=frames[2*PW_WINE_AUDIO_GRAIN-1];
    return audio_fail?-3:0;
}

static int input_opens,input_reads,input_closes,input_fail_open,input_fail_read;
static void *input_seen;
static int input_open_call(void *context,uint32_t *rate)
{
    input_seen=context;input_opens++;
    if(input_fail_open)return -7;
    *rate=16000;return 0;
}
static int input_read_call(void *context,int16_t *frames)
{
    assert(context==input_seen);input_reads++;
    for(int i=0;i<PW_WINE_AUDIO_INPUT_GRAIN;i++)frames[i]=(int16_t)(i-5);
    return input_fail_read?-9:0;
}
static void input_close_call(void *context){assert(context==input_seen);input_closes++;}

/* The microphone: only while set, open once, reads only while open. */
static void test_audio_input(void)
{
    int tag;
    uint32_t rate=0;
    int16_t grain[PW_WINE_AUDIO_INPUT_GRAIN];
    PwWineSinkStats s;
    const PwWineAudioInput input={input_open_call,input_read_call,input_close_call};
    PwWineAudioInput partial=input;partial.close=NULL;

    assert(!pw_wine_audio_input_available());
    assert(pw_wine_audio_input_open(&rate)==-1 && input_opens==0);
    assert(pw_wine_audio_input_read(grain)==-1 && input_reads==0);
    pw_wine_audio_input_close();
    assert(input_closes==0);
    pw_wine_set_audio_input(&partial,&tag);
    assert(!pw_wine_audio_input_available());

    pw_wine_set_audio_input(&input,&tag);
    assert(pw_wine_audio_input_available());
    assert(pw_wine_audio_input_read(grain)==-1 && input_reads==0);   /* not open yet */
    assert(pw_wine_audio_input_open(NULL)==-1 && input_opens==0);
    input_fail_open=1;
    assert(pw_wine_audio_input_open(&rate)==-7 && input_opens==1 && rate==0);
    assert(pw_wine_audio_input_read(grain)==-1);
    input_fail_open=0;
    assert(pw_wine_audio_input_open(&rate)==0 && rate==16000 && input_seen==&tag);
    assert(pw_wine_audio_input_open(&rate)==-1 && input_opens==2);     /* already open */
    assert(pw_wine_audio_input_read(grain)==0 && grain[0]==-5 && grain[255]==250 && input_reads==1);
    assert(pw_wine_audio_input_read(NULL)==-1 && input_reads==1);
    input_fail_read=1;
    assert(pw_wine_audio_input_read(grain)==-9 && input_reads==2);
    input_fail_read=0;
    pw_wine_sink_stats(&s);
    assert(s.input_grains==1 && s.input_failed==5);
    pw_wine_audio_input_close();
    assert(input_closes==1);
    pw_wine_audio_input_close();
    assert(input_closes==1);
    assert(pw_wine_audio_input_read(grain)==-1);
    /* reopened, then the title takes the microphone away: it is closed */
    assert(pw_wine_audio_input_open(&rate)==0);
    pw_wine_set_audio_input(NULL,NULL);
    assert(input_closes==2 && !pw_wine_audio_input_available());
    assert(pw_wine_audio_input_open(&rate)==-1 && input_opens==3);
}

static void test_audio(void)
{
    int16_t grain[2*PW_WINE_AUDIO_GRAIN];
    PwWineSinkStats s;
    int tag;
    for(int i=0;i<2*PW_WINE_AUDIO_GRAIN;i++)grain[i]=(int16_t)(i-100);

    /* No sink: nothing is available and a grain is dropped. */
    assert(!pw_wine_audio_available());
    assert(pw_wine_audio_output(grain)==-1 && audio_calls==0);
    pw_wine_set_audio_sink(audio_sink,&tag);
    assert(pw_wine_audio_available());
    assert(pw_wine_audio_output(grain)==0 && audio_calls==1);
    assert(audio_seen==&tag && audio_first==-100 && audio_last==2*PW_WINE_AUDIO_GRAIN-101);
    assert(pw_wine_audio_output(NULL)==-1 && audio_calls==1);
    /* The sink's failure is returned and counted. */
    audio_fail=1;assert(pw_wine_audio_output(grain)==-3 && audio_calls==2);audio_fail=0;
    pw_wine_sink_stats(&s);
    assert(s.grains==1 && s.grains_dropped==3);
    /* Audio is counted apart from frames. */
    assert(s.frames==1 && s.frames_dropped==5);
    pw_wine_set_audio_sink(NULL,NULL);
    assert(!pw_wine_audio_available() && pw_wine_audio_output(grain)==-1 && audio_calls==2);
    pw_wine_sink_stats(NULL);
}

static void *poster(void *arg)
{
    (void)arg;
    for(int i=0;i<100;i++) {
        PwWineInput e={PW_WINE_INPUT_MOUSE_MOVE,0,i,i,0};
        while(pw_wine_post_input(&e))sched_yield();
    }
    return NULL;
}

/* The menu snapshot: closed until the title stores one, renumbered only
 * when what a renderer draws changes, clamped and terminated. */
static void test_menu(void)
{
    struct pw_title_menu got,menu;
    memset(&got,0xa5,sizeof(got));
    pw_wine_menu(&got);
    assert(got.version==PW_TITLE_MENU_VERSION && got.sequence==0 && !got.open);
    assert(got.lines==0 && got.selected==0 && !got.title[0] && !got.line[0][0]);
    pw_wine_menu(NULL);                                   /* ignored */

    memset(&menu,0,sizeof(menu));
    menu.open=1;menu.lines=2;menu.selected=1;
    strcpy(menu.title,"Cheats");strcpy(menu.line[0],"Infinite ammo  [on]");strcpy(menu.line[1],"Close");
    strcpy(menu.line[2],"not in use");                    /* beyond lines: dropped */
    menu.version=77;menu.sequence=99;                     /* the sink's own */
    pw_wine_set_menu(&menu);
    pw_wine_menu(&got);
    assert(got.version==PW_TITLE_MENU_VERSION && got.sequence==1 && got.open==1);
    assert(got.lines==2 && got.selected==1 && !strcmp(got.title,"Cheats"));
    assert(!strcmp(got.line[0],"Infinite ammo  [on]") && !strcmp(got.line[1],"Close") && !got.line[2][0]);

    pw_wine_set_menu(&menu);pw_wine_menu(&got);assert(got.sequence==1);   /* unchanged */
    menu.selected=0;pw_wine_set_menu(&menu);pw_wine_menu(&got);
    assert(got.sequence==2 && got.selected==0);

    /* Out-of-range counts are clamped; strings that fill their field are cut. */
    menu.lines=1000;menu.selected=PW_TITLE_MENU_LINES;
    memset(menu.title,'T',sizeof(menu.title));
    memset(menu.line[PW_TITLE_MENU_LINES-1],'L',sizeof(menu.line[0]));
    pw_wine_set_menu(&menu);pw_wine_menu(&got);
    assert(got.sequence==3 && got.lines==PW_TITLE_MENU_LINES && got.selected==-1);
    assert(strlen(got.title)==PW_TITLE_MENU_COLUMNS-1 && got.title[0]=='T');
    assert(strlen(got.line[PW_TITLE_MENU_LINES-1])==PW_TITLE_MENU_COLUMNS-1);
    menu.selected=-5;pw_wine_set_menu(&menu);pw_wine_menu(&got);assert(got.selected==-1 && got.sequence==3);

    /* Closing clears everything but version and sequence, by NULL or open=0. */
    pw_wine_set_menu(NULL);pw_wine_menu(&got);
    assert(got.sequence==4 && !got.open && got.lines==0 && got.selected==0 && !got.title[0] && !got.line[0][0]);
    pw_wine_set_menu(NULL);pw_wine_menu(&got);assert(got.sequence==4);
    pw_wine_set_menu(&menu);menu.open=0;pw_wine_set_menu(&menu);pw_wine_menu(&got);
    assert(got.sequence==6 && !got.open && !got.title[0]);
}

static int notify_calls,notify_status;
static void *notify_seen;
static char notify_text[64];
static int notify(void *context,const char *text)
{
    notify_calls++;notify_seen=context;
    strncpy(notify_text,text,sizeof(notify_text)-1);
    return notify_status;
}

static void test_notify(void)
{
    int marker;
    assert(pw_wine_notify("before") == -1 && !notify_calls);     /* no sink: refused */
    pw_wine_set_notify(notify,&marker);
    assert(pw_wine_notify(NULL) == -1 && !notify_calls);
    assert(pw_wine_notify("Mara invited you") == 0);
    assert(notify_calls == 1 && notify_seen == &marker && !strcmp(notify_text,"Mara invited you"));
    notify_status=1;
    assert(pw_wine_notify("again") == 1 && notify_calls == 2);   /* the sink's result */
    pw_wine_set_notify(NULL,NULL);
    assert(pw_wine_notify("after") == -1 && notify_calls == 2);
}

/* The title's two steps at once: the question pending now, accepted. */
static int invite_accept_now(uint64_t now_ms)
{
    uint64_t generation=0;
    pw_wine_invite_pending(now_ms,&generation);
    return pw_wine_invite_accept(now_ms,generation);
}

static void test_invite(void)
{
    /* Until the title takes questions, every call is refused. */
    assert(pw_wine_invite_ask(15000,1000) == -1 && pw_wine_invite_answer(1000) == -1);
    assert(!pw_wine_invite_pending(1000,NULL) && !invite_accept_now(1000));
    pw_wine_set_invite(1);
    assert(pw_wine_invite_answer(1000) == PW_TITLE_INVITE_NONE);  /* none asked */

    /* Accepted in time: answered once, then nothing. */
    assert(pw_wine_invite_ask(15000,1000) == 0);
    assert(pw_wine_invite_pending(1000,NULL) && pw_wine_invite_pending(15999,NULL));
    assert(pw_wine_invite_answer(2000) == PW_TITLE_INVITE_NONE);  /* still open */
    assert(invite_accept_now(5000) == 1);
    assert(!pw_wine_invite_pending(5000,NULL) && !invite_accept_now(5000));
    assert(pw_wine_invite_answer(5001) == PW_TITLE_INVITE_ACCEPTED);
    assert(pw_wine_invite_answer(5002) == PW_TITLE_INVITE_NONE);

    /* Past the deadline it expires, whoever looks first. */
    assert(pw_wine_invite_ask(100,10000) == 0);
    assert(pw_wine_invite_pending(10099,NULL) && !pw_wine_invite_pending(10100,NULL));
    assert(!invite_accept_now(10100));                       /* too late */
    assert(pw_wine_invite_answer(10200) == PW_TITLE_INVITE_EXPIRED);
    assert(pw_wine_invite_ask(100,20000) == 0);
    assert(pw_wine_invite_answer(20100) == PW_TITLE_INVITE_EXPIRED);
    assert(!pw_wine_invite_pending(20100,NULL));

    /* A new question replaces the open one and an answer not yet read. */
    assert(pw_wine_invite_ask(1000,30000) == 0 && invite_accept_now(30001));
    assert(pw_wine_invite_ask(1000,30002) == 0);
    assert(pw_wine_invite_answer(30003) == PW_TITLE_INVITE_NONE && pw_wine_invite_pending(30003,NULL));

    /* 0 forgets it: nothing pending, nothing to answer. */
    assert(pw_wine_invite_ask(0,30004) == 0);
    assert(!pw_wine_invite_pending(30004,NULL) && !invite_accept_now(30004));
    assert(pw_wine_invite_answer(40000) == PW_TITLE_INVITE_NONE);

    /* A title that stops taking questions forgets the open one. */
    assert(pw_wine_invite_ask(1000,50000) == 0);
    pw_wine_set_invite(0);
    assert(!pw_wine_invite_pending(50001,NULL) && pw_wine_invite_answer(50001) == -1);
    pw_wine_set_invite(1);
    assert(!pw_wine_invite_pending(50002,NULL) && pw_wine_invite_answer(50002) == PW_TITLE_INVITE_NONE);

    /* The title reads the question and accepts it in two steps: a question
     * the game replaced or forgot in between is not accepted. */
    {
        uint64_t first=0,second=0;
        assert(pw_wine_invite_ask(15000,60000) == 0);
        assert(pw_wine_invite_pending(60001,&first));
        assert(pw_wine_invite_ask(15000,60002) == 0);          /* replaced */
        assert(!pw_wine_invite_accept(60003,first));
        assert(pw_wine_invite_pending(60004,&second) && second != first);
        assert(pw_wine_invite_answer(60005) == PW_TITLE_INVITE_NONE);
        assert(pw_wine_invite_accept(60006,second) == 1);
        assert(pw_wine_invite_answer(60007) == PW_TITLE_INVITE_ACCEPTED);
        assert(pw_wine_invite_ask(15000,61000) == 0 && pw_wine_invite_pending(61001,&first));
        assert(pw_wine_invite_ask(0,61002) == 0);              /* forgotten */
        assert(pw_wine_invite_ask(15000,61003) == 0);          /* and asked again */
        assert(!pw_wine_invite_accept(61004,first));
        assert(pw_wine_invite_pending(61005,NULL) && pw_wine_invite_answer(61006) == PW_TITLE_INVITE_NONE);
    }
    pw_wine_set_invite(0);
}

static void test_dialog(void)
{
    /* Nothing up until the driver says so; it says either way, any times. */
    assert(pw_wine_dialog()==0);
    pw_wine_set_dialog(1);
    assert(pw_wine_dialog()==1);
    pw_wine_set_dialog(1);
    assert(pw_wine_dialog()==1);
    pw_wine_set_dialog(0);
    assert(pw_wine_dialog()==0);
    pw_wine_set_dialog(7);
    assert(pw_wine_dialog()==1);
    pw_wine_set_dialog(0);
}

int main(void)
{
    uint32_t frame[4*3];
    for(int i=0;i<12;i++)frame[i]=0xff000000u|(uint32_t)i;
    PwWineSinkStats s;

    /* No sink: dropped, not delivered anywhere. */
    assert(pw_wine_present(frame,4,3,16)==-1);
    pw_wine_sink_stats(&s);assert(s.frames==0 && s.frames_dropped==1);

    int context_tag;
    pw_wine_set_present_sink(sink,&context_tag);
    assert(pw_wine_present(frame,4,3,16)==0 && calls==1);
    assert(seen_context==&context_tag && seen_w==4 && seen_h==3 && seen_stride==16 && first_pixel==0xff000000u);
    /* A stride shorter than a row, empty sizes and NULL pixels are refused. */
    assert(pw_wine_present(frame,4,3,12)==-1 && pw_wine_present(frame,0,3,16)==-1);
    assert(pw_wine_present(NULL,4,3,16)==-1 && calls==1);
    /* The sink's failure is returned and counted. */
    fail_next=1;assert(pw_wine_present(frame,4,3,16)==-7 && calls==2);
    pw_wine_sink_stats(&s);assert(s.frames==1 && s.frames_dropped==5);
    test_audio();
    test_audio_input();

    /* Input is first in, first out, validated, and bounded. */
    PwWineInput e,out;
    assert(!pw_wine_next_input(&out) && !pw_wine_next_input(NULL));
    e=(PwWineInput){PW_WINE_INPUT_KEY,0x0d,0,0,1};assert(!pw_wine_post_input(&e));
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_BUTTON,1,0,0,0};assert(!pw_wine_post_input(&e));
    assert(pw_wine_next_input(&out) && out.type==PW_WINE_INPUT_KEY && out.code==0x0d && out.down==1);
    assert(pw_wine_next_input(&out) && out.type==PW_WINE_INPUT_MOUSE_BUTTON && out.code==1 && !out.down);
    assert(!pw_wine_next_input(&out));
    /* the side buttons, X1 and X2 */
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_BUTTON,3,0,0,1};assert(!pw_wine_post_input(&e));
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_BUTTON,4,0,0,0};assert(!pw_wine_post_input(&e));
    assert(pw_wine_next_input(&out) && out.code==3 && out.down==1);
    assert(pw_wine_next_input(&out) && out.code==4 && !out.down);
    assert(!pw_wine_next_input(&out));
    PwWineInput bad[]={{0,1,0,0,1},{PW_WINE_INPUT_KEY,0,0,0,1},{PW_WINE_INPUT_KEY,256,0,0,1},
                       {PW_WINE_INPUT_KEY,65,0,0,2},{PW_WINE_INPUT_MOUSE_BUTTON,5,0,0,1},{99,0,0,0,0}};
    for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++)assert(pw_wine_post_input(&bad[i])==-1);
    assert(pw_wine_post_input(NULL)==-1);
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_MOVE,0,1,2,0};
    for(int i=0;i<PW_WINE_INPUT_QUEUE;i++)assert(!pw_wine_post_input(&e));
    assert(pw_wine_post_input(&e)==-1);
    for(int i=0;i<PW_WINE_INPUT_QUEUE;i++)assert(pw_wine_next_input(&out) && out.x==1 && out.y==2);
    assert(!pw_wine_next_input(&out));
    pw_wine_sink_stats(&s);
    assert(s.inputs_posted==4+PW_WINE_INPUT_QUEUE && s.inputs_delivered==s.inputs_posted);
    assert(s.inputs_dropped==sizeof(bad)/sizeof(bad[0])+2);

    /* The wake pipe: readable after a post, empty once drained. */
    int fd=pw_wine_input_fd();char drain[64];
    assert(fd>=0 && fd==pw_wine_input_fd());
    while(read(fd,drain,sizeof(drain))>0){}
    assert(read(fd,drain,1)==-1);
    e=(PwWineInput){PW_WINE_INPUT_KEY,0x41,0,0,1};assert(!pw_wine_post_input(&e));
    assert(read(fd,drain,sizeof(drain))==1 && pw_wine_next_input(&out) && out.code==0x41);
    assert(pw_wine_post_input(&bad[0])==-1 && read(fd,drain,1)==-1);  /* refused: no wake */

    /* Wheel-only reports wake the driver and retain both direction and count. */
    for (int ticks=-3; ticks<=3; ticks++) {
        if (!ticks) continue;
        e=(PwWineInput){PW_WINE_INPUT_MOUSE_WHEEL,0,ticks,0,0};
        assert(!pw_wine_post_input(&e));
        assert(read(fd,drain,sizeof(drain))==1);
        assert(pw_wine_next_input(&out) && out.type==PW_WINE_INPUT_MOUSE_WHEEL && out.x==ticks);
    }
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_WHEEL,0,0,0,0};
    assert(pw_wine_post_input(&e)==-1);
    e=(PwWineInput){PW_WINE_INPUT_MOUSE_WHEEL,0,1,0,1};
    assert(pw_wine_post_input(&e)==-1);

    assert(read(fd,drain,1)==-1);  /* invalid wheel reports do not wake */

    /* A producer thread and this consumer: order kept, nothing lost. */
    pthread_t thread;assert(!pthread_create(&thread,NULL,poster,NULL));
    for(int expected=0;expected<100;) if(pw_wine_next_input(&out)) {assert(out.x==expected);expected++;}
    assert(!pthread_join(thread,NULL));

    /* The gamepad: none until the title sets one. */
    PwWinePad pad,got;
    memset(&got,0x5a,sizeof(got));
    assert(!pw_wine_pad(&got) && got.connected==0 && got.packet==0 && got.buttons==0);
    assert(!pw_wine_pad(NULL));
    assert(pw_wine_pad_changes()==0);
    while(read(fd,drain,sizeof(drain))>0){}  /* the producer's wakes */
    pw_wine_set_pad(NULL);assert(pw_wine_pad_changes()==0 && read(fd,drain,1)==-1);  /* still none */
    pad=(PwWinePad){0,77,0x1000,10,255,-32768,32767,0,-1};
    pw_wine_set_pad(&pad);
    assert(pw_wine_pad(&got) && got.connected==1 && got.packet==1);  /* the sink numbers it */
    /* Connecting is a change, and wakes the driver; a new state is not. */
    assert(pw_wine_pad_changes()==1 && read(fd,drain,sizeof(drain))==1);
    assert(got.buttons==0x1000 && got.left_trigger==10 && got.right_trigger==255);
    assert(got.thumb_lx==-32768 && got.thumb_ly==32767 && got.thumb_rx==0 && got.thumb_ry==-1);
    /* The same state keeps its packet; any change takes a new one. */
    pw_wine_set_pad(&pad);assert(pw_wine_pad(&got) && got.packet==1);
    PwWinePad changes[7];
    for(int i=0;i<7;i++)changes[i]=pad;
    changes[0].buttons=0x2000;changes[1].left_trigger=11;changes[2].right_trigger=254;
    changes[3].thumb_lx=1;changes[4].thumb_ly=2;changes[5].thumb_rx=3;changes[6].thumb_ry=4;
    for(uint32_t i=0;i<7;i++) {
        pw_wine_set_pad(&changes[i]);
        assert(pw_wine_pad(&got) && got.packet==2+i);
    }
    assert(pw_wine_pad_changes()==1 && read(fd,drain,1)==-1);
    /* Disconnected: nothing to read; reconnecting is a new packet. Both
     * are changes that wake the driver, a second disconnect is not. */
    pw_wine_set_pad(NULL);
    assert(!pw_wine_pad(&got) && got.connected==0 && got.buttons==0);
    assert(pw_wine_pad_changes()==2 && read(fd,drain,sizeof(drain))==1);
    pw_wine_set_pad(NULL);assert(pw_wine_pad_changes()==2 && read(fd,drain,1)==-1);
    pw_wine_set_pad(&changes[6]);assert(pw_wine_pad(&got) && got.packet==9 && got.thumb_ry==4);
    assert(pw_wine_pad_changes()==3 && read(fd,drain,sizeof(drain))==1);

    /* The extras: zeros until set, kept as set (masked and clamped),
     * cleared by NULL; neither a change of the gamepad nor a wake. */
    PwWinePadExtra extra,extra_got;
    memset(&extra_got,0x5a,sizeof(extra_got));
    pw_wine_pad_extra(&extra_got);
    assert(!extra_got.buttons && !extra_got.touching && !extra_got.touch_x && !extra_got.touch_y);
    pw_wine_pad_extra(NULL);
    extra=(PwWinePadExtra){PW_WINE_PAD_TOUCHPAD|PW_WINE_PAD_SHARE|0x80,7,1919,1079};
    pw_wine_set_pad_extra(&extra);pw_wine_pad_extra(&extra_got);
    assert(extra_got.buttons==(PW_WINE_PAD_TOUCHPAD|PW_WINE_PAD_SHARE) && extra_got.touching==1);
    assert(extra_got.touch_x==1919 && extra_got.touch_y==1079);
    extra=(PwWinePadExtra){PW_WINE_PAD_SHARE,0,5000,2000};
    pw_wine_set_pad_extra(&extra);pw_wine_pad_extra(&extra_got);
    assert(extra_got.buttons==PW_WINE_PAD_SHARE && !extra_got.touching);
    assert(extra_got.touch_x==1919 && extra_got.touch_y==1079);
    assert(pw_wine_pad(&got) && got.packet==9);
    assert(pw_wine_pad_changes()==3 && read(fd,drain,1)==-1);
    pw_wine_set_pad_extra(NULL);pw_wine_pad_extra(&extra_got);
    assert(!extra_got.buttons && !extra_got.touching && !extra_got.touch_x && !extra_got.touch_y);

    /* Rumble: reported once per change, clamped to 16 bits. */
    uint32_t left=1,right=1;
    assert(!pw_wine_rumble(&left,&right) && left==0 && right==0);
    pw_wine_set_rumble(1000,70000);
    assert(pw_wine_rumble(&left,&right)==1 && left==1000 && right==0xffff);
    assert(!pw_wine_rumble(&left,&right) && left==1000 && right==0xffff);
    pw_wine_set_rumble(1000,0xffff);assert(!pw_wine_rumble(NULL,NULL));  /* unchanged */
    pw_wine_set_rumble(0x10000,0);assert(pw_wine_rumble(NULL,&right)==1 && right==0);
    assert(!pw_wine_rumble(&left,NULL) && left==0xffff);

    /* A pulse between two reads: the plain read sees it end, the peak keeps it. */
    {
        uint32_t peak_left,peak_right;
        pw_wine_set_rumble(0,0);(void)pw_wine_rumble(NULL,NULL);
        pw_wine_set_rumble(60000,1000);pw_wine_set_rumble(0,0);
        assert(pw_wine_rumble_peak_at(0,&left,&right,&peak_left,&peak_right)==1);
        assert(left==0 && right==0 && peak_left==60000 && peak_right==1000);
        pw_wine_set_rumble(60000,0);pw_wine_set_rumble(0,0);
        assert(pw_wine_rumble(&left,&right)==1 && left==0 && right==0);
        assert(!pw_wine_rumble_peak_at(0,&left,&right,&peak_left,&peak_right) && !peak_left && !peak_right);
        pw_wine_set_rumble(500,500);
        assert(pw_wine_rumble_peak_at(0,NULL,NULL,&peak_left,&peak_right)==1 && peak_left==500 && peak_right==500);
        assert(!pw_wine_rumble_peak_at(0,NULL,NULL,&peak_left,&peak_right) && peak_left==500);
        pw_wine_set_rumble(0,0);(void)pw_wine_rumble(NULL,NULL);
    }

    /* Controllers 1..3: their own state, packets and rumble; 0 is the pad above. */
    PwWinePad second=pad;second.buttons=0x4000;
    /* Controller 0 was asked about above; the sink notes each index asked for. */
    assert(pw_wine_pads_wanted()==0x1u);
    assert(!pw_wine_pad_at(1,&got) && got.connected==0);
    assert(pw_wine_pads_wanted()==0x3u);
    pw_wine_set_pad_at(1,&second);
    /* Controller 1 coming is a change too, and wakes the driver (patch 0984). */
    assert(pw_wine_pad_changes()==4 && read(fd,drain,sizeof(drain))==1);
    assert(pw_wine_pad_at(1,&got) && got.packet==1 && got.buttons==0x4000);
    assert(pw_wine_pad_at(0,&got) && got.packet==9 && got.thumb_ry==4);
    assert(pw_wine_pads_wanted()==0x3u);
    assert(!pw_wine_pad_at(2,&got) && !pw_wine_pad_at(3,&got));
    assert(pw_wine_pads_wanted()==0xfu);
    pw_wine_set_pad_at(1,NULL);assert(!pw_wine_pad_at(1,&got));
    assert(pw_wine_pad_changes()==5 && read(fd,drain,sizeof(drain))==1);
    assert(pw_wine_pad(&got) && got.packet==9);
    /* Another controller coming or going counts too: a game may look for
     * controllers again only when told. */
    {
        uint32_t changes=pw_wine_pad_changes();
        uint8_t wake_drain[8];
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        PwWinePad held=second;
        pw_wine_set_pad_at(2,NULL);assert(pw_wine_pad_changes()==changes);     /* it was not connected */
        pw_wine_set_pad_at(2,&held);
        assert(pw_wine_pad_changes()==changes+1 && read(fd,wake_drain,sizeof(wake_drain))==1);
        pw_wine_set_pad_at(2,&held);assert(pw_wine_pad_changes()==changes+1);   /* still there */
        pw_wine_set_pad_at(2,NULL);
        assert(pw_wine_pad_changes()==changes+2 && read(fd,wake_drain,sizeof(wake_drain))==1);
        pw_wine_set_pad_at(PW_WINE_PADS,&held);assert(pw_wine_pad_changes()==changes+2);
    }
    /* winebus reads every controller in every game: that is not asking. */
    {
        uint32_t wanted=pw_wine_pads_wanted(),changes=pw_wine_pad_changes();
        uint8_t wake_drain[8];
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        assert(!pw_wine_pad_peek(2,&got) && got.connected==0);
        pw_wine_set_pad_at(2,&second);
        assert(pw_wine_pad_peek(2,&got) && got.buttons==0x4000);
        assert(!pw_wine_pad_peek(PW_WINE_PADS,&got) && !pw_wine_pad_peek(0,NULL));
        assert(pw_wine_pads_wanted()==wanted);
        pw_wine_set_pad_at(2,NULL);
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        changes=pw_wine_pad_changes();
        pw_wine_pad_notify();
        assert(pw_wine_pad_changes()==changes+1 && read(fd,wake_drain,sizeof(wake_drain))==1);
    }
    /* Each controller has its own extras, and an index past the last reads none. */
    {
        PwWinePadExtra two={PW_WINE_PAD_SHARE,1,10,20},got_extra;
        pw_wine_set_pad_extra_at(2,&two);
        pw_wine_pad_extra_at(2,&got_extra);
        assert(got_extra.buttons==PW_WINE_PAD_SHARE && got_extra.touching==1 && got_extra.touch_x==10);
        pw_wine_pad_extra_at(1,&got_extra);
        assert(!got_extra.buttons && !got_extra.touching);
        pw_wine_set_pad_extra_at(PW_WINE_PADS,&two);
        pw_wine_pad_extra_at(PW_WINE_PADS,&got_extra);
        assert(!got_extra.buttons);
        pw_wine_set_pad_extra_at(2,NULL);
    }
    pw_wine_set_rumble_at(3,500,600);
    assert(!pw_wine_rumble(&left,&right) && !pw_wine_rumble_at(1,&left,&right));
    assert(pw_wine_rumble_at(3,&left,&right)==1 && left==500 && right==600);
    /* No controller past the fourth. */
    pw_wine_set_pad_at(PW_WINE_PADS,&second);pw_wine_set_rumble_at(PW_WINE_PADS,1,1);
    assert(!pw_wine_pad_at(PW_WINE_PADS,&got) && got.connected==0);
    assert(pw_wine_pad_changes()==10);
    assert(pw_wine_pads_wanted()==0xfu);
    assert(!pw_wine_rumble_at(PW_WINE_PADS,&left,&right));
    /* A driver's own controllers (a USB Xbox 360 guitar) take the highest
     * free indexes, connected and idle at once, and keep them: the title
     * cannot write over one. Controller 0 is never theirs. */
    {
        uint32_t changes=pw_wine_pad_changes();
        uint8_t wake_drain[8];
        PwWinePadInfo guitar={0x3958,0x1000,7,PW_WINE_PAD_INFO_NO_RUMBLE|0x80,{2,3}},info;
        uint32_t peak_left,peak_right;
        PwWinePad strum=second;strum.buttons=0x1000;strum.thumb_rx=-300;
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        assert(!pw_wine_pad_info_at(3,&info) && !info.vid && !info.subtype && !pw_wine_pad_info_at(3,NULL));
        pw_wine_set_pad_at(1,&second);   /* the title's second user */
        changes=pw_wine_pad_changes();
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        assert(pw_wine_attach_pad(&guitar)==3);
        assert(pw_wine_pad_changes()==changes+1 && read(fd,wake_drain,sizeof(wake_drain))==1);
        assert(pw_wine_pad_peek(3,&got) && got.connected && !got.buttons && !got.thumb_lx);
        assert(pw_wine_pad_info_at(3,&info) && info.vid==0x3958 && info.pid==0x1000 && info.subtype==7 &&
               info.flags==PW_WINE_PAD_INFO_NO_RUMBLE && !info.reserved[0] && !info.reserved[1]);
        /* Its old rumble is not its own. */
        assert(!pw_wine_rumble_at(3,&left,&right) && !left && !right);
        pw_wine_set_attached_pad(3,&strum);
        assert(pw_wine_pad_at(3,&got) && got.buttons==0x1000 && got.thumb_rx==-300);
        pw_wine_set_pad_at(3,NULL);pw_wine_set_pad_at(3,&second);
        assert(pw_wine_pad_peek(3,&got) && got.buttons==0x1000 && pw_wine_pad_changes()==changes+1);
        /* The next takes 2; 1 is the title's user, so a third finds none. */
        assert(pw_wine_attach_pad(NULL)==2 && pw_wine_pad_info_at(2,&info) && !info.subtype);
        assert(pw_wine_attach_pad(&guitar)==-1);
        pw_wine_set_attached_pad(1,&strum);   /* not attached: the title's */
        assert(pw_wine_pad_peek(1,&got) && got.buttons==0x4000);
        assert(!pw_wine_pad_info_at(1,&info) && !pw_wine_pad_info_at(0,&info) && !pw_wine_pad_info_at(PW_WINE_PADS,&info));
        /* The game's rumble reaches the driver's reads. */
        pw_wine_set_rumble_at(3,40000,20000);
        assert(pw_wine_rumble_at(3,&left,&right)==1 && left==40000 && right==20000);
        /* The title's own loop never takes an attached controller's rumble,
         * nor the driver the rumble of the title's user. */
        pw_wine_set_rumble_at(3,0,0);pw_wine_rumble_at(3,&left,&right);
        pw_wine_set_rumble_at(3,30000,0);pw_wine_set_rumble_at(3,1000,0);
        assert(!pw_wine_rumble_peak_owned_at(3,0,&left,&right,&peak_left,&peak_right) &&
               !left && !right && !peak_left && !peak_right);
        assert(pw_wine_rumble_peak_owned_at(3,1,&left,&right,&peak_left,&peak_right)==1 &&
               left==1000 && !right && peak_left==30000);
        pw_wine_set_rumble_at(1,2000,3000);
        assert(!pw_wine_rumble_peak_owned_at(1,1,&left,&right,NULL,NULL) && !left && !right);
        assert(pw_wine_rumble_peak_owned_at(1,0,&left,&right,NULL,NULL)==1 && left==2000 && right==3000);
        assert(!pw_wine_rumble_peak_owned_at(PW_WINE_PADS,0,&left,&right,NULL,NULL) && !left);
        pw_wine_set_rumble_at(1,0,0);pw_wine_rumble_at(1,&left,&right);
        /* The game's Rumble strength, for a driver that sends rumble itself. */
        assert(pw_wine_rumble_scale()==100);
        pw_wine_set_rumble_scale(40);assert(pw_wine_rumble_scale()==40);
        pw_wine_set_rumble_scale(250);assert(pw_wine_rumble_scale()==100);
        /* Detached, the index reads disconnected and is the title's again. */
        changes=pw_wine_pad_changes();
        while(read(fd,wake_drain,sizeof(wake_drain))>0){}
        pw_wine_detach_pad(3);
        assert(!pw_wine_pad_peek(3,&got) && !pw_wine_pad_info_at(3,&info));
        assert(pw_wine_pad_changes()==changes+1 && read(fd,wake_drain,sizeof(wake_drain))==1);
        assert(!pw_wine_rumble_at(3,&left,&right) && !left);
        pw_wine_detach_pad(3);pw_wine_detach_pad(PW_WINE_PADS);
        assert(pw_wine_pad_changes()==changes+1);
        pw_wine_set_attached_pad(3,&strum);assert(!pw_wine_pad_peek(3,&got));
        pw_wine_set_pad_at(3,&second);assert(pw_wine_pad_peek(3,&got) && got.buttons==0x4000);
        pw_wine_set_pad_at(3,NULL);
        pw_wine_detach_pad(2);pw_wine_set_pad_at(1,NULL);
    }
    test_display_release();
    test_menu();
    test_notify();
    test_invite();
    test_dialog();
    return 0;
}
