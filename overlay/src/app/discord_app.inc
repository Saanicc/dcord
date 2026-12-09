// SPDX-License-Identifier: AGPL-3.0-or-later
#include "overlay_buttons.hpp"
#include "../core/hook_diagnostics.hpp"
#include "../../../src/settings_help_lookup.h"
// The Discord call overlay, laid out from the approved mockups (docs/overlay-plan.md,
// .impeccable/mocks/overlay/a-dock.png and c-glance.png; their 1672 px measures x 1.148).
// LIVE pill and trimmed card: tmp/mockups/live-pill-demo.html, at 1920x1080:
//  - the independent LIVE pill: flush in its chosen corner while live and the panel is
//    closed, with broadcast icon, duration, viewers and mic status (shared Tuned preset height).
//  - the talking-only card (C): up to three talkers, avatars, rings, names and bars;
//    no empty card. Its own corner has 31/34 px edge insets. When both share a corner,
//    the card sits 14 px inward from the pill. Bottom cards grow upward.
//  - the call panel (A): holding Options or custom buttons opens it on the right edge: the call and
//    its timer, up to four people (avatar, talking ring and bars, muted marks), the four
//    actions as tiles (Mute, Deafen, Go Live, Leave) and the button hints. D-pad left/right
//    or the stick moves, Cross acts, Circle closes. The game does not get those presses.
//  - the mini settings (mockups i-settings-tabs + h-settings-inline): Options in the panel
//    opens them (Options again, or Circle, goes back). Tabs Voice, Go Live, Overlay, Alerts,
//    Headset (L1/R1); up/down picks a row; Cross flips a toggle or opens a row's choices
//    inline (up/down, Cross picks, Circle closes); left/right moves a slider or the hold
//    time. Changes go to the core as set / bt commands.
//  - the keyboard (our own, over the panel's left): Triangle on the call page opens it for the
//    call's text chat. D-pad or stick moves, Cross types, Square erases, Triangle is a space,
//    L1/R1 move the caret, L2 is Shift (twice: caps lock), R2 sends (send.bin, the core posts
//    it), Circle closes it and keeps the draft. Three pages (lower/upper, symbols).
// - the tabs (mockups d-chat, e-mentions): Call, Chat and Mentions on the panel's top; L1/R1 switch
//   them (not in the settings). Chat defaults to call/app chat; Square chooses a sticky target.
//   Triangle types, D-pad selects/scrolls, R2 jumps latest. Mentions
//   lists recent ones (up/down, Cross reads, Triangle opens its chat). Both come from chat.bin:
//   H<TAB>kind<TAB>channel<TAB>title<TAB>sub<TAB>icon<TAB>unseen<TAB>focus<TAB>rev  (one per feed)
//   M<TAB>id<TAB>avatar<TAB>name<TAB>time<TAB>mine<TAB>text                       (the chat, oldest first)
//   N<TAB>id<TAB>channel<TAB>place<TAB>avatar<TAB>name<TAB>age<TAB>text          (mentions, newest first)
//   B<TAB>id<TAB>text  (R20-16: requested full mention, at most 8191 UTF-8 bytes)
//   P<TAB>offset<TAB>total<TAB>revision and T<TAB>channel<TAB>title<TAB>sub<TAB>readonly (four targets)
//   A<TAB>account_epoch retires transient state on sign-out/account change.
//   H optionally appends send_error then desired destination (digits, or - for none).
//   Commands: read <id> (0 closes), targets <offset>, target <channel> (pins), chat back (Automatic).
//   kind c a channel, d a DM, - no chat; records end in a newline, at most 16 KB.
// Art: app/assets/overlay (overlay/tools/overlay_art.py, sizes shared with this file).
// Avatars: round PNGs the core keeps in the overlay's av/ folder.
//
// The core's line (src/overlay.c), at most 2047 bytes, fields split by '|':
//   3|<state>|<me>|<glance>|<live>|<viewers>|<call>|<timer>|<quality>|<settings>|<headsets>|<people>|<audio>
//   state  c in a call, j joining, - none, x the core quit (nothing opens)
//   me     o mic on, m muted (user or system UMM), d deafened
//   glance 1 show the talking card               live  Go Live's time, "" when off
//   settings  kSettings values, dot-separated; slots 14 overlay_open, 15 overlay_combo appended
//             extra slots ignored; missing slots keep defaults
//   headsets  on~connected addr~addr^name;...
//   people id~avatar~name~flag,...  (talking first; flag t talking, m muted, d deafened, -)
//   audio  out_vid.out_pid.in_vid.in_pid;in:selected:choice.vid.pid~escaped-name,...;out:selected:...
//          optional trailing field; percent-escaped UTF-8 names, at most six options each
//          choice 0 is Automatic (<active device>), at most 39 UTF-8 bytes including closing parenthesis
//          legacy vid.pid prefixes remain readable
// The worker is built without the C++ library: plain buffers only.

#include <atomic>
#include <cstdio>
#include <cstring>
#include "live_pill.hpp"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef LIVE_PILL_DIR
#define LIVE_PILL_DIR "/user/data/dcord/overlay/pill"
#endif
#ifndef OVERLAY_BUILD
#define OVERLAY_BUILD 0ULL // Host tests/previews; workers supply the source hash.
#endif

