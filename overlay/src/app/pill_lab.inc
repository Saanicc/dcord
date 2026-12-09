// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone synthetic Go Live pill. No commands, feeds, core, or session state.
#include "live_pill.hpp"
#include <atomic>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>
#ifndef PILL_LAB_DIR
#define PILL_LAB_DIR "/user/data/dcord/overlay/lab"
#endif
#ifndef PILL_LAB_LOG
#define PILL_LAB_LOG "/user/data/dcord/logs/overlay-worker.log"
#endif

namespace oui { namespace app {
namespace {
namespace lab=pill_lab;
constexpr std::uint32_t kLeft=1,kUp=2,kRight=4,kDown=8,kSquare=0x10,kTriangle=0x20,
    kCircle=0x40,kCross=0x80,kL1=0x400,kR1=0x800,kR2=0x2000;
void art_path(char* out,std::size_t cap,const char* name){
    std::snprintf(out,cap,"/user/data/dcord/overlay/art/%s.png",name);
    struct stat st{};
    FILE* f=::stat(out,&st)==0&&S_ISREG(st.st_mode)&&st.st_size>0?std::fopen(out,"rb"):nullptr;
    if(f)std::fclose(f);
    else std::snprintf(out,cap,"/user/data/homebrew/PPSA99072/assets/overlay/%s.png",name);
}
constexpr const char* kDir=PILL_LAB_DIR;
constexpr Color kWhite{1,1,1,1},kDim{.70f,.74f,.80f,1},kCoral{1,.478f,.349f,1};
void* background=nullptr,*live_icon=nullptr,*time_label=nullptr,*eye=nullptr,*count_label=nullptr,*mic=nullptr;
void* editor=nullptr,*selection=nullptr,*title=nullptr,*range_label=nullptr,*hint=nullptr,*status_label=nullptr;
void* rows[5]{};void* time_probes[10]{};void* count_probes[10]{};
bool editor_visible=true,captured=true,dirty=false,have_shape=false,shape_pending=false;
int selected=0,probe_wait=0;
std::uint64_t started=0,last_change=0,last_raster_attempt=0,shape_since=0,save_retry_at=0,version=0;
unsigned last_second=~0u;
char image_path[160]{},time_text[16]{},count_text[16]{},probe_key[64]{},status[100]="Ready";
float time_width=0,count_width=0;
lab::Shape rendered_shape{},wanted_shape{};

// Bounded background I/O queues (worker thread only via pump_io; UI callbacks never touch disk).
struct LabRasterReq {
    std::uint64_t gen=0,ver=0;
    lab::Shape shape{};
};
struct LabRasterRes {
    std::uint64_t gen=0,ver=0;
    bool ok=false;
    char path[160]{};
    lab::Shape shape{};
};
struct LabSaveReq {
    std::uint64_t gen=0,revision=0;
    float values[lab::Count]{};
};
struct LabSaveRes {
    std::uint64_t gen=0,revision=0;
    bool ok=false;
};
std::atomic<int> lab_raster_state{0}; // 0 idle, 1 queued, 2 done
LabRasterReq lab_raster_req{},lab_raster_want{};
LabRasterRes lab_raster_res{};
std::uint64_t lab_raster_gen=0;
bool lab_raster_pending=false,lab_raster_in_flight=false;
lab::Shape lab_queued_shape{};

std::atomic<int> lab_save_state{0}; // 0 idle, 1 queued, 2 done
LabSaveReq lab_save_req{},lab_save_want{};
LabSaveRes lab_save_res{};
std::uint64_t lab_save_gen=0,edit_revision=0;
bool lab_save_pending=false,lab_save_in_flight=false;

constexpr int kLabRetireSlots=8;
std::atomic<int> lab_retire_state[kLabRetireSlots]{}; // 0 empty, 1 queued
char lab_retire_paths[kLabRetireSlots][160]{};
void queue_retire(const char* p){
    if(!p||!p[0])return;
    for(int i=0;i<kLabRetireSlots;i++){
        if(lab_retire_state[i].load(std::memory_order_acquire)==0){
            std::snprintf(lab_retire_paths[i],sizeof lab_retire_paths[i],"%s",p);
            lab_retire_state[i].store(1,std::memory_order_release);
            return;
        }
    }
}

std::uint64_t lab_now(){
#ifdef PILL_LAB_NOW_MS
    return PILL_LAB_NOW_MS();
#else
    timespec t{};if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
    return std::uint64_t(t.tv_sec)*1000+std::uint64_t(t.tv_nsec)/1000000;
#endif
}
Color color(lab::Id r,lab::Id g,lab::Id b,lab::Id a){const auto c=lab::ink(r,g,b,a);return {c.r,c.g,c.b,c.a};}
bool directory(){
    // Parent normally exists (worker log/request directory). Also support a fresh install.
#ifndef PILL_LAB_HOST
    (void)mkdir("/user/data/dcord",0700);
    (void)mkdir("/user/data/dcord/logs",0700);
    (void)mkdir("/user/data/dcord/overlay",0700);
#endif
    (void)mkdir(kDir,0700);struct stat st{};return stat(kDir,&st)==0&&S_ISDIR(st.st_mode);
}
bool path(char* out,std::size_t n,const char* leaf){
    const int written=std::snprintf(out,n,"%s/%s",kDir,leaf);
    return written>=0&&std::size_t(written)<n;
}
void load(){
    char p[200];if(!path(p,sizeof p,"pill-lab.txt"))return;
    FILE* f=std::fopen(p,"r");if(f){lab::load(f);std::fclose(f);}
}
bool save_io(const LabSaveReq& req){
    char temp[200],dest[200];
    if(!directory()||!path(temp,sizeof temp,"pill-lab.txt.tmp")||!path(dest,sizeof dest,"pill-lab.txt"))return false;
    FILE* f=std::fopen(temp,"w");if(!f)return false;
    bool ok=true;
    for(int i=0;ok&&i<lab::Count;i++)
        if(std::fprintf(f,"%s=%.1f\n",lab::parameters[i].name,double(req.values[i]))<0)ok=false;
    if(std::ferror(f))ok=false;
    if(std::fflush(f)!=0)ok=false;
    if(std::fclose(f)!=0)ok=false;
    if(ok)ok=std::rename(temp,dest)==0;
    if(!ok){std::remove(temp);return false;}
    // Exactly one copyable line per successful save; fixed buffer, checked append.
    static char line[8192];std::size_t at=0;
    for(int i=0;i<lab::Count;i++){
        const auto& p=lab::parameters[i];
        int n=std::snprintf(line+at,sizeof line-at,"%s%s=%.1f",i?" ":"",p.name,double(req.values[i]));
        if(n<0||std::size_t(n)>=sizeof line-at)return false;
        at+=std::size_t(n);
    }
    FILE* log=std::fopen(PILL_LAB_LOG,"a");
    if(log){std::fprintf(log,"PILL_LAB %s\n",line);std::fclose(log);}
    return true;
}
void save_now(){
    dirty=true;
    lab_save_want.gen=++lab_save_gen;
    lab_save_want.revision=edit_revision;
    for(int i=0;i<lab::Count;i++)lab_save_want.values[i]=lab::parameters[i].value;
    lab_save_pending=true;
    lab_save_in_flight=true;
    save_retry_at=0;
    if(lab_save_state.load(std::memory_order_acquire)==0){
        lab_save_req=lab_save_want;
        lab_save_pending=false;
        lab_save_state.store(1,std::memory_order_release);
    }
}
void visible_editor(Builder& b){
    void* parts[]={editor,selection,title,range_label,hint,status_label,rows[0],rows[1],rows[2],rows[3],rows[4]};
    for(void* part:parts)if(part)b.set_visible(part,editor_visible);
}
void render_editor(Builder& b){
    char text[240];
    std::snprintf(text,sizeof text,"Pill lab / %s%s",lab::choice_name(lab::Preset,int(lab::get(lab::Preset))),dirty?" / unsaved":"");
    b.set_text(title,text);
    for(int row=0;row<5;row++){
        const int index=selected+row-2;
        if(index<0||index>=lab::Count){b.set_text(rows[row],"");continue;}
        const auto& p=lab::parameters[index];
        if(lab::choice(lab::Id(index)))std::snprintf(text,sizeof text,"%s    %s (%.0f)",p.name,lab::choice_name(lab::Id(index),int(p.value)),double(p.value));
        else std::snprintf(text,sizeof text,"%s    %.1f",p.name,double(p.value));
        b.set_text(rows[row],text);
    }
    const auto& p=lab::parameters[selected];
    std::snprintf(text,sizeof text,"%d / %d    Range %.1f - %.1f    Step %.1f    L1/R1: %.1f",selected+1,lab::Count,
        double(p.min),double(p.max),double(p.step),double(p.step*10));
    b.set_text(range_label,text);
    std::snprintf(text,sizeof text,"%s | %s",captured?"Controller captured":"Released: hold Options or custom buttons",status);
    b.set_text(status_label,text);visible_editor(b);
}
void style(Builder& b,void* label,float size,int weight,const Color& c,int align=0){
    b.set_text_style(label,size,weight,c,align);b.set_text_valign(label,2);
}
void format_time(){
    const std::uint64_t elapsed=(lab_now()>=started?lab_now()-started:0)/1000;
    const unsigned base=lab::get(lab::LongTime)?3765u:754u;
    const unsigned total=unsigned((elapsed+base)%(100*3600));
    if(lab::get(lab::LongTime)||total>=3600)std::snprintf(time_text,sizeof time_text,"%u:%02u:%02u",total/3600,(total/60)%60,total%60);
    else std::snprintf(time_text,sizeof time_text,"%u:%02u",total/60,total%60);
    std::snprintf(count_text,sizeof count_text,"%d",int(lab::get(lab::Viewers)));
}
void prepare_probes(Builder& b){
    char key[64];const bool measured=lab::get(lab::TimeMode)!=0;
    std::snprintf(key,sizeof key,"%.0f/%.0f/%.0f/%s/%zu",double(lab::get(lab::FontSize)),double(lab::get(lab::FontWeight)),
        double(lab::get(lab::TimeMode)),measured?time_text:"",std::strlen(count_text));
    // Fixed slots change only at digit-format boundaries, not every second.
    if(!measured){const auto n=std::strlen(key);std::snprintf(key+n,sizeof key-n,"/%zu",std::strlen(time_text));}
    if(!std::strcmp(key,probe_key))return;
    std::snprintf(probe_key,sizeof probe_key,"%s",key);
    const float size=lab::get(lab::FontSize);const int weight=int(lab::get(lab::FontWeight));
    for(int digit=0;digit<10;digit++){
        char t[16]{},c[16]{};
        for(std::size_t i=0;time_text[i]&&i<sizeof t-1;i++)t[i]=measured?time_text[i]:time_text[i]==':'?':':char('0'+digit);
        for(std::size_t i=0;count_text[i]&&i<sizeof c-1;i++)c[i]=char('0'+digit);
        b.set_text(time_probes[digit],t);b.set_text(count_probes[digit],c);
        style(b,time_probes[digit],size,weight,{1,1,1,0});style(b,count_probes[digit],size,weight,{1,1,1,0});
    }
    time_width=lab::snap(size*.70f*float(std::strlen(time_text)));
    count_width=lab::snap(size*.70f*float(std::strlen(count_text)));
    probe_wait=3;
}
void measure(Builder& b){
    if(probe_wait<=0||--probe_wait)return;
    float tw=0,cw=0;
    for(int i=0;i<10;i++){
        const float t=b.text_width(time_probes[i]),c=b.text_width(count_probes[i]);
        if(std::isfinite(t)&&t>tw&&t<400)tw=t;
        if(std::isfinite(c)&&c>cw&&c<200)cw=c;
    }
    if(tw>0)time_width=lab::snap(tw+.5f);
    if(cw>0)count_width=lab::snap(cw+.5f);
}
bool raster_image_io(const LabRasterReq& req,char (&next)[160]){
    next[0]=0;
    if(!directory())return false;
    char leaf[64],temp[176];
    std::snprintf(leaf,sizeof leaf,"pill_%llu.png",(unsigned long long)req.ver);
    if(!path(next,sizeof next,leaf))return false;
    const int tn=std::snprintf(temp,sizeof temp,"%s.tmp",next);
    if(tn<0||std::size_t(tn)>=sizeof temp)return false;
    FILE* f=std::fopen(temp,"wb");if(!f)return false;
    bool ok=lab::png(f,req.shape);
    if(std::fflush(f)!=0)ok=false;
    if(std::fclose(f)!=0)ok=false;
    if(ok)ok=std::rename(temp,next)==0;
    if(!ok){std::remove(temp);next[0]=0;return false;}
    return true;
}
void queue_raster(const lab::Shape& shape){
    if(lab_raster_in_flight&&lab::same(shape,lab_queued_shape))return;
    // Time seed avoids reusing an old path after a new payload instance starts.
    if(!version)version=lab_now()*1000;
    lab_queued_shape=shape;lab_raster_in_flight=true;
    lab_raster_want=LabRasterReq{++lab_raster_gen,++version,shape};
    lab_raster_pending=true;
    if(lab_raster_state.load(std::memory_order_acquire)==0){
        lab_raster_req=lab_raster_want;
        lab_raster_pending=false;
        lab_raster_state.store(1,std::memory_order_release);
    }
}
bool poll_lab_io(Builder& b){
    bool changed=false;
    if(lab_raster_state.load(std::memory_order_acquire)==2){
        const LabRasterRes res=lab_raster_res;
        lab_raster_state.store(0,std::memory_order_release);
        if(res.gen==lab_raster_gen){
            lab_raster_in_flight=false;
            if(res.ok&&b.set_image(background,res.path)){
                if(image_path[0]&&std::strcmp(image_path,res.path))queue_retire(image_path);
                std::snprintf(image_path,sizeof image_path,"%s",res.path);
                rendered_shape=res.shape;have_shape=true;
            }else{
                if(res.path[0])queue_retire(res.path);
                std::snprintf(status,sizeof status,"PNG failed: check lab directory / image support");
            }
            changed=true;
        }else if(res.path[0])queue_retire(res.path);
    }
    if(lab_raster_pending&&lab_raster_state.load(std::memory_order_acquire)==0){
        lab_raster_req=lab_raster_want;
        lab_raster_pending=false;
        lab_raster_state.store(1,std::memory_order_release);
    }
    if(lab_save_state.load(std::memory_order_acquire)==2){
        const LabSaveRes res=lab_save_res;
        lab_save_state.store(0,std::memory_order_release);
        if(res.gen==lab_save_gen){
            lab_save_in_flight=false;
            dirty=!res.ok||res.revision!=edit_revision;
            save_retry_at=res.ok?0:lab_now()+1000; // Save failures never block a pending raster update.
            std::snprintf(status,sizeof status,"%s",res.ok?(dirty?"Editing; autosave after input settles":"Saved pill-lab.txt"):
                "Save failed: check lab directory; R2 retries");
            changed=true;
        }
    }
    if(lab_save_pending&&lab_save_state.load(std::memory_order_acquire)==0){
        lab_save_req=lab_save_want;
        lab_save_pending=false;
        lab_save_state.store(1,std::memory_order_release);
    }
    return changed;
}
void render(Builder& b,bool force=false){
    (void)poll_lab_io(b);
    format_time();prepare_probes(b);
    const auto layout=lab::layout(time_width,count_width);
    const auto shape=lab::shape(layout.background.w,layout.divider_x,layout.corner);const auto now=lab_now();
    if(!lab::same(shape,wanted_shape)){wanted_shape=shape;shape_since=now;}
    if((!have_shape||!lab::same(shape,rendered_shape))&&(force||(now-last_change>=150&&now-shape_since>=150))&&
       (force||!last_raster_attempt||now-last_raster_attempt>=150)){
        last_raster_attempt=now;
        queue_raster(shape);
    }
    // Keep the last valid image while repeats settle; native content updates immediately.
    b.set_rect(background,layout.background);
    b.set_rect(live_icon,layout.live);b.set_rect(time_label,layout.time);
    b.set_rect(eye,layout.eye);b.set_rect(count_label,layout.count);b.set_rect(mic,layout.mic);
    b.set_text(time_label,time_text);b.set_text(count_label,count_text);
    const Color text=color(lab::TextR,lab::TextG,lab::TextB,lab::TextAlpha);
    style(b,time_label,lab::get(lab::FontSize),int(lab::get(lab::FontWeight)),text,int(lab::get(lab::TimeAlign)));
    style(b,count_label,lab::get(lab::FontSize),int(lab::get(lab::FontWeight)),text,1);
    b.set_tint(live_icon,color(lab::LiveR,lab::LiveG,lab::LiveB,lab::LiveAlpha));
    b.set_tint(eye,color(lab::EyeR,lab::EyeG,lab::EyeB,lab::EyeAlpha));
    char p[160];art_path(p,sizeof p,lab::get(lab::Muted)?"mic_off":"mic");b.set_image(mic,p);
    b.set_tint(mic,lab::get(lab::Muted)?color(lab::MutedR,lab::MutedG,lab::MutedB,lab::MicAlpha):color(lab::MicR,lab::MicG,lab::MicB,lab::MicAlpha));
    shape_pending=!have_shape||!lab::same(shape,rendered_shape);
    render_editor(b);
}
void change(int direction,int multiplier,bool cycle=false){
    auto id=lab::Id(selected);const auto& p=lab::parameters[selected];
    float next=p.value+direction*p.step*multiplier;
    if(cycle&&next>p.max)next=p.min;
    if(id==lab::Preset){const int which=int(lab::bounded(p,next));if(which!=int(p.value))lab::preset(which);}
    else lab::set(id,next);
    if(id==lab::LongTime)started=lab_now();
    ++edit_revision;dirty=true;last_change=lab_now();save_retry_at=0;std::snprintf(status,sizeof status,"Editing; autosave after input settles");
}
} // namespace

void reset(){
    // Queue old raster files before forgetting them and preserve pending retirements.
    if(image_path[0])queue_retire(image_path);
    if(lab_raster_state.load(std::memory_order_acquire)==2){
        if(lab_raster_res.path[0])queue_retire(lab_raster_res.path);
        lab_raster_res={};
        lab_raster_state.store(0,std::memory_order_release);
    }
    lab::preset(0);background=live_icon=time_label=eye=count_label=mic=nullptr;
    editor=selection=title=range_label=hint=status_label=nullptr;
    for(void*& p:rows)p=nullptr;
    for(void*& p:time_probes)p=nullptr;
    for(void*& p:count_probes)p=nullptr;
    editor_visible=captured=true;dirty=have_shape=shape_pending=false;selected=probe_wait=0;
    started=last_change=last_raster_attempt=shape_since=save_retry_at=0;last_second=~0u;
    image_path[0]=time_text[0]=count_text[0]=probe_key[0]=0;time_width=count_width=0;
    std::snprintf(status,sizeof status,"Ready");rendered_shape={};wanted_shape={};
    ++lab_raster_gen;lab_raster_want={};lab_raster_pending=false;lab_raster_in_flight=false;lab_queued_shape={};
    if(lab_save_state.load(std::memory_order_acquire)==2){
        lab_save_res={};
        lab_save_state.store(0,std::memory_order_release);
    }
    ++lab_save_gen;edit_revision=0;lab_save_want={};lab_save_pending=false;lab_save_in_flight=false;
}
bool build(Builder& b){
    reset();load();started=last_change=lab_now();dirty=true;
    background=b.add_image({0,0,1,1},"");
    char p[160];art_path(p,sizeof p,"golive");live_icon=b.add_image({0,0,1,1},p);
    time_label=b.add_label(nullptr,{0,0,400,96},"");
    art_path(p,sizeof p,"eye");eye=b.add_image({0,0,1,1},p);
    count_label=b.add_label(nullptr,{0,0,200,96},"");
    art_path(p,sizeof p,"mic");mic=b.add_image({0,0,1,1},p);
    for(int i=0;i<10;i++){
        time_probes[i]=b.add_label(nullptr,{0,0,512,96},"");count_probes[i]=b.add_label(nullptr,{0,0,256,96},"");
        if(!time_probes[i]||!count_probes[i])return false;
    }
    // Centre-screen editor remains clear of every allowed pill inset/height.
    editor=b.add_panel({300,330,1320,420},{.055f,.065f,.085f,.97f});
    selection=b.add_panel({324,498,1272,48},{.20f,.12f,.11f,1});
    title=b.add_label(nullptr,{336,350,1248,42},"");style(b,title,28,1,kWhite);
    for(int i=0;i<5;i++){
        rows[i]=b.add_label(nullptr,{348,float(404+i*48),1224,44},"");
        style(b,rows[i],i==2?24:20,i==2?1:0,i==2?kCoral:kDim);
        if(!rows[i])return false;
    }
    range_label=b.add_label(nullptr,{336,648,1248,30},"");style(b,range_label,18,0,kDim);
    hint=b.add_label(nullptr,{336,684,1248,26},"D-pad: select / adjust | L1/R1: x10 | X: cycle | Triangle: preset | Square: editor | R2: save | Circle: release");
    style(b,hint,17,0,kWhite);
    status_label=b.add_label(nullptr,{336,716,1248,24},"");style(b,status_label,16,0,kDim);
    if(!background||!live_icon||!time_label||!eye||!count_label||!mic||!editor||!selection||!title||!range_label||!hint||!status_label)return false;
    b.set_hold(600);render(b,true);b.set_capture(true);return true;
}
void on_gesture(Gesture,Builder& b){captured=true;b.set_capture(true);render_editor(b);}
void on_text(const char*,Builder&){}
void on_chat(const char*,Builder&){}
void on_pad(std::uint32_t down,float,float,Builder& b){
    if(!captured)return;
    const bool repeat=(down&kPadRepeat)!=0;
    if(down&kCircle){captured=false;b.set_capture(false);render_editor(b);return;}
    if((down&kSquare)&&!repeat){editor_visible=!editor_visible;visible_editor(b);}
    if((down&kTriangle)&&!repeat){lab::preset((1+int(lab::get(lab::Preset)))%3);started=lab_now();++edit_revision;dirty=true;last_change=lab_now();save_retry_at=0;}
    if(down&kUp)selected=(selected+lab::Count-1)%lab::Count;
    if(down&kDown)selected=(selected+1)%lab::Count;
    if(down&kLeft)change(-1,1);
    if(down&kRight)change(1,1);
    if(down&kL1)change(-1,10);
    if(down&kR1)change(1,10);
    if((down&kCross)&&!repeat&&lab::choice(lab::Id(selected)))change(1,1,true);
    if((down&kR2)&&!repeat)save_now();
    if(down&~kPadRepeat)render(b);
}
void on_tick(std::uint64_t,Builder& b){
    const auto now=lab_now();
    const unsigned second=unsigned((now>=started?now-started:0)/1000);bool refresh=second!=last_second;
    last_second=second;
    if(poll_lab_io(b))refresh=true;
    if(probe_wait>0){measure(b);if(!probe_wait)refresh=true;}
    if(dirty&&!lab_save_in_flight&&now-last_change>=150&&now>=save_retry_at){save_now();refresh=true;}
    // Shape changes caused by font measurement or measured timer digits also settle here.
    if(refresh||(shape_pending&&now-last_change>=150&&now-shape_since>=150&&now-last_raster_attempt>=150))render(b);
}
bool pump_io(){
    bool worked=false;
    if(lab_raster_state.load(std::memory_order_acquire)==1){
        lab_raster_res.gen=lab_raster_req.gen;
        lab_raster_res.ver=lab_raster_req.ver;
        lab_raster_res.shape=lab_raster_req.shape;
        lab_raster_res.ok=raster_image_io(lab_raster_req,lab_raster_res.path);
        lab_raster_state.store(2,std::memory_order_release);
        worked=true;
    }
    if(lab_save_state.load(std::memory_order_acquire)==1){
        lab_save_res.gen=lab_save_req.gen;
        lab_save_res.revision=lab_save_req.revision;
        lab_save_res.ok=save_io(lab_save_req);
        lab_save_state.store(2,std::memory_order_release);
        worked=true;
    }
    for(int i=0;i<kLabRetireSlots;i++){
        if(lab_retire_state[i].load(std::memory_order_acquire)==1){
            if(lab_retire_paths[i][0])std::remove(lab_retire_paths[i]);
            lab_retire_paths[i][0]=0;
            lab_retire_state[i].store(0,std::memory_order_release);
            worked=true;
        }
    }
    return worked;
}
}} // namespace oui::app