namespace oui { namespace app {

namespace {

constexpr const char* kArt="/user/data/dcord/overlay/art/";
constexpr const char* kAvatars="/user/data/dcord/overlay/av/";

const Color kWhite{1,1,1,1};
const Color kText{0.93f,0.94f,0.96f,1};
const Color kDim{0.62f,0.65f,0.70f,1};
const Color kCoral{1.0f,0.478f,0.349f,1};
const Color kOnline{61.0f/255,220.0f/255,132.0f/255,1}; // App online token (#3ddc84).
const Color kLeaveInk{1.0f,0.42f,0.37f,1};

// GamePadButtons bits, read on 13.00 (worker.log "PAD down=", 2026-11-02/03).
constexpr std::uint32_t kLeft=0x1,kUp=0x2,kRight=0x4,kDown=0x8,kCircle=0x40,kCross=0x80,kOptionsButton=0x100,
                        kL1=0x400,kR1=0x800,kTriangle=0x20,kSquare=0x10,
                        kL2=0x1000,kR2=0x2000,kL3=0x4000,kR3=0x8000,kTouchpad=0x40000; // PSM enum; only Cross/L3/R3 calibration-proven
constexpr float kStickMove=0.6f,kStickRest=0.3f;

// A: the panel.
constexpr float kDockX=1324,kDockY=34,kDockW=568,kDockH=1002;
constexpr float kRowX=1347,kRowW=519,kRowH=132,kRowY=184,kRowStep=143,kAvatar=106;
constexpr float kTileW=122,kTileH=140,kTileStep=132;
constexpr int kRows=4,kTiles=4;
// C: the talking card.
constexpr float kCardX=1574,kCardY=34,kCardW=315,kCardPadding=28;
constexpr int kTalkRows=3;

// The mini settings, in the core line's order (src/overlay.c compose). Values index names
// (or, with no names, show value*scale with a unit).
struct Setting { const char* title; const char* key; int min,max; const char* const* names; int scale; const char* unit; };
constexpr const char* kQualities[]={"720p \xc2\xb7 30 fps","720p \xc2\xb7 60 fps","1080p \xc2\xb7 30 fps","1080p \xc2\xb7 60 fps"};
constexpr const char* kCardModes[]={"Off","When talking","Always"};
constexpr const char* kCorners[]={"Top left","Top right","Bottom left","Bottom right"};
constexpr const char* kPlaces[]={"Top right","Top left","Bottom right","Bottom left","Middle right","Middle left"};
constexpr const char* kOpenModes[]={"Hold Options","Custom buttons"};
constexpr const char* kOnOff[]={"Off","On"};
constexpr const char* kServer[]={"Off","Follow server","All messages"};
constexpr const char* kQuiet[]={"Off","22:00 \xe2\x80\x93 07:00","23:00 \xe2\x80\x93 08:00","00:00 \xe2\x80\x93 08:00","21:00 \xe2\x80\x93 06:00"};
// Low latency: hands-free in calls (less delay, phone-quality sound).
constexpr const char* kCallModes[]={"High quality","Low latency"};
// parked: no Go Live method row; restore only with core backend/prefs gates.
// Wire slots remain unchanged (src/overlay.c keys).
constexpr Setting kSettings[]={
    {"Stream quality","golive_quality",0,3,kQualities,0,nullptr},
    {"Mic volume","mic_gain",0,10,nullptr,20,"%"},
    {"Call volume","call_volume",0,10,nullptr,20,"%"},
    {"Speaker card","overlay_glance",0,2,kCardModes,0,nullptr},
    {"Position","overlay_pos",0,5,kPlaces,0,nullptr}, // legacy wire slot; no longer shown
    {"Button hold time","overlay_hold",0,12,nullptr,0,"s"}, // 0.3 s + tenths
    {"DMs and mentions","notify_dm",0,1,kOnOff,0,nullptr},
    {"Server messages","notify_server",0,2,kServer,0,nullptr},
    {"Alerts while gaming","notify_system",0,1,kOnOff,0,nullptr},
    {"Quiet hours","quiet_hours",0,4,kQuiet,0,nullptr},
    {"Call quality","bt_handsfree",0,1,kCallModes,0,nullptr},
    {"Badge position","overlay_pill_corner",0,3,kCorners,0,nullptr},
    {"Card position","overlay_card_corner",0,3,kCorners,0,nullptr},
    {"Headset volume","headset_volume",0,10,nullptr,10,"%"},
    {"Overlay button","overlay_open",0,1,kOpenModes,0,nullptr},
    {"Custom buttons","overlay_combo",0,1048575,nullptr,0,""},
};
constexpr int kSettingCount=int(sizeof kSettings/sizeof *kSettings);
constexpr int kInput=-3,kOutput=-4; // dynamic call devices, sharing the choice widgets
constexpr int kHeadset=-1;   // the headset row: the paired headsets and Disconnect
constexpr int kBluetooth=-2; // Bluetooth on or off (the adapter)
constexpr int kPillCorner=11,kCardCorner=12;
constexpr int kHeadsetVolume=13,kOpenMode=14,kOpenCombo=15,kSetButtons=-5;
constexpr int kCallMode=10;  // Other headsets always use hands-free in calls.
// Tab widths include at least 12 px beyond help_width(name,18); rows are kSettings indexes.
struct Tab { const char* name; float w; int rows[6]; int count; };
constexpr Tab kTabs[]={
    {"Voice",70,{1,2,kHeadsetVolume,kInput,kOutput},5},
    {"Go Live",88,{0},1},
    {"Overlay",96,{kOpenMode,kSetButtons,5,3,kCardCorner,kPillCorner},6},
    // Keep the short Alerts title so all five tabs and L1/R1 fit the strip.
    {"Alerts",82,{6,7,8,9},4},
    {"Headset",102,{kCallMode},1},
};
constexpr int kTabCount=int(sizeof kTabs/sizeof *kTabs),kSettingRows=6,kOptions=6,kSliders=3;
constexpr float kTabGap=4,kTabY=150,kItemY=214,kItemH=62,kItemStep=70,kOptionH=48;
enum class Kind{choice,toggle,slider,stepper,action};
Kind kind_of(int s){
    if(s==kSetButtons)return Kind::action;
    if(s==kBluetooth)return Kind::toggle;
    if(s==kHeadset||s==kInput||s==kOutput)return Kind::choice;
    const Setting& set=kSettings[s];
    if(set.names==kOnOff)return Kind::toggle;
    if(set.names)return Kind::choice;
    return set.unit[0]=='s'?Kind::stepper:Kind::slider;
}

struct Person { char id[24]; char avatar[64]; char name[64]; char flag; };
// The chat feed (chat.bin).
constexpr int kMsgMax=20,kMenMax=10;
struct Msg { char id[24],avatar[64],name[40],time[12],text[140]; bool mine; };
struct Men { char id[24],chan[24],place[80],avatar[64],name[40],age[8],text[140]; };
struct Target { char chan[24],title[72],sub[72];bool readonly; }; // R20-17
struct Chat {
    char kind='-',chan[24]="",title[72]="",sub[72]="",icon[64]="",focus[24]="";
    char target[24]="";int revision=0,account_epoch=0;
    char send_error[96]="";
    char reader_id[24]="",reader_text[8192]=""; // R20-16: one requested full mention
    Target targets[4];int ntargets=0,target_offset=0,target_total=0,target_rev=0;bool targets_loaded=false; // R20-17
    int unseen=0;
    Msg msgs[kMsgMax]; int n=0;
    Men men[kMenMax]; int nmen=0;
};
struct AudioOption { int choice=0,vid=0,pid=0; char name[40]="Automatic"; };
struct AudioList { int count=1,selected=0; AudioOption options[kOptions]; };
struct State {
    char state='-', me='o';
    bool glance=false;
    char live[16]="", call[64]="", timer[16]="", quality[32]="";
    int viewers=0;
    int set[kSettingCount]={0,5,5,1,0,3,1,1,1,0,0,1,1,10,0,0};
    bool bt_on=false,airpods=false; // airpods: Call mode applies (others are hands-free in calls)
    char connected[18]="";
    char dev_addr[4][18]={}, dev_name[4][40]={};
    int devices=0;
    AudioList audio[2]={{2,0,{{0,0,0,"Automatic"},{1,0,0,"TV / Controller"}}},
                        {2,0,{{0,0,0,"Automatic"},{1,0,0,"TV / Controller"}}}};
    int audio_vid[2]{},audio_pid[2]{}; bool audio_wire=false;
    Person people[8];
    int count=0;
};

State st;
Chat chat;
// A change the core has not confirmed yet wins over its lines for a moment (fast slider
// presses otherwise step back to a value from a line already on its way).
struct Pending { int value=0; std::uint64_t until=0; };
Pending pending[kSettingCount+1]; // the last: Bluetooth on/off
struct AudioPick { bool active=false; int direction=0; AudioOption device; std::uint64_t next=0,until=0; } audio_pick;
std::uint64_t frame_now=0;
std::uint64_t alive_at=0; char seen[2048]=""; // the last line without its beat
// the frame of the core's last line: it changes every second (the beat)
constexpr std::uint64_t kStaleFrames=60*10; // 10 s without one: the core crashed or was killed
constexpr std::uint64_t kPendingFrames=90; // 1.5 s at 60 fps
bool open=false;
int focus=0;      // the focused tile
bool settings_help=false;
bool settings=false; // the panel shows the mini settings
int tab=0,row=0;  // the settings' open tab and focused row
bool recording=false,record_release=false;
ButtonRecorder recorder;
int combo_save=0,recorded_combo=0; // 1 waiting for mask echo, 2 waiting for mode echo
std::uint64_t combo_next=0,combo_deadline=0;
const char* combo_status="";
void* combo_note[8]={};
bool expanded=false; // the focused row's choices are open
int option=0;     // the focused choice
int stick=0;      // the stick's last direction: -1 left, 1 right, 0 at rest
int page=0;       // the tab: 0 Call, 1 Chat, 2 Mentions
constexpr int kPages=3,kMsgRows=4;
int msg_sel=-1; // R20-18: selected message index, reconciled by ID
int scroll=0;     // Chat: how many messages newer than the last row shown
int men_sel=0,men_top=0; char men_id[24]=""; // Mentions: the selected one (kept by id) and the first row shown
bool picker=false,picker_wait=false,picker_failed=false;
std::uint64_t picker_retry_at=0,picker_deadline=0;
bool pend_auto=false;int pend_auto_rev=0;
bool latest_pending=false;int latest_revision=0; // explicit target choices follow latest through stale feeds
int target_sel=0,target_want=0,picker_rev=0; // R20-17
// R20-16: reader state is separate from list selection.
bool men_reader=false,reader_failed=false;
std::uint64_t reader_deadline=0,reader_retry_at=0;
int reader_scroll=0,reader_lines=0;
int reader_starts[1024]{};
char last_focus[24]="";
char pend_chan[24]="",pend_title[80]="",pend_sub[80]=""; // Open chat asked for: the Chat tab waits for it

// The panel.
char timer_shown[16]="\x01"; // the timer's text now
// The timer's box is as wide as the widest text of its format ("8:88", "88:88", "8:88:88"),
// measured on a transparent probe once per format: right-aligned in it, the digits' right
// edge and the clock never move as the seconds change (proportional digits made them jump).
void* timer_probe=nullptr; int probe_wait=0; float timer_w=0;
void* dock=nullptr; void* dock_mid=nullptr; void* dock_end=nullptr; void* title=nullptr; void* clock=nullptr; void* timer=nullptr;
void* row_bg[kRows]={}; void* row_avatar[kRows]={}; void* row_ring[kRows]={}; void* row_name[kRows]={};
void* row_icon[kRows]={};
void* tile[kTiles]={}; void* tile_icon[kTiles]={}; void* tile_label[kTiles]={}; void* tile_sub=nullptr;
void* tile_focus=nullptr; void* rule=nullptr;
void* hint_icon[4]={}; void* hint_text[4]={};
// The tabs, and Chat/Mentions: the four rows are shared (never both at once).
void* tabs_bg=nullptr; void* tab_on=nullptr; void* page_word[kPages]={}; void* tab_badge=nullptr; void* tab_count=nullptr;
void* head_icon=nullptr; void* head_title=nullptr; void* head_sub=nullptr;
struct MsgRow { void *bg,*avatar,*name,*time,*text,*chip,*loc; } mrow[kMsgRows]={};
void* men_focus=nullptr; void* in_field=nullptr; void* in_text=nullptr; void* in_kb=nullptr;
void* chat_position=nullptr; // R20-18
void* empty_text=nullptr;
void* reader_line[5]={};void* reader_hint=nullptr; // R20-16
int rows_layout=0; bool row_mine[kMsgRows]={}; int strip_page=-1,title_mode=1;
// A tab switch: the page's content is set at once but shown a frame later (PUI trims and lays
// text out lazily: a fast switch drew the new text in the old layout, past the panel), and the
// tab highlight slides over (ease-out, 8 frames).
int reveal=0;           // frames until the new page's content shows
float pill_x=-1,pill_from=0; int slide_t=99; // the highlight's x now, where the slide began, its frame
constexpr int kSlide=8;
// The talking card.
void* card=nullptr;
// LIVE pill: the lab's Tuned model, raster and layout. No sliced background art.
namespace pill=pill_lab;
void *live_background=nullptr,*live_icon=nullptr,*live_time=nullptr,*live_eye=nullptr,*live_count=nullptr,*live_mic=nullptr;
void *live_time_probes[10]{},*live_count_probes[10]{};
int live_time_len=0,live_count_len=0,live_probe_wait=0;
float live_time_w=0,live_count_w=0;
int live_ready_corner=-1;float live_ready_width=-1;
int live_req_corner=-1;float live_req_width=-1;
bool live_background_ready=false,live_io_in_flight=false;
std::uint64_t live_retry_at=0,live_retry_delay=60;
constexpr std::uint64_t kLiveRetryMin=60,kLiveRetryMax=960;
char live_image_path[200]{};
// Bounded single-slot SPSC handoff for LIVE pill PNG generation (UI thread never writes files).
struct LiveRasterReq {
    std::uint64_t gen=0;
    int corner=0,width_half=0;
    float width=0;
    pill::Shape shape{};
};
struct LiveRasterRes {
    std::uint64_t gen=0;
    int corner=0;
    float width=0;
    bool ok=false;
    char path[200]{};
};
std::atomic<int> live_io_state{0}; // 0 idle (UI owns), 1 queued (worker owns), 2 done (UI owns)
LiveRasterReq live_io_req{};
LiveRasterRes live_io_res{};
std::uint64_t live_want_gen=0;
bool live_want_pending=false;
LiveRasterReq live_want_req{};
void* talk_avatar[kTalkRows]={}; void* talk_ring[kTalkRows]={}; void* talk_name[kTalkRows]={};
void* talk_bars[kTalkRows]={};
// The mini settings.
void* tab_pill[kTabCount]={}; void* tab_word[kTabCount]={}; void* chip_l1=nullptr; void* chip_r1=nullptr;
void* set_bg[kSettingRows]={}; void* set_name[kSettingRows]={}; void* set_value[kSettingRows]={};
void* set_chevron[kSettingRows]={}; void* set_toggle[kSettingRows]={};
void* slider_track[kSliders]={}; void* slider_fill[kSliders]={}; void* slider_knob[kSliders]={};
void* set_focus=nullptr; void* drop_bg=nullptr; void* drop_on=nullptr; void* drop_check=nullptr;
void* drop_word[kOptions]={};
void* nitro_note[2]={}; // under Quality's choices: above 720p · 30 fps is Nitro's

const char* const kCommands[kTiles]={"mute","deafen","golive","leave"};

// Copies the next field (up to stop) of *p into out and moves *p past it.
void field(const char** p,char* out,std::size_t cap,char stop='|'){
    const char* end=std::strchr(*p,stop);
    std::size_t n=end?std::size_t(end-*p):std::strlen(*p);
    if(cap){
        const std::size_t copy=n<cap-1?n:cap-1;
        std::memcpy(out,*p,copy);
        out[copy]=0;
    }
    *p+=end?n+1:n;
}

void path(char* out,std::size_t cap,const char* dir,const char* name){
    std::snprintf(out,cap,"%s%s.png",dir,name);
    if(std::strcmp(dir,kArt)==0){
        struct stat st{};
        FILE* f=::stat(out,&st)==0&&S_ISREG(st.st_mode)&&st.st_size>0?std::fopen(out,"rb"):nullptr;
        if(f)std::fclose(f);
        else std::snprintf(out,cap,"/user/data/homebrew/PPSA99072/assets/overlay/%s.png",name);
    }
}

void* image(Builder& b,const Rect& r,const char* art){
    char p[160];path(p,sizeof p,kArt,art);
    return b.add_image(r,p);
}
void art(Builder& b,void* w,const char* name){char p[160];path(p,sizeof p,kArt,name);b.set_image(w,p);}

void* label(Builder& b,const Rect& r,float size,int weight,const Color& c,int align=0,const char* text=""){
    void* l=b.add_label(nullptr,r,text);
    if(l)b.set_text_style(l,size,weight,c,align);
    return l;
}

void show(Builder& b,void* w,bool on){if(w)b.set_visible(w,on);}

int hex_digit(char c){return c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:c>='a'&&c<='f'?c-'a'+10:-1;}
bool audio_name(const char* from,char* out,std::size_t cap){
    if(!cap)return false;
    std::size_t n=0;
    while(*from){
        unsigned char c=*from++;
        if(c=='%'){
            if(!from[0]||!from[1]||hex_digit(from[0])<0||hex_digit(from[1])<0)return false;
            c=unsigned(hex_digit(from[0])*16+hex_digit(from[1]));from+=2;}
        if(n+1>=cap)return false;
        out[n++]=c>=0x20?char(c):' ';
    }
    out[n]=0;
    // A line can end after a complete escape but in the middle of a UTF-8 character.
    for(std::size_t i=0;i<n;++i){
        unsigned c=static_cast<unsigned char>(out[i]);
        if(c<0x80)continue;
        const int extra=c>=0xc2&&c<=0xdf?1:c>=0xe0&&c<=0xef?2:c>=0xf0&&c<=0xf4?3:0;
        if(!extra||i+extra>=n)return false;
        unsigned point=c&((1u<<(6-extra))-1);
        for(int j=0;j<extra;++j){
            c=static_cast<unsigned char>(out[++i]);
            if((c&0xc0)!=0x80)return false;
            point=(point<<6)|(c&0x3f);
        }
        if(point<(extra==1?0x80u:extra==2?0x800u:0x10000u)||point>0x10ffff||
           (point>=0xd800&&point<=0xdfff))return false;
    }
    return n!=0;
}

// Strict decimal tokens: no scanf overflow, signs, suffixes or missing separators.
bool audio_number(const char*& p,const char* end,int max,char stop,int& value){
    value=0;
    const char* start=p;
    while(p<end&&*p>='0'&&*p<='9'){
        const int digit=*p++-'0';
        if(value>max/10||(value==max/10&&digit>max%10))return false;
        value=value*10+digit;
    }
    if(p==start)return false;
    if(stop)return p<end&&*p++==stop;
    return p==end;
}

void parse_audio(const char* text,State& s){
    const char* p=text;
    const char* end=std::strchr(p,';');if(!end)end=p+std::strlen(p);
    int vid,pid;
    if(!audio_number(p,end,65535,'.',vid))return;
    const char* split=static_cast<const char*>(std::memchr(p,'.',std::size_t(end-p)));
    if(!audio_number(p,split?split:end,65535,0,pid))return;
    s.audio_vid[1]=vid;s.audio_pid[1]=pid;
    if(split){
        p=split+1;
        if(!audio_number(p,end,65535,'.',vid)||!audio_number(p,end,65535,0,pid))return;
    }
    s.audio_vid[0]=vid;s.audio_pid[0]=pid;
    s.audio_wire=true;
    p=*end?end+1:end;
    while(*p){
        const char* part=p;
        end=std::strchr(p,';');if(!end)end=p+std::strlen(p);
        p=*end?end+1:end;
        const int dir=end-part>=3&&!std::strncmp(part,"in:",3)?0:end-part>=4&&!std::strncmp(part,"out:",4)?1:-1;
        if(dir<0)continue;
        const char* q=part+(dir?4:3);
        const char* colon=static_cast<const char*>(std::memchr(q,':',std::size_t(end-q)));
        if(!colon)continue;
        int selected;
        if(!audio_number(q,colon,2147483647,0,selected))selected=-1;
        q=colon+1;
        AudioList next;next.count=0;
        int index=0;
        while(q<end&&index<kOptions){
            const char* entry=q;
            const char* last=static_cast<const char*>(std::memchr(q,',',std::size_t(end-q)));
            if(!last)last=end;
            q=last<end?last+1:last;
            const int original=index++;
            AudioOption d;
            if(!audio_number(entry,last,4,'.',d.choice)||
               !audio_number(entry,last,65535,'.',d.vid)||!audio_number(entry,last,65535,'~',d.pid)||
               last-entry>=128)continue;
            char name[128];std::memcpy(name,entry,std::size_t(last-entry));name[last-entry]=0;
            if(!audio_name(name,d.name,sizeof d.name))continue;
            if(d.choice==0 && !std::strcmp(d.name,"Default"))d=AudioOption{}; // Legacy core.
            if(original==selected)next.selected=next.count;
            next.options[next.count++]=d;
        }
        if(next.count&&next.options[0].choice==0){
            s.audio[dir]=next;
        }
    }
}

}  // namespace

// Reads a core line into s; false when it is not one.
bool parse(const char* line,State& s){
    if(!line||std::strncmp(line,"3|",2))return false;
    s=State{};
    const char* p=line+2;
    char f[64];
    field(&p,f,sizeof f);s.state=f[0]?f[0]:'-';
    field(&p,f,sizeof f);s.me=f[0]?f[0]:'o';
    field(&p,f,sizeof f);s.glance=f[0]=='1';
    field(&p,s.live,sizeof s.live);
    field(&p,f,sizeof f);std::sscanf(f,"%d",&s.viewers);
    field(&p,s.call,sizeof s.call);
    field(&p,s.timer,sizeof s.timer);
    field(&p,s.quality,sizeof s.quality);
    char values[128];field(&p,values,sizeof values);
    const char* v=values;
    for(int i=0;i<kSettingCount&&*v;i++){
        char one[16];field(&v,one,sizeof one,'.');
        int parsed=s.set[i];
        if(std::sscanf(one,"%d",&parsed)==1){
            const Setting& set=kSettings[i];
            s.set[i]=parsed<set.min?set.min:parsed>set.max?set.max:parsed;
        }
    }
    char bt[400];field(&p,bt,sizeof bt);
    const char* q=bt;
    field(&q,f,sizeof f,'~');s.bt_on=f[0]=='1'||f[0]=='2';s.airpods=f[0]=='2';
    field(&q,s.connected,sizeof s.connected,'~');
    while(*q&&s.devices<4){
        char one[64];field(&q,one,sizeof one,';');
        const char* d=one;
        field(&d,s.dev_addr[s.devices],sizeof s.dev_addr[0],'^');
        field(&d,s.dev_name[s.devices],sizeof s.dev_name[0],'^');
        ++s.devices;}
    char people[1600];field(&p,people,sizeof people);
    const char* members=people;
    while(*members&&s.count<8){
        char one[200];field(&members,one,sizeof one,',');
        const char* q=one;Person& who=s.people[s.count++];
        field(&q,who.id,sizeof who.id,'~');
        field(&q,who.avatar,sizeof who.avatar,'~');
        field(&q,who.name,sizeof who.name,'~');
        who.flag=*q?*q:'-';
    }
    char audio[1440];field(&p,audio,sizeof audio);
    parse_audio(audio,s);
    return true;
}

bool decimal_id(const char* id){
    if(!*id)return false;
    for(;*id;++id)if(*id<'0'||*id>'9')return false;
    return true;
}

// Extension fields must fit completely; never turn a truncated ID into another target.
bool wire_field(const char*& p,char* out,std::size_t cap,bool last=false){
    const char* end=std::strchr(p,'\t');
    if(last&&end)return false;
    const std::size_t n=end?std::size_t(end-p):std::strlen(p);
    if(n>=cap||(!last&&!end))return false;
    std::memcpy(out,p,n);out[n]=0;p+=n+(end?1:0);return true;
}

// Reads a chat feed into c; false (c untouched) when it is not one. Too-long fields are cut,
// records past the limits and unknown ones are skipped.
bool parse_chat(const char* feed,Chat& c){
    if(!feed||std::strncmp(feed,"H\t",2))return false;
    static Chat next; // bounded feed state, off callback stack
    next.ntargets=next.target_offset=next.target_total=next.target_rev=0;next.targets_loaded=false; // R20-17
    next.reader_id[0]=next.reader_text[0]=next.target[0]=0;next.revision=next.account_epoch=0;
    next.n=next.nmen=0;next.kind='-';next.chan[0]=next.title[0]=next.sub[0]=next.icon[0]=next.focus[0]=0;next.unseen=0;next.send_error[0]=0;
    bool header=false;
    const char* p=feed;
    while(*p){
        const char* nl=std::strchr(p,'\n');
        std::size_t len=nl?std::size_t(nl-p):std::strlen(p);
        static char one[8448]; // R20-16: bounded full-text record, off callback stack
        const std::size_t copy=len<sizeof one-1?len:sizeof one-1;
        std::memcpy(one,p,copy);
        one[copy]=0;
        p+=nl?len+1:len;
        if(len<2||one[1]!='\t')continue;
        if((one[0]=='B'||one[0]=='P'||one[0]=='T'||one[0]=='A')&&len>=sizeof one)continue;
        const char* q=one+2;
        char f[32];
        if(one[0]=='H'&&!header){
            header=true;
            field(&q,f,sizeof f,'\t');next.kind=f[0]=='c'||f[0]=='d'?f[0]:'-';
            field(&q,next.chan,sizeof next.chan,'\t');
            field(&q,next.title,sizeof next.title,'\t');
            field(&q,next.sub,sizeof next.sub,'\t');
            field(&q,next.icon,sizeof next.icon,'\t');
            field(&q,f,sizeof f,'\t');if(std::sscanf(f,"%d",&next.unseen)!=1||next.unseen<0)next.unseen=0;
            field(&q,next.focus,sizeof next.focus,'\t');
            field(&q,f,sizeof f,'\t'); // revision (older headers may omit it)
            const char* revision=f;int rev=0;
            if(audio_number(revision,f+std::strlen(f),2147483647,0,rev))next.revision=rev;
            field(&q,next.send_error,sizeof next.send_error,'\t');
            char target[24];
            if(wire_field(q,target,sizeof target,true)&&(decimal_id(target)||!std::strcmp(target,"-")))
                std::snprintf(next.target,sizeof next.target,"%s",target);
        }else if(one[0]=='A'){
            int epoch=0;
            if(audio_number(q,q+std::strlen(q),2147483647,0,epoch)&&epoch>0)next.account_epoch=epoch;
        }else if(one[0]=='P'&&!next.targets_loaded){ // complete, aligned page plus fresh revision
            int offset=0,total=0,revision=0;const char* end=q+std::strlen(q);
            if(audio_number(q,end,100000,'\t',offset)&&audio_number(q,end,100000,'\t',total)&&
               audio_number(q,end,2147483647,0,revision)&&revision>0&&offset%4==0&&
               (total?offset<total:offset==0)){
                next.target_offset=offset;next.target_total=total;next.target_rev=revision;next.targets_loaded=true;
            }
        }else if(one[0]=='T'&&next.targets_loaded&&next.ntargets<4&&
                 next.ntargets<next.target_total-next.target_offset){
            Target t{};char flag[2];
            if(wire_field(q,t.chan,sizeof t.chan)&&decimal_id(t.chan)&&
               wire_field(q,t.title,sizeof t.title)&&t.title[0]&&wire_field(q,t.sub,sizeof t.sub)&&
               wire_field(q,flag,sizeof flag,true)&&(flag[0]=='0'||flag[0]=='1')){
                t.readonly=flag[0]=='1';next.targets[next.ntargets++]=t;
            }
        }else if(one[0]=='B'&&!next.reader_id[0]){
            char id[24];
            if(wire_field(q,id,sizeof id)&&decimal_id(id)&&std::strlen(q)<sizeof next.reader_text&&
               !std::strchr(q,'\t')){
                std::snprintf(next.reader_id,sizeof next.reader_id,"%s",id);
                std::memcpy(next.reader_text,q,std::strlen(q)+1);
            }
        }else if(one[0]=='M'&&next.n<kMsgMax){
            Msg& m=next.msgs[next.n++];
            field(&q,m.id,sizeof m.id,'\t');field(&q,m.avatar,sizeof m.avatar,'\t');
            field(&q,m.name,sizeof m.name,'\t');field(&q,m.time,sizeof m.time,'\t');
            field(&q,f,sizeof f,'\t');m.mine=f[0]=='1';
            field(&q,m.text,sizeof m.text,'\t');
        }else if(one[0]=='N'&&next.nmen<kMenMax){
            Men& m=next.men[next.nmen++];
            field(&q,m.id,sizeof m.id,'\t');field(&q,m.chan,sizeof m.chan,'\t');
            field(&q,m.place,sizeof m.place,'\t');field(&q,m.avatar,sizeof m.avatar,'\t');
            field(&q,m.name,sizeof m.name,'\t');field(&q,m.age,sizeof m.age,'\t');
            field(&q,m.text,sizeof m.text,'\t');
        }
    }
    c=next;
    return true;
}

namespace {

// The panel is three slices (rounded top, a middle that stretches, rounded bottom), so it
// ends under whatever it holds: content_end is that, the rule and the hints follow it.
void place(Builder& b,float tiles_top,float content_end){
    const float ry=content_end+32,hy=ry+28,bottom=hy+70;
    b.set_rect(dock,{kDockX,kDockY,kDockW,40});
    b.set_rect(dock_mid,{kDockX,kDockY+40,kDockW,bottom-kDockY-80});
    b.set_rect(dock_end,{kDockX,bottom-40,kDockW,40});
    if(tiles_top>0){
        for(int i=0;i<kTiles;i++){
            const float x=kRowX+kTileStep*i;
            b.set_rect(tile[i],{x,tiles_top,kTileW,kTileH});
            b.set_rect(tile_icon[i],{x+38,tiles_top+(i==2?22:28),46,46});
            b.set_rect(tile_label[i],{x,tiles_top+(i==2?76:86),kTileW,30});}
        b.set_rect(tile_sub,{kRowX+kTileStep*2,tiles_top+104,kTileW,24});
        b.set_rect(tile_focus,{kRowX+kTileStep*focus-6,tiles_top-6,134,152});}
    b.set_rect(rule,{kRowX,ry,kRowW,2});
    // A label's text sits high in its box: 5 px lower lines it up with the 37 px glyphs.
    const Rect call_g[4]={{1347,hy+1,37,37},{1472,hy+1,37,37},{1600,hy+5,78,28},{0,0,1,1}};
    const Rect call_w[4]={{1392,hy+5,76,40},{1517,hy+5,66,40},{1686,hy+5,86,40},{0,0,1,1}};
    // Chat and Mentions (d-chat, e-mentions): the action, the tabs, then Close at the right.
    // Four hints on Chat: Type, Chats, Tabs, Close; picker swaps Type/Chats for Pick/Auto.
    const Rect back_g[4]={{1347,hy+1,37,37},{1745,hy+1,37,37},{1599,hy+5,82,28},{1450,hy+1,37,37}};
    const Rect back_w[4]={{1390,hy+5,60,40},{1788,hy+5,62,40},{1687,hy+5,48,40},{1493,hy+5,96,40}};
    const Rect list_g[4]={{1347,hy+1,37,37},{1722,hy+1,37,37},{1528,hy+5,82,28},{0,0,1,1}};
    const Rect list_w[4]={{1392,hy+5,90,40},{1767,hy+5,100,40},{1618,hy+5,70,40},{0,0,1,1}};
    const bool lists=!settings&&page>0,back=lists&&page==1;
    for(int i=0;i<4;i++){
        b.set_rect(hint_icon[i],back?back_g[i]:lists?list_g[i]:call_g[i]);
        b.set_rect(hint_text[i],back?back_w[i]:lists?list_w[i]:call_w[i]);}
    if(settings){
        // Select needs 81 px by the console estimate. Keep a gap before Circle,
        // and allow both Back and Close in the second hint.
        b.set_rect(hint_text[0],{1392,hy+5,88,40});
        b.set_rect(hint_icon[1],{1492,hy+1,37,37});
        b.set_rect(hint_text[1],{1537,hy+5,78,40});
        b.set_rect(hint_icon[2],{1627,hy+1,37,37});
        b.set_rect(hint_text[2],{1672,hy+5,86,40});
    }
}

void set_avatar(Builder& b,void* w,const Person& who){
    char p[160];
    if(who.avatar[0])path(p,sizeof p,kAvatars,who.avatar);
    else path(p,sizeof p,kArt,"avatar_none"); // until the core has fetched it
    b.set_image(w,p);
}

// The settings' choices for a row: names into out, how many, and the current one.
int choices(int s,const char* out[kOptions],int& current){
    int n=0;current=kOptions; // none checked
    if(s==kInput||s==kOutput){
        const AudioList& list=st.audio[s==kOutput];current=list.selected;
        for(int i=0;i<list.count;i++)out[n++]=list.options[i].name;
        return n;}
    if(s==kHeadset){
        for(int d=0;d<st.devices&&n<kOptions;d++){
            if(!std::strcmp(st.dev_addr[d],st.connected))current=n;
            out[n++]=st.dev_name[d];}
        if(st.connected[0]&&n<kOptions)out[n++]="Disconnect";
        return n;}
    const Setting& set=kSettings[s];
    for(int v=set.min;v<=set.max&&n<kOptions;v++)out[n++]=set.names[v];
    current=st.set[s]-set.min;
    return n;
}

void value_text(int s,char* out,std::size_t cap){
    if(s==kSetButtons){
        if(combo_status[0])std::snprintf(out,cap,"%s",combo_status);
        else combo_text(combo_save?std::uint32_t(recorded_combo):std::uint32_t(st.set[kOpenCombo]),out,cap);
        return;}
    if(s==kOpenMode&&st.set[s]){combo_text(st.set[kOpenCombo],out,cap);return;}
    if(s==kInput||s==kOutput){
        const AudioList& list=st.audio[s==kOutput];
        const char* name=list.options[list.selected].name;
        int n=int(std::strlen(name));
        // "Automatic (DAC)" closed shows the device itself; the open list keeps the full label.
        if(!std::strncmp(name,"Automatic (",11)&&n>12&&name[n-1]==')'){name+=11;n-=12;}
        const int full=n;
        if(n>18)n=18;
        while(n&&n<full&&(name[n]&0xc0)==0x80)--n;
        std::snprintf(out,cap,"%.*s%s",n,name,n<full?"...":"");return;}

    if(s==kBluetooth){std::snprintf(out,cap,"%s",st.bt_on?"On":"Off");return;}
    if(s==kHeadset){
        int d=-1;for(int i=0;i<st.devices;i++)if(!std::strcmp(st.dev_addr[i],st.connected))d=i;
        std::snprintf(out,cap,"%s",!st.bt_on?"Bluetooth off":!st.devices?"None paired":d<0?"Not connected":st.dev_name[d]);
        return;}
    const Setting& set=kSettings[s];const int v=st.set[s];
    if(s==0&&st.live[0])std::snprintf(out,cap,"Live now");
    else if(set.names)std::snprintf(out,cap,"%s",set.names[v<set.min?set.min:v>set.max?set.max:v]);
    else if(set.unit[0]=='s')std::snprintf(out,cap,"\xe2\x80\xb9  %d.%d s  \xe2\x80\xba",(v+3)/10,(v+3)%10);
    else std::snprintf(out,cap,"%d%s",v*set.scale,set.unit);
}

bool can_open(int s){ // a row whose choices open
    if(s==kHeadset)return st.devices&&st.bt_on;
    if(s==kBluetooth)return false;
    return kind_of(s)==Kind::choice&&!(s==0&&st.live[0]);
}

// Tab order is independent of the stable wire slots.
int rows_in(const Tab& t){return t.count;}
int setting_at(const Tab& t,int at){
    return t.rows[at>=0&&at<t.count?at:0];
}

// The highlighted Quality choice needs Nitro (or a boosted server): a note, shown when going
// up from 720p · 30 fps.
bool nitro_choice(){return expanded&&setting_at(kTabs[tab],row)==0&&option>0&&st.set[0]==0;}
constexpr float kNoteH=76;

int combo_lines(char (&lines)[8][64]){
    int line=0;
    if(recording){
        std::snprintf(lines[line++],64,"Hold 2 or more buttons for 2 seconds.");
        std::snprintf(lines[line++],64,"%s",(recorder.combo&~0xfffffu)?"These buttons cannot be saved.":"Holding Circle alone cancels.");
    }else if(combo_status[0])std::snprintf(lines[line++],64,"%s",combo_status);
    const auto mask=recording?recorder.combo:combo_save?std::uint32_t(recorded_combo):std::uint32_t(st.set[kOpenCombo]);
    char names[256],held[272];combo_text(mask,names,sizeof names);
    const char* word=names;
    if(recording&&mask){std::snprintf(held,sizeof held,"Holding: %s",names);word=held;}
    // Wrap at spaces between button names; never shrink the couch-readable type.
    while(*word&&line<8){
        std::size_t n=std::strlen(word);if(n>38){n=38;while(n&&word[n]!=' ')--n;if(!n)n=38;}
        const std::size_t copy=n<63?n:63;
        std::memcpy(lines[line],word,copy);lines[line++][copy]=0;word+=n;while(*word==' ')++word;
    }
    return line;
}
const char* setting_help_id(int s){
    if(s==kInput)return "input";
    if(s==kOutput)return "output";
    if(s==kSetButtons)return "record_combo";
    if(s==kHeadset)return "bt_device";
    if(s==kBluetooth)return "bluetooth";
    return s>=0&&s<kSettingCount?kSettings[s].key:nullptr;
}
const SettingHelp* selected_help(){return setting_help_entry(setting_help_id(setting_at(kTabs[tab],row)));}

// Conservative glyph widths keep wrapping independent of PUI's delayed measurement.
// Break only between words; long words get a smaller font, never a partial word.
float help_width(const char* text,float size){
    float width=0;
    for(const unsigned char* p=reinterpret_cast<const unsigned char*>(text);*p;++p){
        if((*p&0xc0)==0x80)continue;
        width+=size*(*p==' '?0.3f:std::strchr("ilI.,:;'!|",*p)?0.35f:
                    std::strchr("mwMW@",*p)?1.0f:*p>=128?1.0f:0.7f);
    }
    return width;
}
int wrap_help(const char* text,char (*lines)[512],int limit,float size,float width){
    int n=0;
    if(!text||!limit)return 0;
    lines[0][0]=0;
    while(*text&&n<limit){
        if(*text=='\n'){++text;++n;if(n<limit)lines[n][0]=0;continue;}
        if(*text==' '){++text;continue;}
        const char* end=text;while(*end&&*end!=' '&&*end!='\n')++end;
        const std::size_t len=std::size_t(end-text);
        const std::size_t used0=std::strlen(lines[n]);
        char candidate[512];
        std::size_t clen=used0<sizeof candidate-1?used0:sizeof candidate-1;
        std::memcpy(candidate,lines[n],clen);
        if(clen&&clen<sizeof candidate-1)candidate[clen++]=' ';
        const std::size_t cadd=len<sizeof candidate-1-clen?len:sizeof candidate-1-clen;
        std::memcpy(candidate+clen,text,cadd);
        candidate[clen+cadd]=0;
        if(lines[n][0]&&help_width(candidate,size)>width){
            if(++n==limit)break;
            lines[n][0]=0;
        }
        std::size_t used=std::strlen(lines[n]);
        if(used<sizeof lines[n]-1){
            if(used)lines[n][used++]=' ';
            const std::size_t copy=len<sizeof lines[n]-1-used?len:sizeof lines[n]-1-used;
            std::memcpy(lines[n]+used,text,copy);
            lines[n][used+copy]=0;
        }
        text=end;
    }
    return n<limit?n+(lines[n][0]?1:0):n;
}
int help_content(char (&lines)[20][512],int& titles){
    const SettingHelp* help=selected_help();titles=0;
    if(!help)return 0;
    titles=wrap_help(help->title,lines,4,28,kRowW-44);
    return titles+wrap_help(help->text,lines+titles,20-titles,23,kRowW-44);
}

// PUI allows one line only. Keep every row on the same centred baseline.
void setting_label(Builder& b,void* widget,const char* text,float x,float y,float width,float size,int weight,int align){
    b.set_text(widget,text);b.set_text_style(widget,size,weight,kText,align);
    b.set_text_valign(widget,2);
    b.set_rect(widget,{x,y+(kItemH-36)/2,width,36});
}

// Where settings rows and their current content end.
float settings_end(){
    const Tab& t=kTabs[tab];
    if(settings_help){char lines[20][512]={};int titles=0;const int count=help_content(lines,titles);
        return kItemY+count*34+titles*6+24;}
    float end=kItemY+kItemStep*(rows_in(t)-1)+kItemH;
    if(expanded){const char* names[kOptions];int current=0;end+=20+kOptionH*choices(setting_at(t,row),names,current);}
    if(tab==2&&!expanded&&recording){
        char lines[8][64]={};const int n=combo_lines(lines);
        return kItemY+n*32;
    }
    return end+(nitro_choice()?kNoteH:0);
}

void render_settings(Builder& b){
    const Tab& t=kTabs[tab];
    // The tabs: pills tinted coral for the open one, L1 and R1 at the ends.
    float x=kRowX;
    b.set_rect(chip_l1,{x,kTabY+7,38,26});x+=38+kTabGap;
    for(int i=0;i<kTabCount;i++){
        b.set_rect(tab_pill[i],{x,kTabY,kTabs[i].w,40});
        b.set_rect(tab_word[i],{x,kTabY+8,kTabs[i].w,32}); // PUI sets text high in its box
        b.set_tint(tab_pill[i],i==tab?kCoral:Color{0.235f,0.247f,0.275f,1});
        x+=kTabs[i].w+kTabGap;}
    b.set_rect(chip_r1,{x,kTabY+7,38,26});
    for(int i=0;i<kTabCount;i++){show(b,tab_pill[i],settings);show(b,tab_word[i],settings);}
    show(b,chip_l1,settings);show(b,chip_r1,settings);

    // The rows, the open one's choices under it pushing the rest down.
    const char* names[kOptions];int current=0,count=0;
    if(expanded)count=choices(setting_at(t,row),names,current);
    const float drop_h=expanded?12+kOptionH*count+8:0;
    int slider=0;
    for(int i=0;i<kSettingRows;i++){
        const bool used=settings&&!settings_help&&!recording&&i<rows_in(t);
        const int s=used?setting_at(t,i):0;
        const float y=kItemY+kItemStep*i+(expanded&&i>row?drop_h:0);
        char text[512];
        if(used){
            b.set_rect(set_bg[i],{kRowX,y,kRowW,kItemH});
            const char* name=s==kInput?"Input":s==kOutput?"Output":s==kHeadset?"Bluetooth headset":s==kBluetooth?"Bluetooth":s==kSetButtons?"Record combo":kSettings[s].title;
            // Short labels lend their spare space to values (especially audio routes).
            const Kind kind=kind_of(s);
            const float name_w=kind==Kind::slider?220:kind==Kind::toggle?kRowW-126:help_width(name,22)+8;
            const float value_x=22+name_w+16;
            setting_label(b,set_name[i],name,kRowX+22,y,name_w,22,3,0);
            value_text(s,text,sizeof text);
            setting_label(b,set_value[i],text,kRowX+value_x,y,kRowW-value_x-(can_open(s)?62:22),21,0,2);
            b.set_rect(set_chevron[i],{kRowX+kRowW-50,y+19,24,24});
            art(b,set_chevron[i],expanded&&i==row?"chevron_up":"chevron_down");
            b.set_rect(set_toggle[i],{kRowX+kRowW-82,y+14,60,34});}
        const bool toggle=used&&kind_of(s)==Kind::toggle;
        if(toggle)art(b,set_toggle[i],(s==kBluetooth?st.bt_on:st.set[s])?"toggle_on":"toggle_off");
        show(b,set_bg[i],used);show(b,set_name[i],used);show(b,set_value[i],used&&!toggle);
        show(b,set_chevron[i],used&&can_open(s));show(b,set_toggle[i],toggle);
        if(used&&s>=0&&kind_of(s)==Kind::slider&&slider<kSliders){
            const Setting& set=kSettings[s];
            const float frac=float(st.set[s]-set.min)/float(set.max-set.min),tx=kRowX+250;
            b.set_rect(slider_track[slider],{tx,y+27,170,8});
            b.set_rect(slider_fill[slider],{tx,y+27,170*frac<8?8:170*frac,8});
            b.set_rect(slider_knob[slider],{tx+170*frac-13,y+18,26,26});
            b.set_rect(set_value[i],{kRowX+430,y+(kItemH-36)/2,67,36});
            ++slider;}
    }
    for(int i=0;i<kSliders;i++){show(b,slider_track[i],settings&&i<slider);show(b,slider_fill[i],settings&&i<slider);
        show(b,slider_knob[i],settings&&i<slider);}
    b.set_rect(set_focus,{kRowX,kItemY+kItemStep*row,kRowW,kItemH});
    show(b,set_focus,settings&&!settings_help&&!recording&&rows_in(t));

    // The inline choices.
    const float dy=kItemY+kItemStep*row+kItemH+6;
    if(expanded){
        char bg[24];std::snprintf(bg,sizeof bg,"dropdown_%d",count<2?2:count);
        art(b,drop_bg,bg);
        b.set_rect(drop_bg,{kRowX+20,dy,kRowW-20,12+kOptionH*count});
        b.set_rect(drop_on,{kRowX+28,dy+6+kOptionH*option,kRowW-36,44});
        b.set_rect(drop_check,{kRowX+kRowW-48,dy+6+kOptionH*current+10,24,24});
        for(int j=0;j<count;j++){
            b.set_rect(drop_word[j],{kRowX+48,dy+6+kOptionH*j+6,kRowW-120,34});
            b.set_text(drop_word[j],names[j]);}}
    show(b,drop_bg,settings&&expanded);show(b,drop_on,settings&&expanded);
    show(b,drop_check,settings&&expanded&&current>=0&&current<count);
    for(int j=0;j<kOptions;j++)show(b,drop_word[j],settings&&expanded&&j<count);
    const bool note=settings&&nitro_choice();
    if(note){
        const float ny=dy+12+kOptionH*count+12;
        b.set_rect(nitro_note[0],{kRowX+22,ny,kRowW-44,30});
        b.set_rect(nitro_note[1],{kRowX+22,ny+32,kRowW-44,30});
        b.set_text(nitro_note[1],"Without them it may lag or fail for viewers");
        b.set_text_style(nitro_note[1],19,0,kDim,0);}
    show(b,nitro_note[0],note);show(b,nitro_note[1],note);
    char lines[8][64]={};
    const int line=combo_lines(lines);
    for(int i=0;i<8;i++){
        const bool shown=settings&&!settings_help&&tab==2&&!expanded&&recording&&i<line;
        b.set_text_style(combo_note[i],23,0,kDim,0);
        show(b,combo_note[i],shown);
        if(shown){b.set_text(combo_note[i],lines[i]);
            b.set_rect(combo_note[i],{kRowX+22,kItemY+i*32,kRowW-44,32});}}

    if(settings&&settings_help){
        char lines[20][512]={};int titles=0;const int count=help_content(lines,titles);
        float y=kItemY;
        for(int i=0;i<count;i++){
            void* w=i<8?combo_note[i]:i<14?set_name[i-8]:set_value[i-14];
            const float size=i<titles?28:23,width=help_width(lines[i],size);
            b.set_text(w,lines[i]);
            b.set_text_style(w,width>kRowW-44?size*(kRowW-44)/width:size,i<titles?3:0,i<titles?kWhite:kText,0);
            b.set_rect(w,{kRowX+22,y,kRowW-44,40});show(b,w,true);
            y+=i<titles?40:34;
            if(i+1==titles)y+=16;
        }
    }

}

// The keyboard. Geometry and tables go with overlay/tools/overlay_art.py (KB_*, LOWER, SYMBOLS).
constexpr float kKbX=60,kKbY=630,kKbW=1232,kKbH=394,kKbPad=26,kKbCol=108,kKbRow=70,kKbKey=62;
constexpr float kKbFieldY=546,kKbFieldH=72;
constexpr int kKbCols=11,kKbMax=2000; // characters: Discord's limit
enum class Fn{shift,page,space,back,left,right,send};
struct FuncKey { float x,w; Fn fn; };
constexpr FuncKey kFuncs[]={{0,1.5f,Fn::shift},{1.5f,1.5f,Fn::page},{3,3,Fn::space},{6,1.5f,Fn::back},
                            {7.5f,1,Fn::left},{8.5f,1,Fn::right},{9.5f,1.5f,Fn::send}};
constexpr int kFuncCount=int(sizeof kFuncs/sizeof *kFuncs);
constexpr const char* kLower[4]={"1234567890@","qwertyuiop#","asdfghjkl'/","zxcvbnm,.?!"};
constexpr const char* kSymbols[3][kKbCols]={
    {"!","\"","#","$","%","&","'","(",")","*","+"},
    {"-","/",":",";","<","=",">","[","]","\\","^"},
    {"_","`","{","|","}","~",",",".","?","\xe2\x82\xac","\xc2\xa3"}};
void* kb_field=nullptr; void* kb_input=nullptr; void* kb_pages=nullptr; void* kb_hl=nullptr;
void* kb_destination=nullptr; // always visible while composing, including with typed text
void* kb_measure=nullptr; // an inkless copy of the text before the caret: its width places the caret
void* kb_bar=nullptr;     // the caret: a thin coral bar over the text (a "|" in it moved the letters)
int kb_blink=0;           // frames since the last key: the caret blinks once it rests
int kb_hold=0;            // frames the stick has stayed in one direction (it repeats)
char kb_shown[kKbMax*4+16]=""; int kb_style=-1; // what the field's label has now (skip unchanged)
bool kb=false;
char kb_channel[24]=""; // where the text goes: Chat's channel (set when it opens)
char kb_title[72]="";   // its name for the placeholder ("#raid-night", a DM's person)
char kb_text[kKbMax*4+1]="";
int kb_len=0,kb_chars=0,kb_caret=0; // bytes, characters, the caret's byte offset
int kb_shift=0;  // 0 off, 1 the next letter, 2 caps lock
int kb_page=0;   // 0 letters, 1 symbols
int kb_row=1,kb_col=0; // the highlighted key (row 4: an index into kFuncs)
float kb_x=0.5f; // the column it was last moved to along a row: up and down keep it
int kb_sx=0,kb_sy=0; // the stick's last direction
// Per-channel drafts: switching channels never reuses another channel's draft.
struct KbDraft {
    char channel[24]{};
    char text[kKbMax*4+1]{};
    int len=0,chars=0,caret=0;
    std::uint64_t stamp=0;
};
constexpr int kKbDraftSlots=4;
KbDraft kb_drafts[kKbDraftSlots];
std::uint64_t kb_draft_clock=0;
void kb_clear_draft_slot(const char* chan){
    if(!chan||!chan[0])return;
    for(KbDraft& d:kb_drafts)if(!std::strcmp(d.channel,chan)){d=KbDraft{};return;}
}
void kb_save_draft(const char* chan){
    if(!chan||!chan[0])return;
    if(!kb_len){kb_clear_draft_slot(chan);return;}
    KbDraft* target=nullptr;
    for(KbDraft& d:kb_drafts)if(!std::strcmp(d.channel,chan)){target=&d;break;}
    if(!target)for(KbDraft& d:kb_drafts)if(!d.channel[0]){target=&d;break;}
    if(!target){
        target=&kb_drafts[0];
        for(int i=1;i<kKbDraftSlots;i++)if(kb_drafts[i].stamp<target->stamp)target=&kb_drafts[i];
    }
    std::snprintf(target->channel,sizeof target->channel,"%s",chan);
    std::memcpy(target->text,kb_text,std::size_t(kb_len)+1);
    target->len=kb_len;target->chars=kb_chars;target->caret=kb_caret;
    target->stamp=++kb_draft_clock;
}
void kb_load_draft(const char* chan){
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0;
    if(!chan||!chan[0])return;
    for(KbDraft& d:kb_drafts)if(!std::strcmp(d.channel,chan)){
        std::memcpy(kb_text,d.text,std::size_t(d.len)+1);
        kb_len=d.len;kb_chars=d.chars;kb_caret=d.caret;
        d.stamp=++kb_draft_clock;
        return;
    }
}

int key_count(int row){return row<4?kKbCols:kFuncCount;}
float key_left(int row,int i){return row<4?float(i):kFuncs[i].x;}
float key_width(int row,int i){return row<4?1.0f:kFuncs[i].w;}
float key_center(int row,int i){return key_left(row,i)+key_width(row,i)/2;}
// The key of a row nearest (by its middle) to x.
int key_near(int row,float x){
    int best=0;float gap=1e9f;
    for(int i=0;i<key_count(row);i++){
        const float d=key_center(row,i)>x?key_center(row,i)-x:x-key_center(row,i);
        if(d<gap-0.001f){gap=d;best=i;}}
    return best;
}
// What a character key types now (UTF-8, row 0 to 3).
const char* key_text(int row,int col,char* one){
    if(kb_page&&row>0)return kSymbols[row-1][col];
    one[0]=kLower[row][col];one[1]=0;
    if(kb_shift&&one[0]>='a'&&one[0]<='z')one[0]=char(one[0]-32);
    return one;
}

constexpr float kKbTextX=kKbX+28,kKbTextSize=30;
// The text as the field shows it: the part around the caret (an estimate of the text's width
// stands in for measuring; PUI cuts what is too long at its end, which would hide the caret).
float char_em(unsigned cp){
    if(cp>=0x2e80)return 1.0f;
    if(cp>=0x80)return 0.7f;
    if(cp=='m'||cp=='w'||cp=='M'||cp=='W'||cp=='@')return 0.95f;
    if(std::strchr("iljtf'.,:;!|I()[] `",int(cp)))return 0.34f;
    return cp>='A'&&cp<='Z'?0.72f:0.62f;
}
unsigned cp_at(const char* s,int at,int* len){
    const unsigned char c=static_cast<unsigned char>(s[at]);
    int n=c<0x80?1:c<0xe0?2:c<0xf0?3:4;
    unsigned cp=n==1?c:n==2?c&0x1f:n==3?c&0x0f:c&0x07;
    for(int i=1;i<n;i++){if((static_cast<unsigned char>(s[at+i])&0xc0)!=0x80){n=i;break;}cp=cp<<6|(static_cast<unsigned char>(s[at+i])&0x3f);}
    *len=n;return cp;
}
int cp_before(const char* s,int at){int p=at-1;while(p>0&&(static_cast<unsigned char>(s[p])&0xc0)==0x80)p--;return p;}
void field_text(char* out,std::size_t cap,int* caret_at){
    constexpr float kSize=30,kBudget=1020; // px of text the box holds (less the caret and the ellipses)
    float used=0;
    int a=kb_caret,z=kb_caret;
    auto right=[&](float room){ // grows the window rightwards by room px
        while(z<kb_len){int n;const float w=char_em(cp_at(kb_text,z,&n))*kSize;if(used+w>room)break;used+=w;z+=n;}};
    right(kBudget*0.25f);
    while(a>0){const int p=cp_before(kb_text,a);int n;const float w=char_em(cp_at(kb_text,p,&n))*kSize;
        if(used+w>kBudget)break;used+=w;a=p;}
    right(kBudget);
    int at=0;
    auto put=[&](const char* s,int n){if(at+n<int(cap)){std::memcpy(out+at,s,std::size_t(n));at+=n;}};
    if(a>0)put("\xe2\x80\xa6",3);
    put(kb_text+a,kb_caret-a);*caret_at=at;put(kb_text+kb_caret,z-kb_caret);
    if(z<kb_len)put("\xe2\x80\xa6",3);
    out[at]=0;
}

// Only the highlight (a move): the cheap path, every repeat of a held button.
void place_hl(Builder& b){
    const float w=key_width(kb_row,kb_col);
    art(b,kb_hl,w>2?"kb_hl_3":w>1?"kb_hl_15":"kb_hl_1");
    b.set_rect(kb_hl,{kKbX+kKbPad+kKbCol*key_left(kb_row,kb_col),kKbY+kKbPad+kKbRow*kb_row,kKbCol*w-8,kKbKey});
}
void render_kb(Builder& b){
    const bool on=kb&&open;
    show(b,kb_field,on);show(b,kb_input,on);show(b,kb_pages,on);show(b,kb_hl,on);show(b,kb_bar,on);
    show(b,kb_destination,on&&kb_len>0);show(b,kb_measure,on); // inkless measure; destination only while typing (empty: placeholder names it)
    if(!on)return;
    char destination[80];std::snprintf(destination,sizeof destination,"To %s",kb_title[0]?kb_title:kb_channel);
    // Reserve room for an ellipsis; keep whole UTF-8 characters inside the compose bar.
    int end=0;float width=0;
    while(destination[end]){
        int bytes;const float advance=20*char_em(cp_at(destination,end,&bytes));
        if(width+advance>kKbW-100)break;
        width+=advance;end+=bytes;
    }
    if(destination[end])std::snprintf(destination+end,sizeof destination-std::size_t(end),"\xe2\x80\xa6");
    b.set_text(kb_destination,destination);
    static char text[kKbMax*4+16]; // off the stack
    int caret_at=0;
    if(kb_len)field_text(text,sizeof text,&caret_at);
    else if(kb_title[0])std::snprintf(text,sizeof text,"Message %s",kb_title);
    else if(kb_channel[0])std::snprintf(text,sizeof text,"Message %s",chat.title);
    else std::snprintf(text,sizeof text,"Message");
    if(kb_style!=(kb_len?1:0)){kb_style=kb_len?1:0;b.set_text_style(kb_input,kKbTextSize,3,kb_len?kWhite:kDim,0);}
    if(std::strcmp(text,kb_shown)){std::snprintf(kb_shown,sizeof kb_shown,"%s",text);b.set_text(kb_input,text);}
    // The caret: after the text before it, as PUI measures it (an estimate when it cannot).
    char before[kKbMax*4+16];std::snprintf(before,sizeof before,"%.*s",caret_at,text);
    float x=0;
    if(caret_at){
        b.set_text(kb_measure,before);x=b.text_width(kb_measure);
        if(x<=0){x=0;for(int i=0;i<caret_at;){int n;x+=char_em(cp_at(before,i,&n))*kKbTextSize;i+=n;}}}
    else b.set_text(kb_measure,""); // nothing stale under the placeholder
    b.set_rect(kb_bar,{kKbTextX+x,kKbFieldY+30,3,34});
    art(b,kb_pages,kb_page?"kb_symbols":kb_shift==2?"kb_caps":kb_shift?"kb_upper":"kb_lower");
    place_hl(b);
}

// The tabs, Chat and Mentions. The panel's top: the tab strip; under it Chat's header and four
// messages and the input row, or Mentions' four rows (the same row widgets).
constexpr float kStripY=46,kSegW=173,kStripH=64;
constexpr float kTitleY=118,kTitleH=44; // the call page's title line, under the tab strip (the timer shares it)
constexpr float kHeadY=124,kChatY=208,kChatH=126,kChatStep=136,kInputY=kChatY+kChatStep*kMsgRows+2,kInputH=72;
constexpr float kMenY=124,kMenH=172,kMenStep=182;
const char* const kPageNames[kPages]={"Call","Chat","Mentions"};

// "Night Shift \xc2\xb7 #raid-night" splits into the server and the channel; a DM has no
// separator.
void split_place(const char* place,char* server,std::size_t scap,char* chan,std::size_t ccap){
    const char* dot=std::strstr(place," \xc2\xb7 ");
    if(!dot){if(scap)server[0]=0;if(ccap)chan[0]=0;return;}
    if(scap){
        const std::size_t n=std::size_t(dot-place);
        const std::size_t copy=n<scap-1?n:scap-1;
        std::memcpy(server,place,copy);server[copy]=0;
    }
    if(ccap){
        const char* rest=dot+4;
        const std::size_t n=std::strlen(rest);
        const std::size_t copy=n<ccap-1?n:ccap-1;
        std::memcpy(chan,rest,copy);chan[copy]=0;
    }
}

bool loading(){return pend_auto||(pend_chan[0]&&std::strcmp(chat.chan,pend_chan)!=0)||
    (chat.target[0]&&std::strcmp(chat.target,"-")&&std::strcmp(chat.chan,chat.target)!=0);}
bool chat_ready(){return chat.kind!='-'&&!loading();}
int max_scroll(){return chat.n>kMsgRows?chat.n-kMsgRows:0;}
int men_shown(){return chat.nmen<kMsgRows?chat.nmen:kMsgRows;}

// Pending names belong only to an active request, never to a later account or Auto switch.
void clear_pending_chat(){
    pend_auto=false;pend_auto_rev=0;pend_chan[0]=pend_title[0]=pend_sub[0]=0;
}
void follow_latest(){
    scroll=0;msg_sel=-1;latest_pending=true;latest_revision=chat.revision;
}

// Retire the core's optional full-text record on every reader exit. A successful
// chat command supersedes read 0 in the single-slot mailbox and retires it in core.
void close_reader(Builder& b,bool superseded=false){
    if(!men_reader)return;
    men_reader=reader_failed=false;reader_scroll=0;reader_deadline=reader_retry_at=0;rows_layout=0;
    if(!superseded)b.send("read 0");
}
void close_picker(){
    picker=picker_wait=picker_failed=false;picker_retry_at=picker_deadline=0;target_sel=target_want=picker_rev=0;rows_layout=0;
}

// R20-16: use proportional advances rather than a fixed width per ASCII character.
// Nominal regular sans metrics in 1/1024 em, matching the PC preview font. Keep
// non-ASCII characters at one em; wrapping never needs delayed PUI measurement.
constexpr float kReaderSize=22,kReaderWidth=kRowW-48;
float reader_glyph_width(unsigned char c){
    static constexpr unsigned short advances[]={
        326,410,471,858,652,973,798,282,400,400,512,858,326,370,326,345,
        652,652,652,652,652,652,652,652,652,652,345,345,858,858,858,544,
        1024,700,702,715,788,647,589,794,770,302,302,672,570,884,766,806,
        618,806,712,650,626,750,700,1012,702,626,702,400,345,400,858,512,
        512,628,650,563,650,630,360,650,649,284,284,593,284,998,649,626,
        650,650,421,534,402,649,606,838,606,606,538,652,345,652,858
    };
    return c>=32&&c<=126?kReaderSize*advances[c-32]/1024.f:kReaderSize;
}

// Wrap complete UTF-8 characters to the same inner width as collapsed row text.
void wrap_reader(const char* text){
    reader_lines=0;int start=0;
    while(text[start]&&reader_lines<1023){
        reader_starts[reader_lines++]=start;
        int at=start,space=-1;float width=0;
        while(text[at]){
            unsigned char c=static_cast<unsigned char>(text[at]);
            int bytes=c<0x80?1:c<0xe0?2:c<0xf0?3:4;
            int end=at+1;while(end<at+bytes&&text[end]&&(static_cast<unsigned char>(text[end])&0xc0)==0x80)++end;
            const float glyph=reader_glyph_width(c);
            if(width+glyph>kReaderWidth&&at>start)break;
            if(c==' ')space=at;
            width+=glyph;at=end;
        }
        start=text[at]&&space>start?space+1:at;
    }
    reader_starts[reader_lines]=start;
    const int limit=reader_lines>5?reader_lines-5:0;
    if(reader_scroll>limit)reader_scroll=limit;
    if(reader_scroll<0)reader_scroll=0;
}
void render_reader(Builder& b,float y,const Men& m){
    const bool ready=!std::strcmp(chat.reader_id,m.id);
    const char* text=ready?chat.reader_text:m.text;
    wrap_reader(text);
    for(int i=0;i<5;i++){
        char body[512]="";const int line=reader_scroll+i;
        if(line<reader_lines){
            int end=reader_starts[line+1];while(end>reader_starts[line]&&text[end-1]==' ')--end;
            const int n=end-reader_starts[line];
            if(n<int(sizeof body)){std::memcpy(body,text+reader_starts[line],n);body[n]=0;}
        }
        b.set_text(reader_line[i],body);
        b.set_rect(reader_line[i],{kRowX+24,y+122+i*30,kReaderWidth,30});
    }
    char hint[96];
    if(ready)std::snprintf(hint,sizeof hint,"%d-%d / %d  D-pad scroll  Triangle chat",reader_lines?reader_scroll+1:0,
        reader_scroll+5<reader_lines?reader_scroll+5:reader_lines,reader_lines);
    else std::snprintf(hint,sizeof hint,"%s  Triangle chat",reader_failed?"Text unavailable":"Loading text");
    b.set_text(reader_hint,hint);b.set_rect(reader_hint,{kRowX+24,y+282,kRowW-48,30});
}

void set_key_avatar(Builder& b,void* w,const char* key){
    char p[160];
    if(key[0])path(p,sizeof p,kAvatars,key);
    else path(p,sizeof p,kArt,"avatar_none"); // until the core has fetched it
    b.set_image(w,p);
}

float pill_target(){return kRowX+3+kSegW*page;}
void render_tabs(Builder& b,bool on){
    show(b,tabs_bg,on);show(b,tab_on,on);
    for(void* w:page_word)show(b,w,on);
    const bool badge=on&&chat.unseen>0&&page!=2;
    show(b,tab_badge,badge);show(b,tab_count,badge);
    if(!on)return;
    b.set_rect(tabs_bg,{kRowX,kStripY,kRowW,kStripH});
    if(slide_t>=kSlide){pill_x=pill_target();b.set_rect(tab_on,{pill_x,kStripY+4,167,56});} // else on_tick slides it
    for(int i=0;i<kPages;i++)
        b.set_rect(page_word[i],{kRowX+kSegW*i-(i==2&&badge?22:0),kStripY+14,kSegW,36});
    if(strip_page!=page){
        strip_page=page;
        for(int i=0;i<kPages;i++)b.set_text_style(page_word[i],24,3,i==page?kWhite:kDim,1);}
    if(badge){
        const Rect r{kRowX+474,kStripY+17,30,30};
        char n[16];
        if(chat.unseen>9)std::memcpy(n,"9+",3);
        else std::snprintf(n,sizeof n,"%d",chat.unseen);
        b.set_rect(tab_badge,r);b.set_rect(tab_count,r);b.set_text(tab_count,n);}
}

void layout_rows(Builder& b,int layout){
    if(rows_layout==layout)return;
    rows_layout=layout;
    for(int i=0;i<kMsgRows;i++){
        MsgRow& r=mrow[i];row_mine[i]=false;
        if(layout==1){
            const float y=kChatY+kChatStep*i;
            b.set_rect(r.bg,{kRowX,y,kRowW,kChatH});
            b.set_rect(r.avatar,{kRowX+16,y+23,80,80});
            b.set_rect(r.name,{kRowX+112,y+14,240,40});
            b.set_rect(r.time,{kRowX+kRowW-20-130,y+14,130,40});
            b.set_rect(r.text,{kRowX+112,y+66,kRowW-112-20,44});
            b.set_rect(r.chip,{kRowX+112,y+73,62,30});
        }else{
            const float y=kMenY+kMenStep*i;
            b.set_rect(r.bg,{kRowX,y,kRowW,kMenH});
            b.set_rect(r.loc,{kRowX+24,y+14,kRowW-24-110-20,30});
            b.set_rect(r.time,{kRowX+kRowW-20-90,y+14,90,30});
            b.set_rect(r.avatar,{kRowX+24,y+58,56,56});
            b.set_rect(r.name,{kRowX+96,y+58,250,56});
            b.set_rect(r.text,{kRowX+24,y+122,kRowW-48,38});
        }}
}

// R20-17: picker reuses four row widgets and existing button hints.
float render_targets(Builder& b){
    show(b,head_icon,false);show(b,head_title,true);show(b,head_sub,true);
    show(b,in_field,false);show(b,in_text,false);show(b,in_kb,false);
    for(void* line:reader_line)show(b,line,false);show(b,reader_hint,false);
    b.set_text(head_title,"Choose chat");b.set_rect(head_title,{kRowX,kHeadY,kRowW,38});
    char cue[96];
    if(picker_failed)std::snprintf(cue,sizeof cue,"Chats unavailable");
    else if(picker_wait)std::snprintf(cue,sizeof cue,"Loading chats");
    else std::snprintf(cue,sizeof cue,"%d-%d / %d  Left/right page",chat.ntargets?chat.target_offset+1:0,
        chat.target_offset+chat.ntargets,chat.target_total);
    b.set_text(head_sub,cue);b.set_rect(head_sub,{kRowX,kHeadY+38,kRowW,30});
    if(target_sel<0)target_sel=0;
    if(target_sel>=chat.ntargets)target_sel=chat.ntargets?chat.ntargets-1:0;
    show(b,empty_text,picker_failed||(!picker_wait&&!chat.ntargets));
    if(picker_failed||!chat.ntargets){b.set_text(empty_text,picker_failed?"Cross to retry":"No chats available");b.set_rect(empty_text,{kRowX,kChatY+24,kRowW,40});}
    for(int i=0;i<kMsgRows;i++){
        MsgRow& r=mrow[i];const bool on=!picker_wait&&!picker_failed&&i<chat.ntargets;
        show(b,r.bg,on);show(b,r.name,on);show(b,r.text,on);
        show(b,r.avatar,false);show(b,r.time,false);show(b,r.chip,false);show(b,r.loc,false);
        if(!on)continue;
        const float y=kChatY+kChatStep*i;const Target& t=chat.targets[i];
        art(b,r.bg,"msg_row");b.set_rect(r.bg,{kRowX,y,kRowW,kChatH});
        b.set_rect(r.name,{kRowX+24,y+18,kRowW-48,40});b.set_text(r.name,t.title);
        b.set_rect(r.text,{kRowX+24,y+66,kRowW-48,40});b.set_text(r.text,t.sub);
        if(i==target_sel)b.set_rect(men_focus,{kRowX,y,kRowW,kChatH});
    }
    show(b,men_focus,!picker_wait&&!picker_failed&&chat.ntargets>0);
    if(reveal){show(b,head_title,false);show(b,head_sub,false);show(b,empty_text,false);show(b,men_focus,false);
        for(MsgRow& r:mrow){show(b,r.bg,false);show(b,r.name,false);show(b,r.text,false);}}
    rows_layout=0;
    return kChatY+kChatStep*3+kChatH;
}

// The rows' texts and pictures for the open tab; returns where the panel's content ends (0: neither tab).
float render_pages(Builder& b){
    const bool shown=open&&!settings;
    render_tabs(b,shown);
    show(b,chat_position,shown&&page==1&&!picker&&!loading()&&chat.kind!='-'&&chat.n>0&&!reveal); // R20-18
    if(shown&&page==1&&picker)return render_targets(b);
    const bool chat_on=shown&&page==1,men_on=shown&&page==2,wait=chat_on&&loading();
    const bool rows_chat=chat_on&&!wait&&chat.kind!='-'&&chat.n>0;
    const bool rows_men=men_on&&chat.nmen>0;
    float end=0;
    // Chat's header and input row.
    show(b,head_icon,chat_on);show(b,head_title,chat_on);show(b,head_sub,chat_on);
    const bool input=chat_on&&chat_ready();
    show(b,in_field,input);show(b,in_text,input);show(b,in_kb,input);
    if(chat_on){
        if(wait){
            const bool requested=pend_auto||pend_chan[0];
            b.set_text(head_title,requested&&pend_title[0]?pend_title:"Loading chat");
            b.set_text(head_sub,requested&&pend_sub[0]?pend_sub:"Switching destination");
            art(b,head_icon,"hash_icon");
        }else if(chat.kind=='-'){
            b.set_text(head_title,"No chat");b.set_text(head_sub,"Open one in Dcord");
            art(b,head_icon,"hash_icon");
        }else{
            b.set_text(head_title,chat.title);b.set_text(head_sub,chat.sub);
            if(chat.kind=='d'&&chat.icon[0])set_key_avatar(b,head_icon,chat.icon);
            else art(b,head_icon,"hash_icon");
        }
        if(chat.send_error[0])b.set_text(head_sub,chat.send_error);
        b.set_rect(head_icon,{kRowX+6,kHeadY,64,64});
        const float room=kRowW-88;
        b.set_rect(head_title,{kRowX+88,kHeadY-2,room,38});
        b.set_rect(head_sub,{kRowX+88,kHeadY+36,room,28});
        b.set_rect(in_field,{kRowX,kInputY+30,kRowW,kInputH});
        b.set_rect(in_text,{kRowX+24,kInputY+49,kRowW-24-76,48}); // PUI sets text high in its box
        b.set_rect(in_kb,{kRowX+kRowW-24-40,kInputY+51,40,30});
        char hint[100];std::snprintf(hint,sizeof hint,"Message %s",chat.title);
        b.set_text(in_text,hint);
        end=chat.kind=='-'&&!wait?kHeadY+64+40:kInputY+30+kInputH;
    }
    // The shared rows.
    int shown_rows=0;
    if(rows_chat||rows_men)layout_rows(b,rows_chat?1:2);
    if(rows_chat){
        const int first=chat.n-kMsgRows-scroll>0?chat.n-kMsgRows-scroll:0;
        shown_rows=chat.n-first<kMsgRows?chat.n-first:kMsgRows;
        if(msg_sel<0||msg_sel>=chat.n)msg_sel=chat.n-1;
        char position[96];std::snprintf(position,sizeof position,"%d-%d / %d  %s",first+1,first+shown_rows,chat.n,
            max_scroll()&&scroll==max_scroll()?"Oldest  R2 latest":scroll?"Older  R2 latest":"Latest");
        b.set_text(chat_position,position);b.set_rect(chat_position,{kRowX,kInputY-2,kRowW,28});
        b.set_rect(men_focus,{kRowX,kChatY+kChatStep*(msg_sel-first),kRowW,kChatH});
        for(int i=0;i<shown_rows;i++){
            const Msg& m=chat.msgs[first+i];MsgRow& r=mrow[i];
            art(b,r.bg,m.mine?"msg_row_me":"msg_row");
            set_key_avatar(b,r.avatar,m.avatar);
            b.set_text(r.name,m.name);b.set_text(r.time,m.time);b.set_text(r.text,m.text);
            if(row_mine[i]!=m.mine){row_mine[i]=m.mine;
                b.set_rect(r.text,{kRowX+112+(m.mine?72:0),kChatY+kChatStep*i+66,kRowW-112-20-(m.mine?72:0),44});}
        }
    }else if(rows_men){
        if(men_sel>=chat.nmen)men_sel=chat.nmen-1;
        if(men_sel<0)men_sel=0;
        shown_rows=men_shown();
        if(men_reader&&shown_rows>3)shown_rows=3;
        const int max_top=chat.nmen-shown_rows;
        if(men_top>max_top)men_top=max_top;
        if(men_top<0)men_top=0;
        if(men_sel<men_top)men_top=men_sel;
        if(men_sel>=men_top+shown_rows)men_top=men_sel-shown_rows+1;
        float y=kMenY;
        for(int i=0;i<shown_rows;i++){
            const Men& m=chat.men[men_top+i];MsgRow& r=mrow[i];
            const bool reading=men_reader&&men_top+i==men_sel;
            const float height=reading?326:kMenH;
            b.set_rect(r.bg,{kRowX,y,kRowW,height});
            b.set_rect(r.loc,{kRowX+24,y+14,kRowW-154,30});
            b.set_rect(r.time,{kRowX+kRowW-110,y+14,90,30});
            b.set_rect(r.avatar,{kRowX+24,y+58,56,56});
            b.set_rect(r.name,{kRowX+96,y+58,250,56});
            b.set_rect(r.text,{kRowX+24,y+122,kRowW-48,38});
            if(men_top+i==men_sel)b.set_rect(men_focus,{kRowX,y,kRowW,height});
            if(reading)render_reader(b,y,m);
            y+=height+10;
            art(b,r.bg,"men_row");
            set_key_avatar(b,r.avatar,m.avatar);
            b.set_text(r.loc,m.place);b.set_text(r.time,m.age);b.set_text(r.name,m.name);b.set_text(r.text,m.text);
        }
        end=y-10;
    }
    for(int i=0;i<kMsgRows;i++){
        MsgRow& r=mrow[i];
        const bool on=i<shown_rows&&(rows_chat||rows_men);
        show(b,r.bg,on);show(b,r.avatar,on);show(b,r.name,on);show(b,r.time,on);show(b,r.text,on&&!(rows_men&&men_reader&&men_top+i==men_sel));
        show(b,r.chip,on&&rows_chat&&row_mine[i]);show(b,r.loc,on&&rows_men);
    }
    show(b,men_focus,rows_men||(rows_chat&&msg_sel>=chat.n-kMsgRows-scroll&&msg_sel<chat.n-scroll));
    for(void* line:reader_line)show(b,line,rows_men&&men_reader&&!reveal);
    show(b,reader_hint,rows_men&&men_reader&&!reveal);
    // The empty states.
    const char* none=wait?"Loading\xe2\x80\xa6":(chat_on&&chat.kind!='-'&&!chat.n)?"No messages yet":(men_on&&!chat.nmen)?"No mentions":nullptr;
    show(b,empty_text,none!=nullptr);
    if(none){
        b.set_text(empty_text,none);
        const float y=chat_on?kChatY+kChatStep*1:kMenY+20;
        b.set_rect(empty_text,{kRowX,y,kRowW,44});}
    if(men_on&&!chat.nmen)end=kMenY+110;
    if(reveal){ // the new page is laid out (and the panel sized for it); it shows next frame
        void* const heads[]={head_icon,head_title,head_sub,in_field,in_text,in_kb,men_focus,empty_text,chat_position};
        for(void* w:heads)show(b,w,false);
        for(MsgRow& r:mrow){void* const parts[]={r.bg,r.avatar,r.name,r.time,r.text,r.chip,r.loc};for(void* w:parts)show(b,w,false);}}
    return end;
}

// The timer's box ends at the cards' edge; the clock sits before it, centred on the digits.
void place_timer(Builder& b){
    // A right-aligned label keeps ~7 px after its text (the same photo): the box ends past the cards' edge by that.
    const float w=timer_w+8,right=kRowX+kRowW+7;
    // Measured on the console (a straight-on photo, the 132 px card as the ruler): at +2 the
    // digits' baseline was 10 px above the title's, the clock's middle 12 px below the digits'.
    b.set_rect(timer,{right-w,kTitleY+12,w,kTitleH});
    b.set_rect(clock,{right-w-34,kTitleY+16,26,26});
}

// ponytail: files from older builds are not swept (one ~80 KB PNG per corner/width per build);
// a sweep needs opendir/readdir/unlink, which no worker has run in ShellUI yet.
// Runs on the background worker thread only (pump_io), never on ShellUI's UI thread.
bool live_raster_io(const LiveRasterReq& req,char (&out)[200]){
    out[0]=0;
#ifndef LIVE_PILL_HOST
    (void)::mkdir("/user/data/dcord",0700);
    (void)::mkdir("/user/data/dcord/overlay",0700);
#endif
    (void)::mkdir(LIVE_PILL_DIR,0700);
    // Use existing open(O_NOFOLLOW)+fstat imports instead of lstat/fdopen/errno.
    const int dir_fd=::open(LIVE_PILL_DIR,O_RDONLY|O_NONBLOCK|O_NOFOLLOW);
    if(dir_fd<0)return false;
    struct stat directory{};
    const bool is_dir=::fstat(dir_fd,&directory)==0&&S_ISDIR(directory.st_mode);
    ::close(dir_fd);
    if(!is_dir)return false;
    char next[200],temp[208];
    // Half-pixel units preserve the exact layout width in a bounded integer key.
    const int n=std::snprintf(next,sizeof next,"%s/%016llx_%d_%d.png",LIVE_PILL_DIR,
        (unsigned long long)OVERLAY_BUILD,req.corner,req.width_half);
    if(n<0||std::size_t(n)>=sizeof next)return false;
    struct stat info{};
    const int existing=::open(next,O_RDONLY|O_NONBLOCK|O_NOFOLLOW);
    if(existing>=0){
        const bool valid=::fstat(existing,&info)==0&&S_ISREG(info.st_mode)&&info.st_size>0;
        ::close(existing);
        if(!valid)return false;
        std::snprintf(out,sizeof out,"%s",next);return true;
    }
    if(::stat(next,&info)==0)return false; // symlink or non-openable entry at destination
    const int t=std::snprintf(temp,sizeof temp,"%s.tmp",next);
    if(t<0||std::size_t(t)>=sizeof temp)return false;
    FILE* f=std::fopen(temp,"wbx");
    if(!f){
        // Only remove a stale regular temp file; reject pre-existing symlinks/FIFOs/dirs.
        const int stale=::open(temp,O_RDONLY|O_NONBLOCK|O_NOFOLLOW);
        if(stale<0)return false;
        const bool regular=::fstat(stale,&info)==0&&S_ISREG(info.st_mode);
        ::close(stale);
        if(!regular||std::remove(temp)!=0)return false;
        f=std::fopen(temp,"wbx");
        if(!f)return false;
    }
    struct stat opened{};
    bool ok=::fstat(fileno(f),&opened)==0&&S_ISREG(opened.st_mode);
    if(ok)ok=pill::png(f,req.shape);
    if(std::fflush(f)!=0)ok=false;
    if(std::fclose(f)!=0)ok=false;
    if(ok)ok=std::rename(temp,next)==0;
    if(!ok){std::remove(temp);return false;}
    std::snprintf(out,sizeof out,"%s",next);return true;
}
void poll_live_io(Builder& b){
    if(live_io_state.load(std::memory_order_acquire)==2){
        const LiveRasterRes res=live_io_res;
        live_io_state.store(0,std::memory_order_release);
        if(res.gen==live_want_gen){
            live_io_in_flight=false;
            if(res.ok&&live_background&&b.set_image(live_background,res.path)){
                live_ready_corner=res.corner;live_ready_width=res.width;
                live_background_ready=true;live_retry_at=0;live_retry_delay=kLiveRetryMin;
                std::snprintf(live_image_path,sizeof live_image_path,"%s",res.path);
            }else{
                live_ready_corner=-1;live_ready_width=-1;
                live_background_ready=false;
                live_retry_at=frame_now+live_retry_delay;
                live_retry_delay=live_retry_delay*2>kLiveRetryMax?kLiveRetryMax:live_retry_delay*2;
            }
            const bool live_on=!open&&st.state!='x'&&st.live[0];
            show(b,live_background,live_on&&live_background_ready);
        }
    }
    if(live_want_pending&&live_io_state.load(std::memory_order_acquire)==0){
        live_io_req=live_want_req;
        live_want_pending=false;
        live_io_state.store(1,std::memory_order_release);
    }
}
Color pill_color(pill::Id r,pill::Id g,pill::Id b,pill::Id a){
    const auto c=pill::ink(r,g,b,a);return {c.r,c.g,c.b,c.a};
}
void place_live(Builder& b){
    const auto layout=pill::layout(st.set[kPillCorner],pill::get(pill::InsetX),pill::get(pill::InsetY),live_time_w,live_count_w);
    const bool key_changed=layout.corner!=live_req_corner||layout.background.w!=live_req_width;
    if(key_changed){
        live_req_corner=layout.corner;live_req_width=layout.background.w;
        live_retry_at=0;live_retry_delay=kLiveRetryMin;
    }
    const bool need_raster=live_background&&
        (!live_background_ready||layout.corner!=live_ready_corner||layout.background.w!=live_ready_width);
    if(need_raster&&(key_changed||(!live_io_in_flight&&!live_want_pending&&frame_now>=live_retry_at))){
        // Keep the previous background shown until the new PNG replaces it: no flicker.
        live_want_req=LiveRasterReq{++live_want_gen,layout.corner,int(layout.background.w*2),layout.background.w,
            pill::shape(layout.background.w,layout.divider_x,layout.corner)};
        live_want_pending=true;
        live_io_in_flight=true;
    }else if(key_changed&&live_io_in_flight){
        // Returning to the already-ready key cancels an obsolete in-flight response.
        ++live_want_gen;live_want_pending=false;live_io_in_flight=false;
    }
    poll_live_io(b);
    // Raster failure must not hide native labels/icons or display an old-corner shape.
    show(b,live_background,live_background_ready);
    if(live_background)b.set_rect(live_background,layout.background);
    if(live_icon)b.set_rect(live_icon,layout.live);
    b.set_rect(live_time,layout.time);
    if(live_eye)b.set_rect(live_eye,layout.eye);
    b.set_rect(live_count,layout.count);
    if(live_mic)b.set_rect(live_mic,layout.mic);
}

void render(Builder& b){
    const bool in_call=st.state=='c'||st.state=='j';

    // Independent LIVE pill; card mode never gates it. Both hide under the panel.
    const bool live_on=!open&&st.state!='x'&&st.live[0];
    b.set_text(live_time,st.live);
    char viewers[16];std::snprintf(viewers,sizeof viewers,"%d",int(pill::clamp(float(st.viewers),0,9999)));
    b.set_text(live_count,viewers);
    const int time_len=int(std::strlen(st.live)),count_len=int(std::strlen(viewers));
    if(time_len!=live_time_len||count_len!=live_count_len){
        live_time_len=time_len;live_count_len=count_len;
        // Same ten widest-digit probes as the lab, including proportional fonts where
        // 0 is wider than 8. Never remeasure an actual ticking timer in width mode 0.
        for(int digit=0;digit<10;digit++){
            char t[16]{},c[16]{};
            for(int i=0;i<time_len&&i<15;i++)t[i]=st.live[i]==':'?':':char('0'+digit);
            for(int i=0;i<count_len&&i<15;i++)c[i]=char('0'+digit);
            b.set_text(live_time_probes[digit],t);b.set_text(live_count_probes[digit],c);
        }
        live_time_w=pill::snap(pill::get(pill::FontSize)*.70f*time_len);
        live_count_w=pill::snap(pill::get(pill::FontSize)*.70f*count_len);
        live_probe_wait=3;
    }
    if(live_on)place_live(b);
    if(live_mic){
        art(b,live_mic,st.me=='o'?"mic":"mic_off");
        b.set_tint(live_mic,st.me=='o'?pill_color(pill::MicR,pill::MicG,pill::MicB,pill::MicAlpha):
            pill_color(pill::MutedR,pill::MutedG,pill::MutedB,pill::MicAlpha));
    }
    void* const live_parts[]={live_icon,live_time,live_eye,live_count,live_mic};
    for(void* w:live_parts)show(b,w,live_on);
    show(b,live_background,live_on&&live_background_ready);
    for(int i=0;i<10;i++){show(b,live_time_probes[i],live_on);show(b,live_count_probes[i],live_on);}

    // C: who is talking; "Always" lists the call (talkers first, as the core sends them),
    // with the ring and bars only on the talkers. Keep the 56 px rings and 60 px row stride.
    const bool always=st.set[3]==2;
    int talking=0;bool talks[kTalkRows]={};
    for(int i=0;i<st.count&&talking<kTalkRows;i++)
        if(always||st.people[i].flag=='t'){
            set_avatar(b,talk_avatar[talking],st.people[i]);
            b.set_text(talk_name[talking],st.people[i].name);
            talks[talking]=st.people[i].flag=='t';
            ++talking;}
    const bool card_on=!open&&in_call&&st.glance&&st.set[3]!=0&&talking>0;
    const float ch=kCardPadding+60.0f*talking;
    const int corner=st.set[kCardCorner];
    const float cx=corner%2?kCardX:31;
    const float inset=live_on&&corner==st.set[kPillCorner]?pill::get(pill::Height)+14:kCardY;
    const float cy=corner<2?inset:1080-inset-ch;
    if(talking){char bg[24];std::snprintf(bg,sizeof bg,"glance_%d",talking);art(b,card,bg);}
    b.set_rect(card,{cx,cy,kCardW,ch});
    for(int i=0;i<kTalkRows;i++){
        const float c=cy+44+60.0f*i;
        b.set_rect(talk_avatar[i],{cx+27,c-25,50,50});
        b.set_rect(talk_ring[i],{cx+24,c-28,56,56});
        b.set_rect(talk_name[i],{cx+91,c-18,160,36});
        b.set_rect(talk_bars[i],{cx+256,c-15,30,30});
        const bool on=card_on&&i<talking;
        show(b,talk_avatar[i],on);show(b,talk_ring[i],on&&talks[i]);show(b,talk_name[i],on);show(b,talk_bars[i],on&&talks[i]);}
    show(b,card,card_on);

    // A: the panel (call page, Chat, Mentions, or the mini settings).
    const bool call_page=open&&!settings&&page==0;
    if(title_mode!=(settings?0:1)){ // the call page's title shares its line with the timer, under the tabs
        title_mode=settings?0:1;
        b.set_rect(title,settings?Rect{kDockX+37,kDockY+40,kDockW-74,54}:Rect{kDockX+37,kTitleY,kDockW-74-170,kTitleH});
        b.set_text_style(title,settings?40:32,1,kWhite);
        b.set_text_valign(title,settings?0:1);} // bottom-aligned with the timer on the call page only
    b.set_text(title,settings?"Settings":in_call?st.call:"Not in a call");
    if(std::strcmp(st.timer,timer_shown)){
        const bool format=std::strlen(st.timer)!=std::strlen(timer_shown);
        std::snprintf(timer_shown,sizeof timer_shown,"%s",st.timer);b.set_text(timer,st.timer);
        if(format){ // a new format: its widest text on the probe, measured two frames on (layout first)
            char widest[16];int i=0;for(;st.timer[i]&&i<15;i++)widest[i]=st.timer[i]==':'?':':'8';widest[i]=0;
            b.set_text(timer_probe,widest);probe_wait=2;
            timer_w=0;for(const char* c=st.timer;*c;c++)timer_w+=*c==':'?7:14; // until measured: 25 px digits
            place_timer(b);}}
    show(b,timer_probe,call_page&&in_call);
    for(int i=0;i<kRows;i++){
        const bool used=in_call&&i<st.count;
        if(used){
            const Person& who=st.people[i];
            set_avatar(b,row_avatar[i],who);
            b.set_text(row_name[i],who.name);
            art(b,row_icon[i],who.flag=='m'?"mic_off":who.flag=='d'?"headphones_off":"bars");
            b.set_tint(row_icon[i],who.flag=='t'?kCoral:kDim);}
        const bool on=call_page&&used;
        show(b,row_bg[i],on);show(b,row_avatar[i],on);show(b,row_name[i],on);
        show(b,row_icon[i],on);show(b,row_ring[i],on&&st.people[i].flag=='t');
    }
    const bool muted=st.me=='m'||st.me=='d';
    art(b,tile_icon[0],muted?"mic_off":"mic");
    b.set_tint(tile_icon[0],muted?kLeaveInk:kOnline);
    art(b,tile_icon[1],st.me=='d'?"headphones_off":"headphones");
    b.set_text(tile_label[0],muted?"Unmute":"Mute");
    b.set_text(tile_label[1],st.me=='d'?"Undeafen":"Deafen");
    b.set_text(tile_label[2],st.live[0]?"Stop":"Go Live");
    b.set_text(tile_label[3],"Leave");
    b.set_text(tile_sub,st.live[0]?st.live:st.quality);
    const int n=in_call?(st.count<kRows?st.count:kRows):0;
    const float tiles_top=kRowY+kRowStep*n+(n?10:0);
    const float pages_end=render_pages(b);
    if(settings)place(b,0,settings_end());
    else if(page>0)place(b,0,pages_end);
    else if(in_call)place(b,tiles_top,tiles_top+kTileH);
    else place(b,0,kDockY+130);
    const bool tiles_on=call_page&&in_call;
    for(int i=0;i<kTiles;i++){show(b,tile[i],tiles_on);show(b,tile_icon[i],tiles_on);show(b,tile_label[i],tiles_on);}
    show(b,tile_sub,tiles_on);show(b,tile_focus,tiles_on);
    show(b,dock,open);show(b,dock_mid,open);show(b,dock_end,open);show(b,title,open&&(settings||page==0));show(b,clock,call_page&&in_call&&st.timer[0]);show(b,timer,call_page&&in_call);
    show(b,rule,open);

    render_settings(b);

    // Hints: Cross, Circle and Options (Chat and Mentions: the action, L1/R1, Close); their words follow the page.
    const bool lists=!settings&&page>0;
    b.set_text(hint_text[0],settings?"Select":page==2?(men_reader?"Chat":"Read"):page==1?(picker?(picker_failed?"Retry":"Pick"):"Type"):"Select");
    art(b,hint_icon[0],!settings&&((page==1&&!picker)||(page==2&&men_reader))?"glyph_triangle":"glyph_cross");
    b.set_text(hint_text[1],(settings&&!expanded)||(!settings&&(men_reader||picker))?"Back":"Close");
    const bool help_hint=settings&&!settings_help&&!expanded&&!recording&&selected_help();
    b.set_text(hint_text[2],help_hint?"Help":lists?"Tabs":"Settings");
    art(b,hint_icon[2],help_hint?"glyph_triangle":lists?"chip_l1r1":"chip_options");

    b.set_text(hint_text[3],picker?"Auto":"Chats");
    art(b,hint_icon[3],picker?"glyph_triangle":"glyph_square");
    const bool act=settings?!settings_help:page==0||(page==1?(picker?(picker_failed||(!picker_wait&&target_sel>=0&&target_sel<chat.ntargets&&!chat.targets[target_sel].readonly)):chat_ready()):chat.nmen>0);
    const bool hints[4]={act,true,!settings||help_hint,!settings&&page==1&&!kb}; // picker available even without a current destination
    for(int i=0;i<4;i++){
        const bool on=open&&hints[i];
        show(b,hint_icon[i],on);show(b,hint_text[i],on);}
    render_kb(b);
}

}  // namespace

void reset(){
    st=State{};chat.n=chat.nmen=chat.unseen=0;chat.kind='-';chat.chan[0]=chat.title[0]=chat.sub[0]=chat.icon[0]=chat.focus[0]=0;chat.send_error[0]=0;
    clear_pending_chat();latest_pending=false;latest_revision=0;
    msg_sel=-1;chat_position=nullptr;
    picker=picker_wait=picker_failed=pend_auto=false;picker_retry_at=picker_deadline=0;chat.account_epoch=chat.revision=0;chat.target[0]=0;
    target_sel=target_want=picker_rev=0;chat.ntargets=chat.target_offset=chat.target_total=chat.target_rev=0;chat.targets_loaded=false;
    men_reader=reader_failed=false;reader_deadline=reader_retry_at=0;reader_scroll=reader_lines=0;reader_hint=nullptr;for(void*& line:reader_line)line=nullptr;
    chat.reader_id[0]=chat.reader_text[0]=0;
    page=scroll=men_sel=men_top=0;men_id[0]=last_focus[0]=pend_chan[0]=0;reveal=0;pill_x=-1;slide_t=99;
    tabs_bg=tab_on=tab_badge=tab_count=head_icon=head_title=head_sub=men_focus=in_field=in_text=in_kb=empty_text=nullptr;
    for(void*& w:page_word)w=nullptr;
    for(MsgRow& r:mrow)r=MsgRow{};
    rows_layout=0;strip_page=-1;title_mode=1;for(bool& m:row_mine)m=false;
    kb_channel[0]=0;kb_title[0]=0;
    for(KbDraft& d:kb_drafts)d=KbDraft{};
    kb_draft_clock=0;
    open=false;focus=0;stick=0;settings=false;settings_help=false;tab=row=option=0;expanded=false;frame_now=0;alive_at=0;seen[0]=0;
    for(Pending& p:pending)p=Pending{};
    audio_pick=AudioPick{};
    recording=record_release=false;recorder=ButtonRecorder{};combo_save=recorded_combo=0;combo_next=combo_deadline=0;combo_status="";
    for(void*& w:combo_note)w=nullptr;
    chip_l1=chip_r1=set_focus=drop_bg=drop_on=drop_check=nullptr;
    for(int i=0;i<kTabCount;i++)tab_pill[i]=tab_word[i]=nullptr;
    for(int i=0;i<kSettingRows;i++)set_bg[i]=set_name[i]=set_value[i]=set_chevron[i]=set_toggle[i]=nullptr;
    for(int i=0;i<kSliders;i++)slider_track[i]=slider_fill[i]=slider_knob[i]=nullptr;
    for(int j=0;j<kOptions;j++)drop_word[j]=nullptr;
    nitro_note[0]=nitro_note[1]=nullptr;
    kb=false;kb_text[0]=0;kb_len=kb_chars=kb_caret=0;kb_shift=kb_page=0;kb_row=1;kb_col=0;kb_x=0.5f;kb_sx=kb_sy=0;
    kb_field=kb_input=kb_pages=kb_hl=kb_destination=kb_measure=kb_bar=nullptr;kb_blink=kb_hold=0;kb_shown[0]=0;kb_style=-1;
    dock=dock_mid=dock_end=title=clock=timer=timer_probe=tile_sub=tile_focus=rule=nullptr;std::snprintf(timer_shown,sizeof timer_shown,"\x01");probe_wait=0;timer_w=0;
    pill::preset(2);
    card=live_background=live_icon=live_time=live_eye=live_count=live_mic=nullptr;
    for(void*& w:live_time_probes)w=nullptr;
    for(void*& w:live_count_probes)w=nullptr;
    live_time_len=live_count_len=live_probe_wait=0;live_time_w=live_count_w=0;
    live_ready_corner=-1;live_ready_width=-1;live_req_corner=-1;live_req_width=-1;
    live_background_ready=false;live_io_in_flight=false;live_retry_at=0;live_retry_delay=kLiveRetryMin;
    live_image_path[0]=0;
    live_io_state.store(0,std::memory_order_relaxed);live_io_req=LiveRasterReq{};live_io_res=LiveRasterRes{};
    live_want_gen=0;live_want_pending=false;live_want_req=LiveRasterReq{};
    for(int i=0;i<kRows;i++)row_bg[i]=row_avatar[i]=row_ring[i]=row_name[i]=row_icon[i]=nullptr;
    for(int i=0;i<kTiles;i++)tile[i]=tile_icon[i]=tile_label[i]=nullptr;
    for(int i=0;i<4;i++)hint_icon[i]=hint_text[i]=nullptr;
    for(int i=0;i<kTalkRows;i++)talk_avatar[i]=talk_ring[i]=talk_name[i]=talk_bars[i]=nullptr;
}

bool build(Builder& b){
    pill::preset(2);
    // A: the panel, back to front.
    dock=image(b,{kDockX,kDockY,kDockW,40},"dock_top");
    dock_mid=image(b,{kDockX,kDockY+40,kDockW,kDockH-80},"dock_mid");
    dock_end=image(b,{kDockX,kDockY+kDockH-40,kDockW,40},"dock_bottom");
    title=label(b,{kDockX+37,kTitleY,kDockW-74-170,kTitleH},32,1,kWhite); // the call page's: under the tabs, with the timer at its right
    clock=image(b,{kRowX+kRowW-130-34,kTitleY,26,26},"clock");
    if(clock)b.set_tint(clock,kDim);
    timer=label(b,{kRowX+kRowW-130,kTitleY+12,130,kTitleH},25,3,kDim,2); // right-aligned; placed by place_timer
    timer_probe=label(b,{kRowX,kTitleY,300,kTitleH},25,3,Color{1,1,1,0}); // inkless: measures the widest timer text
    b.set_text_valign(title,1);b.set_text_valign(timer,1); // accepted on 13.00, no visible effect: kept so every load matches the measured state
    for(int i=0;i<kRows;i++){
        const float y=kRowY+kRowStep*i;
        row_bg[i]=image(b,{kRowX,y,kRowW,kRowH},"row");
        row_avatar[i]=b.add_image({kRowX+16,y+13,kAvatar,kAvatar},"");
        row_ring[i]=image(b,{kRowX+16,y+13,kAvatar,kAvatar},"ring");
        row_name[i]=label(b,{kRowX+150,y+40,280,52},27,3,kWhite);
        row_icon[i]=image(b,{kRowX+kRowW-66,y+48,36,36},"bars");
    }
    const char* icons[kTiles]={"mic","headphones","golive","leave"};
    const char* tiles[kTiles]={"tile","tile","tile_live","tile_leave"};
    const Rect at{0,0,1,1}; // place() puts them under the rows
    for(int i=0;i<kTiles;i++){
        tile[i]=image(b,at,tiles[i]);
        tile_icon[i]=image(b,at,icons[i]);
        if(i==3&&tile_icon[i])b.set_tint(tile_icon[i],kLeaveInk);
        tile_label[i]=label(b,at,19,3,i==3?kLeaveInk:kWhite,1);
    }
    tile_sub=label(b,at,14,0,kWhite,1);
    tile_focus=image(b,at,"tile_focus");
    rule=image(b,at,"line");
    const char* glyphs[4]={"glyph_cross","glyph_circle","chip_options","glyph_square"};
    const char* words[4]={"Select","Close","Settings","Chat"};
    for(int i=0;i<4;i++){
        hint_icon[i]=image(b,at,glyphs[i]);
        hint_text[i]=label(b,at,21,3,kText,0,words[i]);
    }

    for(void*& w:combo_note)w=label(b,{kRowX+22,kItemY,kRowW-44,32},23,0,kDim);
    // The mini settings, back to front (placed in render_settings).
    chip_l1=image(b,at,"chip_l1");chip_r1=image(b,at,"chip_r1");
    for(int i=0;i<kTabCount;i++){
        // Reuse the same rounded pill art, stretched to each name's width.
        tab_pill[i]=image(b,at,"pill_96");
        tab_word[i]=label(b,at,18,3,kWhite,1,kTabs[i].name);}
    for(int i=0;i<kSettingRows;i++){
        set_bg[i]=image(b,at,"setting_row");
        set_name[i]=label(b,at,22,3,kWhite);
        set_value[i]=label(b,at,21,0,kText,2);
        set_chevron[i]=image(b,at,"chevron_down");
        if(set_chevron[i])b.set_tint(set_chevron[i],kDim);
        set_toggle[i]=image(b,at,"toggle_off");}
    for(int i=0;i<kSliders;i++){
        slider_track[i]=image(b,at,"slider_track");slider_fill[i]=image(b,at,"slider_fill");
        slider_knob[i]=image(b,at,"slider_knob");}
    set_focus=image(b,at,"setting_focus");
    drop_bg=image(b,at,"dropdown_3");drop_on=image(b,at,"option_on");drop_check=image(b,at,"check");
    for(int j=0;j<kOptions;j++)drop_word[j]=label(b,at,21,3,kWhite);
    nitro_note[0]=label(b,at,19,3,kText,0,"Needs Nitro or a boosted server");
    nitro_note[1]=label(b,at,19,0,kDim);
    for(void* w:set_name)if(!w)return false;
    for(void* w:drop_word)if(!w)return false;

    // LIVE pill, independent of the talking card (placed in place_live).
    live_background=b.add_image(at,"");live_icon=image(b,at,"golive");
    const float live_size=pill::get(pill::FontSize);const int live_weight=int(pill::get(pill::FontWeight));
    const auto live_ink=pill_color(pill::TextR,pill::TextG,pill::TextB,pill::TextAlpha);
    live_time=label(b,at,live_size,live_weight,live_ink,int(pill::get(pill::TimeAlign)));
    live_eye=image(b,at,"eye");live_count=label(b,at,live_size,live_weight,live_ink,1);
    live_mic=image(b,at,"mic");
    if(live_icon)b.set_tint(live_icon,pill_color(pill::LiveR,pill::LiveG,pill::LiveB,pill::LiveAlpha));
    if(live_eye)b.set_tint(live_eye,pill_color(pill::EyeR,pill::EyeG,pill::EyeB,pill::EyeAlpha));
    for(int i=0;i<10;i++){
        live_time_probes[i]=label(b,{0,0,512,96},live_size,live_weight,Color{1,1,1,0});
        live_count_probes[i]=label(b,{0,0,256,96},live_size,live_weight,Color{1,1,1,0});
        if(!live_time_probes[i]||!live_count_probes[i])return false;
    }
    b.set_text_valign(live_time,2);b.set_text_valign(live_count,2);

    // C: the talking-only card.
    card=image(b,{kCardX,kCardY,kCardW,148},"glance_2");
    for(int i=0;i<kTalkRows;i++){
        const float c=kCardY+44+60.0f*i;
        talk_avatar[i]=b.add_image({kCardX+27,c-25,50,50},"");
        talk_ring[i]=image(b,{kCardX+24,c-28,56,56},"ring_small");
        talk_name[i]=label(b,{kCardX+91,c-18,160,36},21,3,kWhite);
        talk_bars[i]=image(b,{kCardX+256,c-15,30,30},"bars");
        if(talk_bars[i])b.set_tint(talk_bars[i],kCoral);
    }

    // The tabs, Chat and Mentions (placed in render_pages).
    tabs_bg=image(b,{kRowX,kStripY,kRowW,kStripH},"tabs_bg");
    tab_on=image(b,at,"tab_on");
    for(int i=0;i<kPages;i++)page_word[i]=label(b,at,24,3,kDim,1,kPageNames[i]);
    tab_badge=image(b,at,"badge_dot");
    tab_count=label(b,at,18,1,kWhite,1);
    head_icon=image(b,at,"hash_icon");
    head_title=label(b,at,32,1,kWhite);
    head_sub=label(b,at,20,0,kDim);
    for(MsgRow& r:mrow){
        r.bg=image(b,at,"msg_row");
        r.avatar=b.add_image(at,"");
        r.name=label(b,at,25,3,kWhite);
        r.time=label(b,at,19,0,kDim,2);
        r.text=label(b,at,24,0,kText);
        r.chip=image(b,at,"chip_you");
        r.loc=label(b,at,19,0,kDim);}
    men_focus=image(b,at,"men_focus");
    for(void*& line:reader_line)line=label(b,at,kReaderSize,0,kText);reader_hint=label(b,at,18,0,kDim);
    in_field=image(b,at,"chat_field");
    in_text=label(b,at,24,0,kDim);
    in_kb=image(b,at,"kb_glyph");
    if(in_kb)b.set_tint(in_kb,kDim);
    empty_text=label(b,at,26,3,kDim,1);
    chat_position=label(b,at,19,0,kDim); // R20-18

    // The keyboard, on top of everything (placed in render_kb).
    kb_field=image(b,{kKbX,kKbFieldY,kKbW,kKbFieldH},"kb_field");
    kb_destination=label(b,{kKbX+28,kKbFieldY+3,kKbW-56,25},20,0,kDim);
    kb_input=label(b,{kKbX+28,kKbFieldY+28,kKbW-56,40},30,3,kWhite);
    kb_pages=image(b,{kKbX,kKbY,kKbW,kKbH},"kb_lower");
    kb_hl=image(b,at,"kb_hl_1");
    kb_measure=label(b,{kKbTextX,kKbFieldY+28,kKbW-56,40},kKbTextSize,3,Color{1,1,1,0});
    kb_bar=image(b,at,"kb_caret");if(kb_bar)b.set_tint(kb_bar,kCoral);

    // Text is the overlay's job; pictures may be missing on a firmware without ImageBox.
    if(!title||!timer||!tile_sub||!live_time||!live_count)return false;
    for(void* w:row_name)if(!w)return false;
    for(void* w:tile_label)if(!w)return false;
    for(void* w:talk_name)if(!w)return false;
    if(!kb_input||!head_title||!in_text||!empty_text||!tab_count||!reader_hint||!chat_position)return false;
    for(void* line:reader_line)if(!line)return false;
    for(const MsgRow& r:mrow)if(!r.name||!r.time||!r.text||!r.loc)return false;
    for(void* w:page_word)if(!w)return false;
    for(void* w:combo_note)if(!w)return false;
    render(b);
    return true;
}

namespace {
bool audio_option_present(int dir,const AudioOption& d){
    if(dir<0||dir>1)return false;
    const AudioList& list=st.audio[dir];
    for(int i=0;i<list.count;i++){
        const AudioOption& o=list.options[i];
        if(o.choice==d.choice&&(d.choice!=4||(o.vid==d.vid&&o.pid==d.pid)))return true;
    }
    return false;
}
// cmd.bin holds one command: wait for the core's echoed identity before the next write.
void send_audio(Builder& b){
    if(!audio_pick.active)return;
    if(frame_now>=audio_pick.until||!st.audio_wire||!audio_option_present(audio_pick.direction,audio_pick.device)){
        audio_pick.active=false;return;
    }
    if(frame_now<audio_pick.next)return;
    const AudioOption& d=audio_pick.device;
    char command[48];
    bool final_step=false;
    if(d.choice==4&&st.audio_vid[audio_pick.direction]!=d.vid)std::snprintf(command,sizeof command,"set usb_%s_vid %d",audio_pick.direction?"out":"in",d.vid);
    else if(d.choice==4&&st.audio_pid[audio_pick.direction]!=d.pid)std::snprintf(command,sizeof command,"set usb_%s_pid %d",audio_pick.direction?"out":"in",d.pid);
    else{
        std::snprintf(command,sizeof command,"set %s %d",audio_pick.direction?"speaker":"microphone",d.choice);
        final_step=true;
    }
    if(b.send(command)&&final_step)audio_pick.active=false;
    audio_pick.next=frame_now+30;
}

void apply(int s,int v,Builder& b){
    const Setting& set=kSettings[s];
    v=v<set.min?set.min:v>set.max?set.max:v;
    if(v==st.set[s])return;
    st.set[s]=v;
    pending[s]={v,frame_now+kPendingFrames};
    char command[48];std::snprintf(command,sizeof command,"set %s %d",set.key,v);
    b.send(command);
    if(s==5)b.set_hold((v+3)*100);
    if(s==kOpenMode||s==kOpenCombo)b.set_open(st.set[kOpenMode],std::uint32_t(st.set[kOpenCombo]));
}

// Typing. ponytail: no caret blink, no key repeat.
void kb_type(const char* s){
    const int n=int(std::strlen(s));
    if(kb_chars>=kKbMax||kb_len+n>int(sizeof kb_text)-1)return;
    std::memmove(kb_text+kb_caret+n,kb_text+kb_caret,std::size_t(kb_len-kb_caret+1));
    std::memcpy(kb_text+kb_caret,s,std::size_t(n));
    kb_len+=n;kb_caret+=n;kb_chars++;
    if(kb_shift==1&&n==1&&s[0]>='A'&&s[0]<='Z')kb_shift=0; // one-shot: used by a letter
}
void kb_erase(){
    if(!kb_caret)return;
    const int p=cp_before(kb_text,kb_caret);
    std::memmove(kb_text+p,kb_text+kb_caret,std::size_t(kb_len-kb_caret+1));
    kb_len-=kb_caret-p;kb_caret=p;kb_chars--;
}
void kb_move_caret(int dir){
    if(dir<0&&kb_caret)kb_caret=cp_before(kb_text,kb_caret);
    else if(dir>0&&kb_caret<kb_len){int n;cp_at(kb_text,kb_caret,&n);kb_caret+=n;}
}
void kb_shift_key(){if(!kb_page)kb_shift=kb_shift==0?1:kb_shift==1?2:0;} // twice in a row: caps lock

void kb_send(Builder& b){
    if(!kb_len||!kb_channel[0])return;
    if(!b.send_text(kb_text,kb_channel))return;
    kb_clear_draft_slot(kb_channel);
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0;kb_shift=0;kb_page=0;
    kb=false;
}

void kb_press(Builder& b){
    if(kb_row<4){char one[2];kb_type(key_text(kb_row,kb_col,one));return;}
    switch(kFuncs[kb_col].fn){
    case Fn::shift:kb_shift_key();break;
    case Fn::page:kb_page^=1;break;
    case Fn::space:kb_type(" ");break;
    case Fn::back:kb_erase();break;
    case Fn::left:kb_move_caret(-1);break;
    case Fn::right:kb_move_caret(1);break;
    case Fn::send:kb_send(b);break;}
}

// The keyboard's buttons (the panel stays captured; Options taps do nothing here).
void kb_pad(std::uint32_t down,float lx,float ly,Builder& b){
    if(down&kCircle){kb=false;render(b);return;}
    int dx=((down&kRight)?1:0)-((down&kLeft)?1:0),dy=((down&kDown)?1:0)-((down&kUp)?1:0);
    // The stick: a step at once, then steps while held (after 300 ms; faster the further it
    // is pushed), along its stronger axis. Up is negative. The D-pad repeats in the engine.
    const float ax=lx<0?-lx:lx,ay=ly<0?-ly:ly,big=ax>ay?ax:ay;
    int sx=0,sy=0;
    if(big>kStickMove){if(ax>=ay)sx=lx<0?-1:1;else sy=ly<0?-1:1;}
    if(sx||sy){
        if(sx!=kb_sx||sy!=kb_sy){kb_sx=sx;kb_sy=sy;kb_hold=0;dx+=sx;dy+=sy;}
        else{const int every=big>0.95f?4:big>0.8f?6:9;if(++kb_hold>=18&&(kb_hold-18)%every==0){dx+=sx;dy+=sy;}}}
    else if(big<kStickRest){kb_sx=kb_sy=0;kb_hold=0;}
    dx=dx<0?-1:dx>0?1:0;dy=dy<0?-1:dy>0?1:0;
    if(!down&&!dx&&!dy)return;
    kb_blink=0;
    if(dx){const int n=key_count(kb_row);kb_col=((kb_col+dx)%n+n)%n;kb_x=key_center(kb_row,kb_col);}
    if(dy){const int r=kb_row+dy;if(r>=0&&r<5){kb_row=r;kb_col=key_near(r,kb_x);}}
    if(down&kSquare)kb_erase();
    if(down&kTriangle)kb_type(" ");
    if(down&kL1)kb_move_caret(-1);
    if(down&kR1)kb_move_caret(1);
    if(down&kL2)kb_shift_key();
    if(down&kCross)kb_press(b);
    if(down&kR2)kb_send(b);
    if(!kb){render(b);return;} // sent
    if(!(down&~(kLeft|kUp|kRight|kDown))){place_hl(b);show(b,kb_bar,true);return;} // a move only
    render_kb(b);
}

void mark_mentions_seen(Builder& b){
    if(open&&!settings&&page==2&&chat.unseen>0){chat.unseen=0;b.send("seen");}
}

// The mini settings' buttons. ponytail: the D-pad only; the stick moves the call page's tiles.
void settings_pad(std::uint32_t down,Builder& b){
    if(settings_help){
        if(down&kCircle){settings_help=false;render(b);}
        return;
    }
    if((down&kTriangle)&&!expanded&&selected_help()){
        settings_help=true;render(b);return;
    }
    const Tab& t=kTabs[tab];
    const int s=setting_at(t,row);
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    const int change=((down&kRight)?1:0)-((down&kLeft)?1:0);
    if(expanded){
        if(!can_open(s)){expanded=false;render(b);return;}
        const char* names[kOptions];int current=0;
        const int count=choices(s,names,current);
        if(!count){expanded=false;render(b);return;}
        if(option<0)option=0;
        if(option>=count)option=count-1;
        // Above 720p · 30 fps the note under the choices says what it needs; one Select picks.
        if(down&kCircle)expanded=false;
        else if(move&&count)option=((option+move)%count+count)%count;
        else if(down&kCross){
            if(s==kInput||s==kOutput){
                const int dir=s==kOutput;
                if(option>=0&&option<st.audio[dir].count){
                    const AudioOption d=st.audio[dir].options[option];
                    if(d.choice==4){audio_pick={true,dir,d,frame_now,frame_now+600};send_audio(b);}
                    else{
                        audio_pick.active=false;
                        char command[48];std::snprintf(command,sizeof command,"set %s %d",dir?"speaker":"microphone",d.choice);
                        b.send(command);}
                }
            }
            else if(s>=0)apply(s,kSettings[s].min+option,b);
            else{
                char command[48];
                if(option>=st.devices)std::snprintf(command,sizeof command,"bt disconnect");
                else std::snprintf(command,sizeof command,"bt connect %s",st.dev_addr[option]);
                if(option>=st.devices||std::strcmp(st.dev_addr[option],st.connected))b.send(command);}
            expanded=false;}
        render(b);return;}
    if(down&kCircle){settings=false;mark_mentions_seen(b);render(b);return;}
    const int switch_tab=((down&kR1)?1:0)-((down&kL1)?1:0);
    if(switch_tab){tab=((tab+switch_tab)%kTabCount+kTabCount)%kTabCount;row=0;render(b);return;}
    const int n=rows_in(t);
    if(move&&n)row=((row+move)%n+n)%n;
    if(s>=0&&change){
        const Kind k=kind_of(s);
        if(k==Kind::slider||k==Kind::stepper)apply(s,st.set[s]+change,b);}
    if(down&kCross){
        if(s==kSetButtons){
            recording=true;recorder=ButtonRecorder{};combo_status="";
            pending[kOpenMode]=Pending{};pending[kOpenCombo]=Pending{};
            b.set_recording(true);
        }else if(s==kBluetooth){
            st.bt_on=!st.bt_on;
            pending[kSettingCount]={st.bt_on,frame_now+kPendingFrames*4}; // the adapter takes a few seconds
            b.send(st.bt_on?"bt on":"bt off");}
        else if(s>=0&&kind_of(s)==Kind::toggle)apply(s,!st.set[s],b);
        else if(can_open(s)){
            const char* names[kOptions];int current=0;
            const int count=choices(s,names,current);
            if(count>0){expanded=true;option=(current>=0&&current<count)?current:0;}}}
    if(move||change||(down&kCross))render(b);
}
}  // namespace

void on_gesture(Gesture gesture,Builder& b){
    if(gesture==Gesture::ForcedClose){
        recording=record_release=false;recorder=ButtonRecorder{};
        combo_save=recorded_combo=0;combo_next=combo_deadline=0;combo_status="";
        b.set_recording(false);
        open=false;
    }else{
        if(recording||record_release)return;
        if(!open&&st.state=='x')return; // the core is gone: nothing to show or do
        open=!open;
    }
    close_reader(b);close_picker();if(pend_auto){clear_pending_chat();latest_pending=false;}
    focus=0;stick=0;settings=false;settings_help=false;expanded=false;kb=false;page=0; // the draft stays
    b.set_capture(open);
    render(b);
}

// Switches the tab. Mentions seen: the badge goes and the core is told.
void set_page(int to,Builder& b){
    if(to!=page){reveal=2;pill_from=pill_x<0?pill_target():pill_x;slide_t=0;}
    close_reader(b);close_picker();if(pend_auto){clear_pending_chat();latest_pending=false;}
    page=to;
    mark_mentions_seen(b);
    render(b);
}

void open_kb(const char* channel,const char* name,Builder& b){
    const char* next_chan=channel?channel:"";
    const char* next_name=name?name:"";
    if(std::strcmp(kb_channel,next_chan)!=0){
        kb_save_draft(kb_channel);
        kb_load_draft(next_chan);
        kb_shift=0;kb_page=0;
    }
    if(!next_chan[0])return;
    kb=true;std::snprintf(kb_channel,sizeof kb_channel,"%s",next_chan);std::snprintf(kb_title,sizeof kb_title,"%s",next_name);
    kb_x=key_center(kb_row,kb_col);render(b);
}

// R20-17: page requests fit existing 47-byte Command payload.
void request_targets(int offset,Builder& b){
    if(offset<0||offset>100000||offset%4)return;
    char command[48];std::snprintf(command,sizeof command,"targets %d",offset);
    if(!b.send(command))return;
    if(pend_auto){clear_pending_chat();latest_pending=false;}
    target_want=offset;picker=true;picker_rev=chat.target_rev;picker_failed=false;
    picker_wait=true;target_sel=0;picker_retry_at=frame_now+60;picker_deadline=frame_now+300;
    render(b);
}
void targets_pad(std::uint32_t down,Builder& b){
    if(down&kCircle){close_picker();render(b);return;}
    if(down&kTriangle){ // reachable unpin: core returns to current voice call/app chat
        if(!b.send("chat back"))return;
        close_picker();clear_pending_chat();pend_auto=true;pend_auto_rev=chat.revision;
        picker_retry_at=frame_now+60;picker_deadline=frame_now+300;
        std::snprintf(pend_title,sizeof pend_title,"Automatic");
        std::snprintf(pend_sub,sizeof pend_sub,"Call or app chat");
        follow_latest();render(b);return;
    }
    if(picker_failed){if(down&(kCross|kSquare))request_targets(target_want,b);return;}
    if(picker_wait)return;
    if((down&kLeft)&&chat.target_offset>0){request_targets(chat.target_offset>4?chat.target_offset-4:0,b);return;}
    if((down&kRight)&&chat.target_offset+4<chat.target_total){request_targets(chat.target_offset+4,b);return;}
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    if(move){target_sel+=move;if(target_sel<0)target_sel=0;if(target_sel>=chat.ntargets)target_sel=chat.ntargets?chat.ntargets-1:0;render(b);}
    if((down&kCross)&&target_sel>=0&&target_sel<chat.ntargets&&!chat.targets[target_sel].readonly){
        const Target& t=chat.targets[target_sel];char command[48];
        std::snprintf(command,sizeof command,"target %s",t.chan);
        if(!b.send(command))return;
        std::snprintf(pend_chan,sizeof pend_chan,"%s",t.chan);std::snprintf(pend_title,sizeof pend_title,"%s",t.title);
        std::snprintf(pend_sub,sizeof pend_sub,"%s",t.sub);
        close_picker();pend_auto=false;follow_latest();render(b);
    }
}

// Chat: D-pad selects and scrolls; R2 jumps latest; Triangle types; Square picks destination.
void chat_pad(std::uint32_t down,Builder& b){
    // R20-18: selection moves within viewport, then scrolls at its edges.
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    if(chat_ready()&&chat.n&&(move||(down&kR2))){
        latest_pending=false;
        if(msg_sel<0||msg_sel>=chat.n)msg_sel=chat.n-1;
        if(down&kR2){msg_sel=chat.n-1;scroll=0;}
        else {
            msg_sel+=move;if(msg_sel<0)msg_sel=0;if(msg_sel>=chat.n)msg_sel=chat.n-1;
            const int first=chat.n>kMsgRows+scroll?chat.n-kMsgRows-scroll:0;
            if(msg_sel<first)scroll=chat.n-kMsgRows-msg_sel;
            if(msg_sel>=chat.n-scroll)scroll=chat.n-1-msg_sel;
            if(scroll<0)scroll=0;if(scroll>max_scroll())scroll=max_scroll();
        }
        render(b);
    }
    if((down&kTriangle)&&chat_ready())open_kb(chat.chan,chat.title,b);
    if(down&kSquare)request_targets(0,b); // R20-17
}

// Mentions: D-pad selects; Cross expands reader; Circle collapses; Triangle opens its chat.
void men_pad(std::uint32_t down,Builder& b){
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    if(men_reader){
        if(down&kCircle){close_reader(b);render(b);return;}
        if(move){reader_scroll+=move;render(b);return;}
    }
    if(move&&chat.nmen&&!men_reader){
        const int to=men_sel+move<0?0:men_sel+move>=chat.nmen?chat.nmen-1:men_sel+move;
        if(to!=men_sel){men_sel=to;std::snprintf(men_id,sizeof men_id,"%s",chat.men[to].id);render(b);}}
    if((down&kCross)&&!men_reader&&men_sel>=0&&men_sel<chat.nmen){
        const Men& m=chat.men[men_sel];char command[48];
        std::snprintf(command,sizeof command,"read %s",m.id);
        if(b.send(command)){men_reader=true;reader_failed=false;reader_deadline=frame_now+180;reader_retry_at=frame_now+60;reader_scroll=0;std::snprintf(men_id,sizeof men_id,"%s",m.id);render(b);}
        return;
    }
    if((down&kTriangle)&&men_reader&&men_sel>=0&&men_sel<chat.nmen){
        const Men& m=chat.men[men_sel];
        char command[64];
        if(std::snprintf(command,sizeof command,"chat %s %s",m.chan,m.id)>=48)return; // cmd.bin holds 47
        if(!b.send(command))return;
        close_reader(b,true);clear_pending_chat();latest_pending=false;
        std::snprintf(pend_chan,sizeof pend_chan,"%s",m.chan);
        char server[80],chan[80];split_place(m.place,server,sizeof server,chan,sizeof chan);
        std::snprintf(pend_title,sizeof pend_title,"%s",chan[0]?chan:m.name);
        std::snprintf(pend_sub,sizeof pend_sub,"%s",server[0]?server:"Direct message");
        scroll=0;msg_sel=-1;last_focus[0]=0;
        set_page(1,b);}
}

void on_pad(std::uint32_t down,float lx,float ly,Builder& b){
    if(!open||recording||record_release||combo_save)return;
    const bool repeated=down&kPadRepeat;down&=~kPadRepeat; // the engine's repeat of a held button
    if(kb){kb_pad(down,lx,ly,b);return;}
    if(down&kOptionsButton){close_reader(b);settings=!settings;settings_help=false;tab=row=0;expanded=false;mark_mentions_seen(b);render(b);return;}
    if(settings){settings_pad(down,b);return;}
    if(page==1&&picker&&(down&kCircle)){targets_pad(down,b);return;}
    if(page==2&&men_reader&&(down&kCircle)){men_pad(down,b);return;}
    if(down&kCircle){on_gesture(Gesture::Chord,b);return;}
    if(down&(kL1|kR1)){ // a held L1/R1 does not cycle the tabs: only new presses switch
        const int by=((down&kR1)?1:0)-((down&kL1)?1:0);
        if(by&&!repeated){set_page((page+by+kPages)%kPages,b);return;}
        if(repeated)return;}
    if(page==1){if(picker)targets_pad(down,b);else chat_pad(down,b);return;}
    if(page==2){men_pad(down,b);return;}
    const int dir=lx<-kStickMove?-1:lx>kStickMove?1:0;
    const int step=(dir&&dir!=stick?dir:0)+((down&(kRight|kDown))?1:0)-((down&(kLeft|kUp))?1:0);
    if(dir||(lx>-kStickRest&&lx<kStickRest))stick=dir;
    if(step){focus=((focus+step)%kTiles+kTiles)%kTiles;render(b);}
    if((down&kCross)&&(st.state=='c'||st.state=='j'))b.send(kCommands[focus]);
}

// The core is gone (state x): close an open panel so the game gets its pad back.
void go_inert(Builder& b){
    close_reader(b);close_picker();clear_pending_chat();latest_pending=false;
    recording=record_release=false;combo_save=0;b.set_recording(false);
    if(!open)return;
    open=settings=settings_help=expanded=kb=false;
    b.set_capture(false);
}

void on_text(const char* line,Builder& b){
    // Only the beat changed (the digit after the state, every second): alive, nothing to draw.
    char now[2048];
    std::snprintf(now,sizeof now,"%s",line?line:"");
    if(now[0]&&now[1]&&now[2]&&now[3]>='0'&&now[3]<='9')std::memmove(now+3,now+4,std::strlen(now+4)+1);
    const bool same=!std::strcmp(now,seen);
    std::snprintf(seen,sizeof seen,"%s",now);
    bool pending_expired=false;
    for(const Pending& p:pending)if(p.until&&frame_now>=p.until){pending_expired=true;break;}
    if(same&&!combo_save&&!pending_expired&&st.state!='x'){alive_at=frame_now;return;}
    const int hold=st.set[5];
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,3); // state parse
    if(!parse(line,st))return;
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,4); // parsed; reconcile UI state
    // Only the actual core echo acknowledges a save, before optimistic values merge.
    if(combo_save==1&&st.set[kOpenCombo]==recorded_combo){combo_save=2;combo_next=0;}
    if(combo_save==2&&st.set[kOpenMode]==1){combo_save=0;combo_status="Buttons saved";}
    alive_at=frame_now;
    for(int i=0;i<kSettingCount;i++){ // confirmed, or given up on: the core's value again
        Pending& p=pending[i];
        if(!p.until)continue;
        if(frame_now>=p.until||st.set[i]==p.value)p.until=0;else st.set[i]=p.value;}
    Pending& bt=pending[kSettingCount];
    if(bt.until){if(frame_now>=bt.until||st.bt_on==(bt.value!=0))bt.until=0;else st.bt_on=bt.value!=0;}
    if(audio_pick.active&&(!st.audio_wire||!audio_option_present(audio_pick.direction,audio_pick.device)))
        audio_pick.active=false;
    if(expanded){
        const int s=setting_at(kTabs[tab],row);
        if(!can_open(s))expanded=false;
        else{
            const char* names[kOptions];int current=0;
            const int count=choices(s,names,current);
            if(!count)expanded=false;
            else if(option<0)option=0;
            else if(option>=count)option=count-1;
        }
    }
    if(row>=rows_in(kTabs[tab])){row=rows_in(kTabs[tab])-1;expanded=false;}
    if(st.set[5]!=hold)b.set_hold((st.set[5]+3)*100);
    b.set_open(st.set[kOpenMode],std::uint32_t(st.set[kOpenCombo]));
    if(st.state=='x')go_inert(b);
    if(st.state!='c'&&st.state!='j'&&!kb_channel[0])kb=false; // the draft stays
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,5); // widget updates
    render(b);
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,6); // widget updates returned
}

// A new chat feed: the chat's messages and the mentions. The view stays on what it showed.
void on_chat(const char* feed,Builder& b){
    const int was_account=chat.account_epoch;
    char selected[24]="";const bool follow=scroll==0&&(latest_pending||msg_sel<0||msg_sel==chat.n-1);
    if(msg_sel>=0&&msg_sel<chat.n)std::snprintf(selected,sizeof selected,"%s",chat.msgs[msg_sel].id);
    char anchor[24]="",sel[24]="";
    if(scroll>0&&chat.n>scroll)std::snprintf(anchor,sizeof anchor,"%s",chat.msgs[chat.n-1-scroll].id);
    std::snprintf(sel,sizeof sel,"%s",men_id);
    char was_chan[24];std::snprintf(was_chan,sizeof was_chan,"%s",chat.chan);
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,3); // chat parse
    if(!parse_chat(feed,chat))return;
    const bool account_changed=was_account>0&&chat.account_epoch>0&&was_account!=chat.account_epoch;
    if(account_changed){
        close_reader(b,true);close_picker();clear_pending_chat();latest_pending=false;
        kb=false;kb_text[0]=0;kb_len=kb_chars=kb_caret=0;kb_channel[0]=kb_title[0]=0;
        for(KbDraft& d:kb_drafts)d=KbDraft{};
        kb_draft_clock=0;
    }
    else if(picker){
        if(chat.targets_loaded&&chat.target_rev!=picker_rev){picker_wait=picker_failed=false;picker_retry_at=picker_deadline=0;}
        else if(!picker_wait&&!picker_failed&&!chat.targets_loaded)close_picker();
    }
    if(target_sel<0)target_sel=0;
    if(target_sel>=chat.ntargets)target_sel=chat.ntargets?chat.ntargets-1:0;
    if(pend_auto&&chat.revision!=pend_auto_rev)clear_pending_chat();
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,4); // parsed; reconcile selection
    if(std::strcmp(was_chan,chat.chan)){scroll=0;msg_sel=chat.n-1;}
    else {
        int found=-1;
        for(int i=0;i<chat.n;i++)if(!std::strcmp(chat.msgs[i].id,selected)){found=i;break;}
        msg_sel=follow?chat.n-1:found>=0?found:(msg_sel<chat.n?msg_sel:chat.n-1);
    }
    if(std::strcmp(was_chan,chat.chan))scroll=0;
    else if(anchor[0]){
        scroll=0;
        for(int i=0;i<chat.n;i++)if(!std::strcmp(chat.msgs[i].id,anchor)){scroll=chat.n-1-i;break;}}
    if(!latest_pending&&chat.focus[0]&&std::strcmp(chat.focus,last_focus)){ // Open chat: the mentioned message shows, with what follows it
        for(int i=0;i<chat.n;i++)if(!std::strcmp(chat.msgs[i].id,chat.focus)){
            msg_sel=i;scroll=chat.n-1-(i+1<chat.n?i+1:i);break;}}
    std::snprintf(last_focus,sizeof last_focus,"%s",chat.focus);
    if(scroll>max_scroll())scroll=max_scroll();
    if(msg_sel>=0&&msg_sel<chat.n){
        const int first=chat.n>kMsgRows+scroll?chat.n-kMsgRows-scroll:0;
        if(msg_sel<first)scroll=chat.n-kMsgRows-msg_sel;
        if(msg_sel>=chat.n-scroll)scroll=chat.n-1-msg_sel;
        if(scroll>max_scroll())scroll=max_scroll();if(scroll<0)scroll=0;
    }
    if(pend_chan[0]&&!std::strcmp(chat.chan,pend_chan))clear_pending_chat(); // it arrived
    if(latest_pending&&chat.revision!=latest_revision&&!chat.focus[0]&&!loading())latest_pending=false;
    men_sel=0;bool found_mention=false;
    for(int i=0;i<chat.nmen;i++)if(!std::strcmp(chat.men[i].id,sel)){men_sel=i;found_mention=true;break;}
    if(!found_mention&&men_reader)close_reader(b);
    if(men_reader&&!std::strcmp(chat.reader_id,men_id))reader_failed=false;
    if(chat.nmen)std::snprintf(men_id,sizeof men_id,"%s",chat.men[men_sel].id);else{men_id[0]=0;men_top=0;}
    mark_mentions_seen(b); // read as they come in while Mentions is visible
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,5); // widget updates
    render(b);
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,6); // widget updates returned
}

void on_tick(std::uint64_t frame,Builder& b){
    frame_now=frame;
    if(recording){
        const auto previous=recorder.combo;
        const int result=recorder.poll(b.held_buttons(),b.now_ms());
        if(result){
            recording=false;record_release=true;
            if(result<0)combo_status="Recording cancelled";
            else{recorded_combo=result;combo_save=1;combo_next=0;combo_deadline=frame_now+600;combo_status="Saving buttons...";}
        }
        if(result||previous!=recorder.combo)render(b);
    }
    if(record_release&&!b.held_buttons()){record_release=false;b.set_recording(false);render(b);}
    if(pend_auto&&!settings){
        if(frame_now>=picker_deadline){
            clear_pending_chat();latest_pending=false;std::snprintf(chat.send_error,sizeof chat.send_error,"Auto not confirmed. Open Chats.");render(b);
        }else if(frame_now>=picker_retry_at&&!combo_save&&!audio_pick.active){
            b.send("chat back");picker_retry_at=frame_now+60;
        }
    }
    if(picker&&picker_wait&&!settings){
        if(frame_now>=picker_deadline){picker_wait=false;picker_failed=true;render(b);}
        else if(frame_now>=picker_retry_at&&!combo_save&&!audio_pick.active){
            char command[48];std::snprintf(command,sizeof command,"targets %d",target_want);
            b.send(command);picker_retry_at=frame_now+60;
        }
    }
    if(men_reader&&std::strcmp(chat.reader_id,men_id)&&!settings){
        if(!reader_failed&&frame_now>=reader_deadline){reader_failed=true;render(b);}
        else if(!reader_failed&&frame_now>=reader_retry_at&&!combo_save&&!audio_pick.active){
            char command[48];std::snprintf(command,sizeof command,"read %s",men_id);
            b.send(command);reader_retry_at=frame_now+60;
        }
    }
    if(combo_save){
        if(frame_now>=combo_deadline){combo_save=0;combo_status="Save failed. Retry";render(b);}
        else if(frame_now>=combo_next){
            char command[48];std::snprintf(command,sizeof command,"set %s %d",combo_save==1?"overlay_combo":"overlay_open",combo_save==1?recorded_combo:1);
            b.send(command);combo_next=frame_now+60;}
    }else send_audio(b);
    if(open&&slide_t<kSlide){ // the tab highlight slides to its tab
        const float t=float(++slide_t)/kSlide,e=1-(1-t)*(1-t);
        pill_x=pill_from+(pill_target()-pill_from)*e;
        b.set_rect(tab_on,{pill_x,kStripY+4,167,56});}
    if(reveal&&open&&!--reveal)render(b); // the content, laid out by now
    poll_live_io(b);
    if(!open&&st.state!='x'&&st.live[0]&&!live_io_in_flight&&!live_want_pending&&live_retry_at&&frame_now>=live_retry_at)
        place_live(b);
    if(live_probe_wait&&!open&&st.state!='x'&&st.live[0]&&!--live_probe_wait){
        float tw=0,cw=0;
        for(int i=0;i<10;i++){
            const float t=b.text_width(live_time_probes[i]),c=b.text_width(live_count_probes[i]);
            if(std::isfinite(t)&&t>tw&&t<400)tw=t;
            if(std::isfinite(c)&&c>cw&&c<200)cw=c;
        }
        if(tw>0)live_time_w=pill::snap(tw+.5f);
        if(cw>0)live_count_w=pill::snap(cw+.5f);
        place_live(b);
    }
    if(probe_wait&&open&&!--probe_wait){ // the widest timer text, laid out by now
        const float w=b.text_width(timer_probe);
        if(w>0){timer_w=w;place_timer(b);}}
    if(kb&&open&&kb_bar){ // the caret blinks (0.5 s on, 0.5 s off) while no key is pressed
        if(++kb_blink>=30&&kb_blink%30==0)show(b,kb_bar,(kb_blink/30)%2==0);}
    if(st.state!='x'&&frame_now-alive_at>kStaleFrames){ // no beat: as if the core quit
        st.state='x';
        go_inert(b);
        render(b);}
}

bool pump_io(){
    if(live_io_state.load(std::memory_order_acquire)!=1)return false;
    live_io_res.ok=live_raster_io(live_io_req,live_io_res.path);
    live_io_res.gen=live_io_req.gen;
    live_io_res.corner=live_io_req.corner;
    live_io_res.width=live_io_req.width;
    live_io_state.store(2,std::memory_order_release);
    return true;
}

}}  // namespace oui::app
