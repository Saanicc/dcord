// SPDX-License-Identifier: AGPL-3.0-or-later
#include "protocol.hpp"
#include "../../vendor/shellui-loader/stable_shellui_injector.hpp"
#include "log_rotation.hpp"
#include "hook.hpp"
#include "hook_diagnostics.hpp"
#include "../app/overlay_ui.hpp"
#include "../app/overlay_buttons.hpp"
#include "../app/overlay_app.cpp"
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <cerrno>
#include "../../../src/voice_relay.h"
#include "relay_audio.hpp"
using namespace overlay;
#ifndef OVERLAY_BUILD
#define OVERLAY_BUILD 0ULL
#endif
namespace {
using Object=void;using Method=void;using Update=void(*)(Object*);
using PadCall=PadData(*)(int);
using ShareCall=void(*)(void*);
using RunningBigAppCall=int(*)();
constexpr int kind_void=1,kind_class=0x12,kind_valuetype=0x11;
constexpr std::uint32_t bit_l3=0x4000,bit_r3=0x8000;
// Hold Options: the game takes the press first (most open their pause menu), then the
// panel opens over it: the pause for games that do not pause for the system menu.
constexpr std::uint32_t bit_options=0x100;
std::atomic<std::uint64_t> options_hold_ms{600}; // the app's setting (Builder::set_hold)
constexpr unsigned create_attempt_limit=3,create_delay_ticks=30,text_period_ticks=12;
Request request;
Hook update_hook_store,pad_hook_store,share_hook_store;
void* domain=nullptr;
void* resolved_update_entry=nullptr;
Method* find_scene=nullptr;
Method* root_getter=nullptr;
void* class_widget=nullptr,*class_panel=nullptr,*class_label=nullptr,*class_font=nullptr;
void* class_application=nullptr,*class_scene=nullptr;
Method* method_append=nullptr,*method_find=nullptr,*method_font_ctor=nullptr;
// Pictures (optional: without them the overlay has panels and text only).
void* class_image=nullptr,*class_asset=nullptr;Method* method_asset_ctor=nullptr;
Method* method_text_width=nullptr; // Label.GetTextWidth(): where the keyboard's caret goes
std::atomic<Update> original{nullptr};
std::atomic<PadCall> pad_original{nullptr};
std::atomic<ShareCall> share_original{nullptr};
std::atomic<bool> enabled{false},input_enabled{false},teardown{false};
std::atomic<std::uint64_t> updates{0},pad_polls{0};
std::atomic<unsigned> scene_attempts{0},create_attempts{0},text_updates{0},share_events{0},chords{0},double_presses{0};
std::atomic<std::uint32_t> last_buttons{0};
std::atomic<std::uint64_t> last_share_at{0};
std::atomic<int> game_found{0},root_found{0},widgets_created{0},widget_removed{0};
constexpr std::uint64_t pack_open_config(std::uint32_t gen,std::uint32_t mask){
    return (std::uint64_t(gen)<<32)|mask;
}
std::atomic<bool> gesture_requested{false},recording_buttons{false};
std::atomic<std::uint64_t> open_config{pack_open_config(0,bit_options)};
std::atomic<std::uint32_t> pad_open_gen[8]{};
std::atomic<std::uint64_t> options_since[8]{};
std::atomic<bool> options_fired[8]{},gesture_release[8]{};
// Capture (the app's panel is open): pad_hook ORs newly pressed buttons in and keeps the
// left stick; the UI thread hands them to app::on_pad.
std::atomic<bool> capture{false};
std::atomic<std::uint32_t> pending_down{0},stick_x{0},stick_y{0};
// Custom closing chords reserve member presses until release. A completed hold
// consumes its members until they are physically released, even across closure.
// Use the same device slots as repeats; another pad's idle poll releases nothing.
std::atomic<std::uint32_t> deferred_down[8]{},consumed_buttons[8]{},held_by_pad[8]{};
std::atomic<std::uint64_t> held_at[8]{};
int pad_slot(int device){return device<0?0:device&7;}
void clear_deferred_down(){
    for(auto& down:deferred_down)down.store(0,std::memory_order_release);
}
void bump_open_generation(){
    std::uint64_t cur=open_config.load(std::memory_order_acquire);
    while(!open_config.compare_exchange_weak(cur,
        pack_open_config(std::uint32_t(cur>>32)+1u,std::uint32_t(cur)),
        std::memory_order_acq_rel,std::memory_order_acquire)){}
}
std::atomic<unsigned> pad_logged{0};
std::uint64_t command_seq=0;                 // UI thread only
// Holding the game while the panel is open (the system menu's way): the impose status set
// and controller focus with the system. game_app is whose focus to give back.
std::atomic<bool> holding{false},focus_held{false},impose_held{false};
std::atomic_flag game_busy=ATOMIC_FLAG_INIT;
unsigned release_attempts=0; // protected by game_busy; no blocking on ShellUI callbacks
std::uint64_t next_release_ms=0,next_hold_ms=0; // also protected by game_busy
std::atomic<unsigned> update_active{0},pad_active{0};
struct ActiveGuard {
    std::atomic<unsigned>& count;
    explicit ActiveGuard(std::atomic<unsigned>& c):count(c){count.fetch_add(1,std::memory_order_seq_cst);}
    ~ActiveGuard(){count.fetch_sub(1,std::memory_order_release);}
};
std::atomic<bool> repeat_reset{false}; // capture went on: no button counts as held from before
std::atomic<int> game_app{-1};
std::atomic<std::uint64_t> last_input_ms{0};
#ifndef OVERLAY_APP_LAB
constexpr std::uint64_t hold_idle_ms=30000;  // no button reaches us this long: give it back
#endif
// UI thread only. Pinned (1) handles like the reference: scene graph objects
// and the captured Application instance survive GC moves.
std::uint32_t app_handle=0,root_scene_handle=0,scene_handle=0,scene_root_handle=0;
bool removal_requested=false,cleanup_retry_used=false;
constexpr std::size_t text_limit=2048;      // text.bin, bytes
constexpr std::size_t chat_limit=16384;     // chat.bin, bytes
char last_text[text_limit]{};                // UI thread only
char last_chat[chat_limit]{};                // UI thread only
float ui_screen_w=1920,ui_screen_h=1080;     // UI thread only
struct WidgetSlot{std::uint32_t handle=0,asset=0;bool label=false;char path[200]{};};
// Bounded pool: Discord UI uses 209 widgets including the button recorder.
// 224 slots cost about 38 KB plus at most 448 pinned handles.
constexpr std::uint32_t widget_limit=224;
WidgetSlot widget_slots[widget_limit];       // UI thread only, app-facing ids
static_assert(std::atomic<Update>::is_always_lock_free&&std::atomic<PadCall>::is_always_lock_free&&
    std::atomic<ShareCall>::is_always_lock_free&&std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(sizeof(PadData)==36&&offsetof(PadData,buttons)==4&&offsetof(PadData,down)==12&&
    offsetof(PadData,lx)==20&&offsetof(PadData,ry)==32);
template<class T>T fn(Function which){return reinterpret_cast<T>(request.functions[which]);}
struct LogSlot {
    std::atomic<int> state{0}; // 0 empty, 1 writing, 2 ready
    char text[384]{};
};
constexpr unsigned log_slot_count=32;
LogSlot log_slots[log_slot_count];
std::atomic<unsigned> log_cursor{0},log_dropped{0};
std::atomic_flag log_io_busy=ATOMIC_FLAG_INIT;
void note_format_line(char* out,std::size_t cap,const char* format,va_list ap){
    int n=std::snprintf(out,cap,"[overlay-worker pid=%d token=%llu ms=%llu] ",getpid(),
        (unsigned long long)request.token,(unsigned long long)now_ms());
    if(n>0&&std::size_t(n)<cap)std::vsnprintf(out+n,cap-std::size_t(n),format,ap);
}
void note_vqueue(const char* format,va_list ap){
    char line[384]{};
    note_format_line(line,sizeof line,format,ap);
    const unsigned start=log_cursor.fetch_add(1,std::memory_order_relaxed);
    for(unsigned i=0;i<log_slot_count;i++){
        LogSlot& slot=log_slots[(start+i)%log_slot_count];
        int expected=0;
        if(slot.state.compare_exchange_strong(expected,1,std::memory_order_acquire,std::memory_order_relaxed)){
            std::memcpy(slot.text,line,sizeof line);
            slot.state.store(2,std::memory_order_release);
            return;
        }
    }
    log_dropped.fetch_add(1,std::memory_order_relaxed);
}
// Wait-free bounded enqueue for ShellUI hook paths: never spins or touches disk.
void note_async(const char* format,...){
    va_list ap;va_start(ap,format);note_vqueue(format,ap);va_end(ap);
}
void note_flush_locked(FILE* f){
    for(auto& slot:log_slots){
        if(slot.state.load(std::memory_order_acquire)!=2)continue;
        if(f)std::fprintf(f,"%s\n",slot.text);
        slot.state.store(0,std::memory_order_release);
    }
    const unsigned dropped=log_dropped.exchange(0,std::memory_order_relaxed);
    if(dropped&&f)std::fprintf(f,"[overlay-worker pid=%d token=%llu ms=%llu] LOG dropped=%u\n",
        getpid(),(unsigned long long)request.token,(unsigned long long)now_ms(),dropped);
}
void note_flush(){
    bool pending=log_dropped.load(std::memory_order_relaxed)!=0;
    for(unsigned i=0;!pending&&i<log_slot_count;i++)
        if(log_slots[i].state.load(std::memory_order_acquire)==2)pending=true;
    if(!pending||log_io_busy.test_and_set(std::memory_order_acquire))return;
    char p[256];FILE* f=path(p,sizeof p,worker_logs,"overlay-worker.log")?std::fopen(p,"a"):nullptr;
    if(f)f=rotate_log(f,p);
    note_flush_locked(f);
    if(f)std::fclose(f);
    log_io_busy.clear(std::memory_order_release);
}
void note(const char* format,...){
    // Non-blocking try-lock: if another thread holds disk I/O, queue the line
    // instead of spinning behind filesystem latency or rotation.
    va_list ap;va_start(ap,format);
    if(log_io_busy.test_and_set(std::memory_order_acquire)){
        note_vqueue(format,ap);
        va_end(ap);
        return;
    }
    char line[384]{};
    note_format_line(line,sizeof line,format,ap);
    va_end(ap);
    char p[256];FILE* f=path(p,sizeof p,worker_logs,"overlay-worker.log")?std::fopen(p,"a"):nullptr;
    if(f)f=rotate_log(f,p);
    if(f){
        note_flush_locked(f);
        std::fprintf(f,"%s\n",line);
        std::fclose(f);
    }
    log_io_busy.clear(std::memory_order_release);
}
void* invoke(Method* method,void* instance,void** args,bool& ok){
    void* exception=nullptr;void* result=fn<void*(*)(void*,void*,void**,void**)>(RuntimeInvoke)(method,instance,args,&exception);
    ok=exception==nullptr;return result;
}
bool signature(Method* m,bool instance,unsigned count,int return_kind){
    void* sig=fn<void*(*)(void*)>(MethodSignature)(m);if(!sig)return false;
    if(bool(fn<int(*)(void*)>(SignatureInstance)(sig))!=instance||fn<unsigned(*)(void*)>(SignatureCount)(sig)!=count)return false;
    void* type=fn<void*(*)(void*)>(SignatureReturn)(sig);return type&&fn<int(*)(void*)>(TypeKind)(type)==return_kind;
}
void* image(const char* path){
    void* assembly=fn<void*(*)(void*,const char*)>(AssemblyOpen)(domain,path);
    return assembly?fn<void*(*)(void*)>(AssemblyImage)(assembly):nullptr;
}
Method* method(void* img,const char* ns,const char* klass,const char* name,int count){
    if(!img)return nullptr;void* type=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(img,ns,klass);
    return type?fn<void*(*)(void*,const char*,int)>(MethodFromName)(type,name,count):nullptr;
}
// Property access: the compiled accessor is called directly for ABI-simple
// parameters and through mono_runtime_invoke for value-type parameters, which
// boxes from the pointed-to bytes.
// kabuki-style: every accessor through mono_runtime_invoke (13.x-proven);
// managed exceptions are logged with their type name.
void* invoke_ex(Method* method,void* instance,void** args,bool& ok,void** exception){
    void* result=fn<void*(*)(void*,void*,void**,void**)>(RuntimeInvoke)(method,instance,args,exception);
    ok=*exception==nullptr;return result;
}
bool describe_exception(const char* what,void* exception){
    if(!exception)return true;
    void* type=fn<void*(*)(void*)>(ObjectClass)(exception);
    const char* name=type?fn<const char*(*)(void*)>(ClassNameGet)(type):nullptr;
    note_async("EXC %s type=%s",what,name?name:"?");
    return false;
}
// value: for value-type parameters a pointer to the bytes; for reference
// parameters (string, font) the object pointer itself.
Method* method_inherited(void* klass,const char* name,int count){
    for(void* walk=klass;walk;){
        if(Method* m=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(walk,name,count))return m;
        walk=fn<void*(*)(void*)>(ClassParent)(walk);}
    return nullptr;
}
// The overload of name whose one parameter has this type (ImageAsset has two 1-argument
// constructors: a file's URI and a texture).
Method* method_taking(void* klass,const char* name,const char* param){
    void* iter=nullptr;
    for(int i=0;klass&&i<400;i++){
        Method* m=fn<Method*(*)(void*,void**)>(ClassMethods)(klass,&iter);if(!m)break;
        const char* n=fn<const char*(*)(void*)>(MethodName)(m);
        if(!n||std::strcmp(n,name))continue;
        void* sig=fn<void*(*)(void*)>(MethodSignature)(m);
        if(!sig||fn<unsigned(*)(void*)>(SignatureCount)(sig)!=1)continue;
        void* piter=nullptr;void* type=fn<void*(*)(void*,void**)>(SignatureParams)(sig,&piter);
        const char* t=type?fn<const char*(*)(void*)>(TypeName)(type):nullptr;
        if(t&&!std::strcmp(t,param))return m;}
    return nullptr;
}
bool prop_get_object(void* klass,void* obj,const char* name,void** out){
    if(!klass||!obj||!out)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note_async("PROP miss get %s",name);return false;}
    Method* getter=fn<Method*(*)(void*)>(PropertyGetter)(prop);
    if(!getter){note_async("PROP write-only %s",name);return false;}
    void* exception=nullptr;bool ok=false;
    void* result=invoke_ex(getter,obj,nullptr,ok,&exception);
    if(!ok){describe_exception(name,exception);return false;}
        *out=result;return result!=nullptr;
}
bool prop_get_bool(void* klass,void* obj,const char* name,bool* out){
    void* result=nullptr;
    if(!prop_get_object(klass,obj,name,&result))return false;
    void* unboxed=fn<void*(*)(void*)>(ObjectUnbox)(result);
    if(!unboxed)return false;
    *out=*static_cast<unsigned char*>(unboxed)!=0;return true;
}
bool prop_set(void* klass,void* obj,const char* name,void* value){
    if(!klass||!obj)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note_async("PROP miss %s",name);return false;}
    Method* setter=fn<Method*(*)(void*)>(PropertySetter)(prop);
    if(!setter){note_async("PROP read-only %s",name);return false;}
    void* args[1];args[0]=value;void* exception=nullptr;bool ok=false;
    invoke_ex(setter,obj,args,ok,&exception);
    if(!ok){describe_exception(name,exception);return false;}
    return true;
}
bool prop_set_float(void* k,void* o,const char* n,float v){return prop_set(k,o,n,&v);}
bool prop_set_int(void* k,void* o,const char* n,int v){return prop_set(k,o,n,&v);}
bool prop_get_float(void* klass,void* obj,const char* name,float& out){
    if(!klass||!obj)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note_async("PROP miss get %s",name);return false;}
    Method* getter=fn<Method*(*)(void*)>(PropertyGetter)(prop);
    if(!getter){note_async("PROP write-only %s",name);return false;}
    void* exception=nullptr;bool ok=false;
    void* result=invoke_ex(getter,obj,nullptr,ok,&exception);
    if(!ok||!result){describe_exception(name,exception);return false;}
    void* unboxed=fn<void*(*)(void*)>(ObjectUnbox)(result);
    if(!unboxed)return false;
    out=*static_cast<float*>(unboxed);return true;
}
// Sce.PlayStation.PUI.UIColor on 13.00 (logged by describe_types, 2026-11-03): four floats
// and an HDR flag, 20 bytes. 12.x's float[4] left the flag to whatever followed on the
// stack, and a set flag turned every colour white.
struct UiColor {float r,g,b,a;bool hdr;char pad[3];};
static_assert(sizeof(UiColor)==20);
// The app's colours are sRGB (as on any screen); PUI blends in linear light, so dark ones
// came out light (#22252c showed as a pale grey-blue on 13.00). Alpha stays as it is.
float linear(float v){return v<=0.04045f?v/12.92f:std::pow((v+0.055f)/1.055f,2.4f);}
UiColor ui_color(const oui::Color& c){return UiColor{linear(c.r),linear(c.g),linear(c.b),c.a,false,{}};}
// Our colours, not the system skin's (Widget.FollowSkin*).
void no_skin(void* klass,void* widget){
    int no=0;
    (void)prop_set_int(klass,widget,"FollowSkinBackgroundColor",no);
    (void)prop_set_int(klass,widget,"FollowSkinFontColor",no);
}
void observe_scene(){
    scene_attempts.fetch_add(1,std::memory_order_relaxed);
    auto text=fn<void*(*)(void*,const char*)>(StringNew)(domain,"Game");if(!text)return;
    void* args[]={text};bool ok=false;void* scene=invoke(find_scene,nullptr,args,ok);if(!ok||!scene)return;
    auto handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(scene,0);if(!handle)return;
    scene=fn<void*(*)(std::uint32_t)>(GcTarget)(handle);
    if(scene){game_found.store(1,std::memory_order_release);
        void* root=invoke(root_getter,scene,nullptr,ok);if(ok&&root)root_found.store(1,std::memory_order_release);}
    fn<void(*)(std::uint32_t)>(GcFree)(handle);
}
bool append_child(void* parent,void* child){
    void* args[1];args[0]=child;bool ok=false;invoke(method_append,parent,args,ok);return ok;
}
// A feed file into out (NUL-terminated): false when it is missing, too long for limit, or holds a NUL.
template<std::size_t Limit>bool load_feed(const char* name,char* out,std::size_t n){
    char p[256];if(!path(p,sizeof p,worker_dir,name))return false;
    static char raw[Limit]; // UI thread only; the chat feed is too big for the stack
    std::size_t got=0;
    // A full buffer means the file is too long: never display a silent prefix.
    bool ok=read_regular(p,raw,sizeof raw,got,false)&&got<sizeof raw&&!std::memchr(raw,0,got);
    if(!ok||!got)return false;
    while(got&&(raw[got-1]=='\n'||raw[got-1]=='\r'))--got;
    if(got&&(raw[got-1]&0xc0)==0x80){ // may end inside a multi-byte sequence
        std::size_t run=1;
        while(run<got&&run<4&&(raw[got-run]&0xc0)==0x80)++run;
        std::uint8_t lead=raw[got-run];
        std::size_t need=(lead&0xe0)==0xc0?2:(lead&0xf0)==0xe0?3:(lead&0xf8)==0xf0?4:0;
        if(need!=run)got-=(need==0?run-1:run); // orphan continuations vs truncated/malformed sequence
    }
    if(!got||got+1>n)return false;
    std::memcpy(out,raw,got);out[got]=0;return true;
}
// ---- oui::Builder engine implementation (all UI-thread) --------------------
void* slot_object(std::uint32_t index){
    return index&&index<=widget_limit&&widget_slots[index-1].handle?
        fn<void*(*)(std::uint32_t)>(GcTarget)(widget_slots[index-1].handle):nullptr;}
std::uint32_t slot_store(void* object,bool label){
    for(auto& slot:widget_slots){
        if(slot.handle)continue;
        slot.handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(object,1);
        slot.label=label;slot.asset=0;slot.path[0]=0;
        return slot.handle?std::uint32_t(&slot-widget_slots)+1:0;}
    return 0;}
void free_handle(std::uint32_t& handle){
    const std::uint32_t h=handle;
    handle=0; // unpublish before freeing: single owner, no UAF or double-free
    if(h)fn<void(*)(std::uint32_t)>(GcFree)(h);
}
void slot_release(std::uint32_t id){
    if(!id||id>widget_limit)return;
    WidgetSlot& slot=widget_slots[id-1];
    free_handle(slot.asset);
    free_handle(slot.handle);
    slot.label=false;slot.path[0]=0;
}
void slots_release(){
    for(auto& slot:widget_slots){
        free_handle(slot.asset);
        free_handle(slot.handle);
        slot.label=false;slot.path[0]=0;}
}
void release_scene_handles(){
    slots_release();
    free_handle(scene_root_handle);
    free_handle(scene_handle);
    free_handle(root_scene_handle);
}
// Log-only: the value type a property takes on this firmware, field by field (offsets
// include the 16-byte object header), and the class's property names. Colours and fonts
// did not render on 13.00 with 12.x's float[4]; this says what they are.
void describe_property(void* klass,const char* cls,const char* name){
    void* prop=klass?fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name):nullptr;
    Method* setter=prop?fn<Method*(*)(void*)>(PropertySetter)(prop):nullptr;
    void* sig=setter?fn<void*(*)(void*)>(MethodSignature)(setter):nullptr;
    void* iter=nullptr;void* type=sig?fn<void*(*)(void*,void**)>(SignatureParams)(sig,&iter):nullptr;
    const char* type_name=type?fn<const char*(*)(void*)>(TypeName)(type):nullptr;
    note("TYPE %s.%s = %s (kind %d)",cls,name,type_name?type_name:"?",type?fn<int(*)(void*)>(TypeKind)(type):-1);
    void* k=type?fn<void*(*)(void*)>(ClassFromType)(type):nullptr;
    void* fields=nullptr;
    for(int i=0;k&&i<16;i++){
        void* f=fn<void*(*)(void*,void**)>(ClassFields)(k,&fields);if(!f)break;
        void* ft=fn<void*(*)(void*)>(FieldType)(f);
        const char* fname=fn<const char*(*)(void*)>(FieldName)(f);
        const char* ftype=ft?fn<const char*(*)(void*)>(TypeName)(ft):nullptr;
        note("TYPE   field %s : %s @%u",fname?fname:"?",ftype?ftype:"?",fn<unsigned(*)(void*)>(FieldOffset)(f));}
}
void describe_properties(void* klass,const char* cls){
    char line[900];int at=std::snprintf(line,sizeof line,"PROPS %s:",cls);
    void* iter=nullptr;
    for(int i=0;klass&&i<120;i++){
        void* p=fn<void*(*)(void*,void**)>(ClassProperties)(klass,&iter);if(!p)break;
        const char* n=fn<const char*(*)(void*)>(PropertyName)(p);
        if(n&&at>0&&at<int(sizeof line)-40)at+=std::snprintf(line+at,sizeof line-at," %s",n);}
    note("%s",line);
}
// Mono field offsets include the two-pointer boxed object header.
int abi_fields(void* klass,char* out,std::size_t cap,bool color){
    int at=0,rgba=0;void* iter=nullptr;
    if(cap)out[0]=0;
    for(unsigned i=0;klass&&i<64;i++){
        void* field=fn<void*(*)(void*,void**)>(ClassFields)(klass,&iter);if(!field)break;
        const char* name=fn<const char*(*)(void*)>(FieldName)(field);
        void* type=fn<void*(*)(void*)>(FieldType)(field);
        const char* type_name=type?fn<const char*(*)(void*)>(TypeName)(type):nullptr;
        unsigned offset=fn<unsigned(*)(void*)>(FieldOffset)(field);
        if(at>=0&&std::size_t(at)<cap){int n=std::snprintf(out+at,cap-std::size_t(at),"%s%s:%s@%u",
            i?" ":"",name?name:"?",type_name?type_name:"?",offset);if(n>0)at+=n;}
        if(color&&name&&type_name&&!std::strcmp(type_name,"System.Single")){
            const char* names[]={"R","G","B","A"};
            for(unsigned j=0;j<4;j++)if(!std::strcmp(name,names[j])&&offset==2*sizeof(void*)+j*4)rgba|=1<<j;
        }
    }
    return rgba;
}

bool validate_paddata_abi(Method* get_data){
    if(!get_data)return false;
    void* sig=fn<void*(*)(void*)>(MethodSignature)(get_data);
    void* ret=sig?fn<void*(*)(void*)>(SignatureReturn)(sig):nullptr;
    void* klass=ret?fn<void*(*)(void*)>(ClassFromType)(ret):nullptr;
    int size=-1;
    if(klass&&request.functions[ClassValueSize])size=fn<int(*)(void*,unsigned*)>(ClassValueSize)(klass,nullptr);
    char fields[768]{};abi_fields(klass,fields,sizeof fields,false);
    static bool logged=false;
    if(!logged){note("ABI GamePadData size=%d fields=[%s]",size,fields);logged=true;}
    void* iter=nullptr;
    void* param=sig?fn<void*(*)(void*,void**)>(SignatureParams)(sig,&iter):nullptr;
    const char* param_name=param?fn<const char*(*)(void*)>(TypeName)(param):nullptr;
    const char* ret_name=ret?fn<const char*(*)(void*)>(TypeName)(ret):nullptr;
    if(!param_name||std::strcmp(param_name,"System.Int32")||!ret_name||
       std::strcmp(ret_name,"Sce.PlayStation.Core.Input.GamePadData"))
        note("ABI warning: GamePad.GetData param=%s return=%s",param_name?param_name:"?",ret_name?ret_name:"?");
    static bool unverified_logged=false;
    if(size<=0&&!unverified_logged){note("ABI GamePadData unverified (size=%d)",size);unverified_logged=true;}
    if(!signature(get_data,false,1,kind_valuetype)||(size>0&&size!=int(sizeof(PadData)))){
        note("REFUSED GamePad.GetData ABI size=%d fields=[%s]",size,fields);return false;}
    return true;
}

bool validate_uicolor_abi(){
    void* prop=class_panel?fn<void*(*)(void*,const char*)>(ClassProperty)(class_panel,"BackgroundColor"):nullptr;
    Method* setter=prop?fn<Method*(*)(void*)>(PropertySetter)(prop):nullptr;
    void* sig=setter?fn<void*(*)(void*)>(MethodSignature)(setter):nullptr;
    void* iter=nullptr;void* type=sig?fn<void*(*)(void*,void**)>(SignatureParams)(sig,&iter):nullptr;
    void* klass=type?fn<void*(*)(void*)>(ClassFromType)(type):nullptr;
    int size=-1;
    if(klass&&request.functions[ClassValueSize])size=fn<int(*)(void*,unsigned*)>(ClassValueSize)(klass,nullptr);
    char fields[768]{};int rgba=abi_fields(klass,fields,sizeof fields,true);
    static bool logged=false;
    if(!logged){note("ABI UIColor size=%d fields=[%s]",size,fields);logged=true;}
    if(!type||fn<int(*)(void*)>(TypeKind)(type)!=kind_valuetype||rgba!=15)
        note("ABI warning: UIColor type or R/G/B/A field names/offsets unverified fields=[%s]",fields);
    static bool unverified_logged=false;
    if(size<=0&&!unverified_logged){note("ABI UIColor unverified (size=%d)",size);unverified_logged=true;}
    if(size>0&&(size<16||size>20)){
        note("REFUSED UIColor ABI size=%d fields=[%s]",size,fields);return false;}
    return true;
}

void describe_types(){
    describe_property(class_panel,"Panel","BackgroundColor");
    describe_property(class_label,"Label","TextColor");
    describe_property(class_label,"Label","Font");
    describe_property(class_widget,"Widget","Opacity");
    describe_properties(class_widget,"Widget");
    describe_properties(class_panel,"Panel");
    describe_properties(class_label,"Label");
}
void* engine_add_panel(void*,const oui::Rect* r,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::add_panel);
    void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!r)return nullptr;
    hook_diag::stage(hook_diag::add_panel,2); // allocation / properties
    void* panel=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_panel);
    if(!panel)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(panel);
    int passive=0,shown=1;
    if(!prop_set_int(class_panel,panel,"Focusable",passive)||
       !prop_set_float(class_panel,panel,"X",r->x)||
       !prop_set_float(class_panel,panel,"Y",r->y)||
       !prop_set_float(class_panel,panel,"Width",r->w)||
       !prop_set_float(class_panel,panel,"Height",r->h)||
       !prop_set_int(class_panel,panel,"Visible",shown)){note_async("UI panel props failed");return nullptr;}
    // Alpha inside the colour (Opacity would fade the children too).
    no_skin(class_panel,panel);
    UiColor back=ui_color(*c);
    (void)prop_set(class_panel,panel,"BackgroundColor",&back);
    std::uint32_t id=slot_store(panel,false);
    if(!id){note_async("UI panel slot failed");return nullptr;}
    hook_diag::stage(hook_diag::add_panel,3); // attach
    root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!append_child(root,slot_object(id))){slot_release(id);note_async("UI panel attach failed");return nullptr;}
    return reinterpret_cast<void*>(std::uintptr_t(id));}
// Kabuki's 12.x label recipe (Font and TextColor were left out of the first 13.00 runs):
// a UIFont value built with its (size, style, weight) constructor and set unboxed, the
// text colour as float[4], and the system theme's colours off. A missing property only
// logs (prop_set), the label stays.
std::atomic<unsigned> font_failures{0};
void style_label(void* label,float height,int weight=0){
    if(void* boxed=method_font_ctor?fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_font):nullptr){
        std::uint32_t pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(boxed,1);
        void* font=pin?fn<void*(*)(void*)>(ObjectUnbox)(fn<void*(*)(std::uint32_t)>(GcTarget)(pin)):nullptr;
        int size=int(height*0.62f+0.5f),style=0;
        void* args[3]={&size,&style,&weight};void* exception=nullptr;bool ok=false;
        if(font)invoke_ex(method_font_ctor,font,args,ok,&exception);
        if(font&&ok)(void)prop_set(class_label,label,"Font",font);
        else if(font_failures.fetch_add(1)<3)describe_exception("UIFont.ctor",exception);
        if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);}
    no_skin(class_label,label);
    UiColor white=ui_color(oui::Color{});
    (void)prop_set(class_label,label,"TextColor",&white);
    int no=0,one=1;
    (void)prop_set_int(class_label,label,"EnableThemedColor",no);
    // On, Text is read as a localisation id: our words drew nothing (Kabuki turns it off).
    (void)prop_set_int(class_label,label,"EnableStringifiedJsonWithId",no);
    (void)prop_set_int(class_label,label,"MaxLineCount",one);
}
void* engine_add_label(void*,void* parent,const oui::Rect* r,const char* text){
    hook_diag::Scope diagnostic(hook_diag::add_label);
    void* owner=parent?slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(parent)))
                      :(scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr);
    if(!owner||!r||!text)return nullptr;
    hook_diag::stage(hook_diag::add_label,2); // allocation / properties / text
    void* label=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_label);
    if(!label)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(label);
    int passive=0,shown=1;
    style_label(label,r->h);
    if(!prop_set_int(class_label,label,"Focusable",passive)||
       !prop_set_float(class_label,label,"X",r->x)||
       !prop_set_float(class_label,label,"Y",r->y)||
       !prop_set_float(class_label,label,"Width",r->w)||
       !prop_set_float(class_label,label,"Height",r->h)||
       !prop_set_int(class_label,label,"Visible",shown)||
       !prop_set(class_label,label,"Text",fn<void*(*)(void*,const char*)>(StringNew)(domain,text))){
        note_async("UI label props failed");return nullptr;}
    std::uint32_t id=slot_store(label,true);
    if(!id){note_async("UI label slot failed");return nullptr;}
    hook_diag::stage(hook_diag::add_label,3); // attach
    owner=parent?slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(parent)))
                :(scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr);
    if(!owner||!append_child(owner,slot_object(id))){slot_release(id);note_async("UI label attach failed");return nullptr;}
    return reinterpret_cast<void*>(std::uintptr_t(id));}
bool engine_set_text(void*,void* widget,const char* text){
    hook_diag::Scope diagnostic(hook_diag::set_text);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!text)return false;
    hook_diag::stage(hook_diag::set_text,2); // Mono string allocation
    void* value=fn<void*(*)(void*,const char*)>(StringNew)(domain,text);
    hook_diag::stage(hook_diag::set_text,3); // managed Text setter
    return prop_set(class_label,label,"Text",value);}
bool engine_set_visible(void*,void* widget,bool show){
    hook_diag::Scope diagnostic(hook_diag::set_visible);
    int state=show?1:0;
    if(!widget){
        void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
        return root&&prop_set_int(class_widget,root,"Visible",state);}
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!object)return false;
    void* type=fn<void*(*)(void*)>(ObjectClass)(object);
    return type&&prop_set_int(type,object,"Visible",state);}
bool engine_set_color(void*,void* panel,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::set_color);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(panel)));
    if(!object||!c)return false;
    UiColor back=ui_color(*c);
    return prop_set(class_panel,object,"BackgroundColor",&back);}
float engine_screen_w(void*){
    hook_diag::Scope diagnostic(hook_diag::screen_w);return ui_screen_w;}
float engine_screen_h(void*){
    hook_diag::Scope diagnostic(hook_diag::screen_h);return ui_screen_h;}
bool release_game_locked(const char* why);
void hold_game(){
    if(teardown.load(std::memory_order_acquire)||!enabled.load(std::memory_order_acquire)||
       !request.functions[SetControllerFocus]||!request.functions[RunningBigApp])return;
    if(game_busy.test_and_set(std::memory_order_acquire))return;
    const auto now=now_ms();
    if(teardown.load(std::memory_order_acquire)||!enabled.load(std::memory_order_acquire)||
       (holding.load(std::memory_order_acquire)&&(request.shell_app<=0||focus_held.load(std::memory_order_acquire)))||now<next_hold_ms){
        game_busy.clear(std::memory_order_release);return;
    }
    next_hold_ms=now+200;
    const int app=fn<RunningBigAppCall>(RunningBigApp)();
    if(app<=0){
        note_async("HOLD skipped game=%x shell=%x",unsigned(app),unsigned(request.shell_app));
        game_busy.clear(std::memory_order_release);return;
    }
    const int impose=impose_held.load(std::memory_order_acquire)?0:
        (request.functions[SetImposeStatus]?fn<int(*)(int)>(SetImposeStatus)(1):-1);
    const int focus=request.shell_app>0?fn<int(*)(int)>(SetControllerFocus)(request.shell_app):-1;
    note_async("HOLD game=%x shell=%x impose=%x focus=%x",app,unsigned(request.shell_app),impose,focus);
    const bool have_impose=request.functions[SetImposeStatus]&&impose>=0;
    const bool have_focus=request.shell_app>0&&focus>=0;
    if(!have_impose&&!have_focus){game_busy.clear(std::memory_order_release);return;}
    // Publish every acquired resource before any rollback, including failed focus acquisition.
    game_app.store(app,std::memory_order_release);
    impose_held.store(have_impose,std::memory_order_release);
    focus_held.store(have_focus,std::memory_order_release);
    release_attempts=0;next_release_ms=0;
    holding.store(have_impose||have_focus,std::memory_order_release);
    // A callback may outlive the drain timeout. It must undo its own late acquisition.
    if(teardown.load(std::memory_order_acquire)||!enabled.load(std::memory_order_acquire)){
        capture.store(false,std::memory_order_release);
        (void)release_game_locked("late hold");
    }else if(request.shell_app>0&&!have_focus){
        (void)release_game_locked("focus failed");
        holding.store(false,std::memory_order_release); // allow a paced focus retry with impose still held
    }
    game_busy.clear(std::memory_order_release);
}
bool release_game_locked(const char* why){
    const auto now=now_ms();
    const int app=game_app.load(std::memory_order_acquire);
    int focus=0,impose=0;
    bool final_attempt=false;
    if(focus_held.load(std::memory_order_acquire)||impose_held.load(std::memory_order_acquire)){
        if(now<next_release_ms)return false;
        final_attempt=release_attempts==2;
        if(release_attempts<3)++release_attempts;
        next_release_ms=now+(release_attempts>=3?2000:200);
        if(focus_held.load(std::memory_order_acquire)){
            const bool gone=app<=0||(request.functions[RunningBigApp]&&fn<RunningBigAppCall>(RunningBigApp)()!=app);
            focus=gone?-1:fn<int(*)(int)>(SetControllerFocus)(app);
            if(focus>=0||gone){
                focus_held.store(false,std::memory_order_release);
                if(focus<0)
                    note_async("RELEASE dropping focus game=%x gone=%d attempts=%u",app,int(gone),release_attempts);
            }
        }
        if(impose_held.load(std::memory_order_acquire)){
            impose=request.functions[SetImposeStatus]?fn<int(*)(int)>(SetImposeStatus)(0):-1;
            if(impose>=0)impose_held.store(false,std::memory_order_release);
        }
        if((focus>=0&&impose>=0)||release_attempts==1)
            note_async("RELEASE (%s) game=%x focus=%x impose=%x",why,app,focus,impose);
    }
    const bool done=!focus_held.load(std::memory_order_acquire)&&!impose_held.load(std::memory_order_acquire);
    if(done||release_attempts>=3){
        holding.store(false,std::memory_order_release);
        if(final_attempt&&!done)
            note_async("RELEASE retry bound; unblocking pads game=%x",app);
        if(done)game_app.store(-1,std::memory_order_release);
    }
    return done;
}
bool release_game(const char* why,bool retry=false,bool background=false){
    if(game_busy.test_and_set(std::memory_order_acquire))return false;
    // Re-check under the same lock as hold_game: the panel may have opened
    // after a retry caller observed capture=false.
    const bool skip=retry&&(capture.load(std::memory_order_acquire)||
        (release_attempts>=3&&!background));
    const bool done=!skip&&release_game_locked(why);
    if(done)next_hold_ms=0; // a completed close permits an immediate new opening
    game_busy.clear(std::memory_order_release);
    return done;
}
bool engine_set_capture(void*,bool on){
    hook_diag::Scope diagnostic(hook_diag::set_capture);
    clear_deferred_down();
    if(on){
        repeat_reset.store(true,std::memory_order_release);
        last_input_ms.store(now_ms(),std::memory_order_release);
    }
    if(on&&!capture.load(std::memory_order_relaxed))pending_down.store(0,std::memory_order_relaxed);
    capture.store(on,std::memory_order_release);
    hook_diag::stage(hook_diag::set_capture,2); // focus / impose
    if(on)hold_game();else(void)release_game("closed");
    return true;}
bool engine_send(void*,const char* text){
    hook_diag::Scope diagnostic(hook_diag::send);
    if(!text)return false;
    Command c;c.seq=now_ms()*64+(++command_seq%64); // grows across runs too
    std::snprintf(c.text,sizeof c.text,"%s",text);
    note_async("COMMAND %s",c.text);
    hook_diag::stage(hook_diag::send,2); // existing command write
    return write_file(worker_dir,"cmd.bin",c);}
// A label's text width in px (PUI lays it out from the font), or -1 when it cannot say.
float engine_text_width(void*,void* widget){
    hook_diag::Scope diagnostic(hook_diag::text_width);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!method_text_width)return -1;
    bool ok=false;void* exception=nullptr;void* boxed=invoke_ex(method_text_width,label,nullptr,ok,&exception);
    if(!ok){describe_exception("GetTextWidth",exception);return -1;}
    void* v=boxed?fn<void*(*)(void*)>(ObjectUnbox)(boxed):nullptr;
    float w=-1;if(v)std::memcpy(&w,v,4);
    static int logged=0;if(logged<8){logged++;note_async("TEXT width=%.1f",w);}
    return w;}
bool engine_send_text(void*,const char* text,const char* channel){
    hook_diag::Scope diagnostic(hook_diag::send_text);
    static Outbox box; // UI thread only; 8 KB stays off the stack
    const std::size_t n=text?std::strlen(text):0,c=channel?std::strlen(channel):0;
    if(!n||n>=sizeof box.text||!c||c>=sizeof box.channel)return false;
    for(std::size_t i=0;i<c;++i)if(channel[i]<'0'||channel[i]>'9')return false;
    box.seq=now_ms()*64+(++command_seq%64);box.len=std::uint32_t(n);
    std::memset(box.channel,0,sizeof box.channel);if(c)std::memcpy(box.channel,channel,c);
    std::memset(box.text,0,sizeof box.text);std::memcpy(box.text,text,n);
    note_async("SEND %u bytes",box.len);
    hook_diag::stage(hook_diag::send_text,2); // existing outbox write
    return write_file(worker_dir,"send.bin",box);}
// Kabuki's picture recipe: an ImageBox whose Image is an ImageAsset made from "file://path".
WidgetSlot* slot_of(void* widget){
    auto index=static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget));
    return index&&index<=widget_limit&&widget_slots[index-1].handle?&widget_slots[index-1]:nullptr;}
bool engine_set_image(void*,void* widget,const char* path){
    hook_diag::Scope diagnostic(hook_diag::set_image);
    WidgetSlot* slot=slot_of(widget);void* box=slot?slot_object(std::uint32_t(slot-widget_slots)+1):nullptr;
    if(!box||!path||!class_asset||!method_asset_ctor)return false;
    if(!std::strcmp(slot->path,path))return true;
    void* asset=nullptr;std::uint32_t pin=0;
    if(path[0]){
        if(access(path,R_OK)!=0)return false;
        char uri[208];
        const int n=std::snprintf(uri,sizeof uri,"file://%s",path);
        if(n<0||std::size_t(n)>=sizeof uri)return false;
        void* text=fn<void*(*)(void*,const char*)>(StringNew)(domain,uri);
        asset=text?fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_asset):nullptr;
        pin=asset?fn<std::uint32_t(*)(void*,int)>(GcNew)(asset,1):0;
        void* args[1]={text};void* exception=nullptr;bool ok=false;
        if(pin)invoke_ex(method_asset_ctor,fn<void*(*)(std::uint32_t)>(GcTarget)(pin),args,ok,&exception);
        if(!pin||!ok){describe_exception("ImageAsset",exception);if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);return false;}
        asset=fn<void*(*)(std::uint32_t)>(GcTarget)(pin);}
    if(!prop_set(class_image,box,"Image",asset)){if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);return false;}
    free_handle(slot->asset);
    slot->asset=pin;
    if(std::strlen(path)<sizeof slot->path)std::snprintf(slot->path,sizeof slot->path,"%s",path);
    else slot->path[0]=0;
    return true;}
void* engine_add_image(void*,const oui::Rect* r,const char* path){
    hook_diag::Scope diagnostic(hook_diag::add_image);
    void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!r||!class_image||!class_asset)return nullptr;
    void* box=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_image);
    if(!box)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(box);
    int no=0,shown=1,stretch=1;
    if(!prop_set_int(class_image,box,"Focusable",no)||
       !prop_set_float(class_image,box,"X",r->x)||!prop_set_float(class_image,box,"Y",r->y)||
       !prop_set_float(class_image,box,"Width",r->w)||!prop_set_float(class_image,box,"Height",r->h)||
       !prop_set_int(class_image,box,"Visible",shown)){note_async("UI image props failed");return nullptr;}
    (void)prop_set_int(class_image,box,"DisposeImageOutOfScreen",no);
    (void)prop_set_int(class_image,box,"ImageScaleType",stretch);
    no_skin(class_image,box);
    std::uint32_t id=slot_store(box,false);
    if(!id){note_async("UI image slot failed");return nullptr;}
    root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!append_child(root,slot_object(id))){slot_release(id);note_async("UI image attach failed");return nullptr;}
    void* widget=reinterpret_cast<void*>(std::uintptr_t(id));
    if(path&&path[0]&&!engine_set_image(nullptr,widget,path))note_async("UI image %s not shown",path);
    return widget;}
bool engine_set_tint(void*,void* widget,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::set_tint);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!object||!c||!class_image)return false;
    // Not linear(): PUI draws pictures as stored, so the tint multiplies those values directly
    // (a linear grey 0.235 came out near black on 13.00, coral turned red).
    UiColor tint{c->r,c->g,c->b,c->a,false,{}};
    return prop_set(class_image,object,"FilterColor",&tint);}
bool engine_set_text_style(void*,void* widget,float size,int weight,const oui::Color* c,int align){
    hook_diag::Scope diagnostic(hook_diag::set_text_style);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!c)return false;
    hook_diag::stage(hook_diag::set_text_style,2); // font / managed properties
    style_label(label,size/0.62f,weight);
    UiColor ink=ui_color(*c);
    (void)prop_set(class_label,label,"TextColor",&ink);
    int trim=3;
    (void)prop_set_int(class_label,label,"HorizontalAlignment",align);
    (void)prop_set_int(class_label,label,"TextTrimming",trim);
    return true;}
bool engine_set_text_valign(void*,void* widget,int v){
    hook_diag::Scope diagnostic(hook_diag::set_text_valign);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    return label&&prop_set_int(class_label,label,"VerticalAlignment",v);} // UI2.VerticalAlignment: Top 0, Bottom 1, Center 2
bool engine_set_rect(void*,void* widget,const oui::Rect* r){
    hook_diag::Scope diagnostic(hook_diag::set_rect);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    void* type=object?fn<void*(*)(void*)>(ObjectClass)(object):nullptr;
    // The object's own class: Label overrides Y (its baseline), as Kabuki notes.
    hook_diag::stage(hook_diag::set_rect,2); // managed rect setters
    return type&&r&&prop_set_float(type,object,"X",r->x)&&prop_set_float(type,object,"Y",r->y)&&
        prop_set_float(type,object,"Width",r->w)&&prop_set_float(type,object,"Height",r->h);}
bool engine_set_hold(void*,int ms){
    hook_diag::Scope diagnostic(hook_diag::set_hold);
    options_hold_ms.store(std::uint64_t(ms<300?300:ms>1500?1500:ms),std::memory_order_relaxed);return true;}
bool engine_set_open(void*,int mode,std::uint32_t combo){
    hook_diag::Scope diagnostic(hook_diag::set_open);
    const auto mask=oui::open_buttons(mode,combo);
    std::uint64_t cur=open_config.load(std::memory_order_acquire);
    while(std::uint32_t(cur)!=mask){
        if(open_config.compare_exchange_weak(cur,
            pack_open_config(std::uint32_t(cur>>32)+1u,mask),
            std::memory_order_acq_rel,std::memory_order_acquire))break;
    }
    return true;}
bool engine_set_recording(void*,bool on){
    hook_diag::Scope diagnostic(hook_diag::set_recording);
    clear_deferred_down();
    if(on){
        recording_buttons.store(true,std::memory_order_release);
        bump_open_generation();
    }else{
        bump_open_generation();
        recording_buttons.store(false,std::memory_order_release);
    }
    gesture_requested.store(false,std::memory_order_release);
    pending_down.store(0,std::memory_order_release);
    return true;}
// Union over controllers: an idle second pad adds nothing, so it cannot reset the recorder.
// A pad not polled for 250 ms (disconnected mid-hold) no longer counts.
std::uint32_t engine_held_buttons(void*){
    hook_diag::Scope diagnostic(hook_diag::held_buttons);
    std::uint32_t held=0;const std::uint64_t now=now_ms();
    for(int i=0;i<8;i++)
        {const std::uint64_t at=held_at[i].load(std::memory_order_relaxed); // newer than now (race) = fresh
         if(at&&(at>=now||now-at<250))held|=held_by_pad[i].load(std::memory_order_relaxed);}
    return held;}
std::uint64_t engine_now_ms(void*){
    hook_diag::Scope diagnostic(hook_diag::now_ms);return now_ms();}
constexpr oui::Builder::Vt engine_vt{
    engine_add_panel,engine_add_label,engine_set_text,engine_set_visible,engine_set_color,
    engine_screen_w,engine_screen_h,engine_set_capture,engine_send,
    engine_add_image,engine_set_image,engine_set_tint,engine_set_text_style,engine_set_rect,engine_set_hold,engine_send_text,engine_text_width,engine_set_text_valign,engine_set_open,engine_set_recording,engine_held_buttons,engine_now_ms};
oui::Builder ui_builder(){return oui::Builder{&engine_vt,nullptr};}
void refresh_text(){
    char text[text_limit];
    if(load_feed<text_limit>("text.bin",text,sizeof text)&&std::strcmp(text,last_text)){
        std::snprintf(last_text,sizeof last_text,"%s",text);
        oui::Builder b=ui_builder();
        {hook_diag::Scope callback(hook_diag::text_feed);
         hook_diag::stage(hook_diag::text_feed,2); // app state parse + widget updates
         oui::app::on_text(text,b);}
        text_updates.fetch_add(1,std::memory_order_relaxed);}
    // The chat feed, on the same beat, handed over only when it changed.
    static char chat[chat_limit];
    if(load_feed<chat_limit>("chat.bin",chat,sizeof chat)&&std::strcmp(chat,last_chat)){
        std::memcpy(last_chat,chat,std::strlen(chat)+1);
        oui::Builder b=ui_builder();
        {hook_diag::Scope callback(hook_diag::chat_feed);
         hook_diag::stage(hook_diag::chat_feed,2); // chat parse + widget updates
         oui::app::on_chat(chat,b);}}
}
bool try_create(){
    if(create_attempts.fetch_add(1,std::memory_order_relaxed)>=create_attempt_limit)return false;
    // Kabuki-proven layer: our OWN scene added to Application.RootScene with
    // ScreenRenderOverlay - the Game container scene never renders our widgets.
    void* app=app_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(app_handle):nullptr;
    if(!app){note_async("WIDGET no application instance yet");return false;}
    void* root_scene=nullptr;
    if(!prop_get_object(class_application,app,"RootScene",&root_scene)){note_async("WIDGET RootScene missing");return false;}
    std::uint32_t root_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(root_scene,1);
    if(!root_pin){note_async("WIDGET root scene pin failed");return false;}
    void* scene=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_scene);
    if(!scene){note_async("WIDGET scene allocation failed");free_handle(root_pin);return false;}
    fn<void(*)(void*)>(ObjectInit)(scene);
    std::uint32_t scene_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(scene,1);
    if(!scene_pin){note_async("WIDGET scene pin failed");free_handle(root_pin);return false;}
    int yes=1,no=0;
    if(!prop_set_int(class_scene,scene,"Focusable",no)||
       !prop_set_int(class_scene,scene,"ScreenFixedTransform",yes)||
       !prop_set_int(class_scene,scene,"ScreenRenderOverlay",yes)){
        note_async("WIDGET scene flags failed");free_handle(scene_pin);free_handle(root_pin);return false;}
    void* root=nullptr;
    if(!prop_get_object(class_scene,scene,"RootWidget",&root)){
        note_async("WIDGET scene RootWidget missing");free_handle(scene_pin);free_handle(root_pin);return false;}
    std::uint32_t root_widget_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(root,1);
    if(!root_widget_pin){
        note_async("WIDGET root widget pin failed");free_handle(scene_pin);free_handle(root_pin);return false;}
    float screen=0;if(!prop_get_float(class_widget,root,"Width",screen)||screen<=1)screen=1920;
    ui_screen_w=screen;ui_screen_h=1080;
    // Transfer pin ownership to the globals before app::build: engine_add_*
    // resolves the scene root through scene_root_handle, and release_scene_handles
    // is the sole owner from this point on.
    root_scene_handle=root_pin;root_pin=0;
    scene_handle=scene_pin;scene_pin=0;
    scene_root_handle=root_widget_pin;root_widget_pin=0;

    // The application builds its UI through the oui API; the engine only
    // provides the scene and the Builder.
    oui::Builder builder=ui_builder();
    bool built;
    {hook_diag::Scope callback(hook_diag::build);built=oui::app::build(builder);}
    if(!built){
        note_async("WIDGET app build refused");
        release_scene_handles(); // the half-built scene was never added to RootScene
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    // Publish the scene. AddScene lives on the runtime class of the root scene
    // object (inherited), exactly like the reference.
    void* root_class=fn<void*(*)(void*)>(ObjectClass)(root_scene);
    Method* add_scene=method_inherited(root_class,"AddScene",1);
    if(!add_scene){note_async("WIDGET AddScene method missing");
        release_scene_handles();
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    void* scene_args[1];scene_args[0]=scene;void* exception=nullptr;bool ok_invoke=false;
    invoke_ex(add_scene,root_scene,scene_args,ok_invoke,&exception);
    if(!ok_invoke){describe_exception("AddScene",exception);note_async("WIDGET AddScene failed");
        release_scene_handles();
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    removal_requested=false;
    bool appended=false;(void)prop_get_bool(class_scene,scene,"IsAppended",&appended);
    widgets_created.store(1,std::memory_order_release);
    note_async("WIDGET scene added screen=%.0f appended=%d",screen,appended);
    return true;}
// 0 pending (scene removal queued / still appended), 1 done, -1 error.
// The reference tears the whole scene down via RemoveFromSuperScene and polls
// IsAppended across UI callbacks; per-widget RemoveFromParent cannot finish it.
int remove_widgets(){
    void* scene=scene_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_handle):nullptr;
    if(!scene){
        const bool had_scene=scene_handle!=0;
        release_scene_handles();
        free_handle(app_handle);
        note_async("WIDGET removed (no scene)");
        return had_scene?-1:1;}
    bool appended=false;
    if(!prop_get_bool(class_scene,scene,"IsAppended",&appended)){note_async("WIDGET IsAppended unreadable");return 0;}
    if(appended){
        if(!removal_requested){
            Method* remove=method_inherited(class_scene,"RemoveFromSuperScene",0);
            if(!remove){note_async("WIDGET RemoveFromSuperScene missing");return -1;}
            void* exception=nullptr;bool ok_invoke=false;
            invoke_ex(remove,scene,nullptr,ok_invoke,&exception);
            if(!ok_invoke){describe_exception("RemoveFromSuperScene",exception);return -1;}
            removal_requested=true;note_async("WIDGET scene removal requested");}
        return 0;} // still appended: next UI callback re-checks
    release_scene_handles();
    free_handle(app_handle);
    note_async("WIDGET scene removed and handles freed");
    return 1;
}
void update_hook(Object* instance){
    hook_diag::Scope diagnostic(hook_diag::upd);
    hook_diag::stage(hook_diag::upd,2); // original Update
    Update prior=original.load(std::memory_order_acquire);if(prior)prior(instance);
    hook_diag::stage(hook_diag::upd,3); // original returned
    ActiveGuard active(update_active);
    if(!enabled.load(std::memory_order_seq_cst))return;
    auto tick=updates.fetch_add(1,std::memory_order_relaxed)+1;
    hook_diag::stage(hook_diag::upd,4); // scene probe
    if(!root_found.load(std::memory_order_acquire)&&scene_attempts.load()<3&&(tick==1||tick==61||tick==121))observe_scene();
    hook_diag::stage(hook_diag::upd,5); // scene probe returned
    if(!draws(request.mode))return;
    // The Update callback's instance IS the Application; pin it once so scene
    // creation can ask it for RootScene (captured before the stop check only
    // while we may still build).
    hook_diag::stage(hook_diag::upd,6); // pin application
    if(!teardown.load(std::memory_order_acquire)&&!app_handle&&instance)
        app_handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(instance,1);
    // Stop is checked first so no new widgets appear after a stop request, even
    // when creation never succeeded.
    hook_diag::stage(hook_diag::upd,7); // removal / teardown
    if(teardown.load(std::memory_order_acquire)){
        int state=widget_removed.load(std::memory_order_relaxed);
        // 0: poll every callback (queued removal may take frames). -1 with live
        // scene handles: one bounded retry. 1: done.
        if(state==0){
            int progress=remove_widgets();
            if(progress!=0)widget_removed.store(progress,std::memory_order_release);}
        else if(state==-1&&!cleanup_retry_used&&scene_handle){
            cleanup_retry_used=true;
            widget_removed.store(remove_widgets(),std::memory_order_release);}
        return;}
    if(widgets_created.load(std::memory_order_acquire)<=0){
        if(tick>=create_delay_ticks&&create_attempts.load(std::memory_order_relaxed)<create_attempt_limit){
            hook_diag::stage(hook_diag::upd,8); // widget creation
            if(try_create()&&widgets_created.load()>0){
                hook_diag::stage(hook_diag::upd,9); // initial feeds
                refresh_text();}
            hook_diag::stage(hook_diag::upd,10); // creation/feeds returned
        }
        return;}
    hook_diag::stage(hook_diag::upd,11); // periodic feeds (state parse + UI updates)
    if((tick%text_period_ticks)==0)refresh_text();
    hook_diag::stage(hook_diag::upd,12); // feeds returned / idle watchdog
    oui::Builder builder=ui_builder();
    if(capture.load(std::memory_order_acquire)&&
       (!holding.load(std::memory_order_acquire)||(request.shell_app>0&&!focus_held.load(std::memory_order_acquire)))&&
       !teardown.load(std::memory_order_acquire))hold_game();
    if(!capture.load(std::memory_order_acquire)&&(focus_held.load(std::memory_order_acquire)||impose_held.load(std::memory_order_acquire)))
        (void)release_game("retry",true);
    bool forced_close=false;
#ifndef OVERLAY_APP_LAB
    if((holding.load(std::memory_order_acquire)||capture.load(std::memory_order_acquire))&&[&]{
        const auto now=now_ms(); // reuse this existing clock read only
        hook_diag::last_upd_ms.store(now,std::memory_order_relaxed);
        // The pad thread can store a newer clock than ours: future input is fresh, not a wrap.
        const auto last=last_input_ms.load(std::memory_order_acquire);
        return now>last&&now-last>hold_idle_ms;
    }()){
        // Nothing reached us for a while: maybe ShellUI sees no pad without focus. Close.
        forced_close=true;
        (void)release_game("idle");
        builder.set_recording(false); // discard queued gestures/input before app callbacks
        builder.set_capture(false);
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::ForcedClose,builder);}}
#endif
    hook_diag::stage(hook_diag::upd,13); // app tick / widget updates
    {hook_diag::Scope callback(hook_diag::tick);oui::app::on_tick(tick,builder);}
    hook_diag::stage(hook_diag::upd,14); // tick returned / gesture
    if(gesture_requested.exchange(false,std::memory_order_acq_rel)&&!forced_close){
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::Chord,builder);}
        note_async("GESTURE chords=%u",chords.load());}
    hook_diag::stage(hook_diag::upd,15); // pad dispatch
    if(capture.load(std::memory_order_acquire)){
        float x=0,y=0;std::uint32_t bx=stick_x.load(std::memory_order_relaxed),by=stick_y.load(std::memory_order_relaxed);
        std::memcpy(&x,&bx,4);std::memcpy(&y,&by,4);
        {hook_diag::Scope callback(hook_diag::app_pad);
         oui::app::on_pad(pending_down.exchange(0,std::memory_order_acq_rel),x,y,builder);}}
    hook_diag::stage(hook_diag::upd,16); // pad dispatch returned
}
void note_share(std::uint64_t at){
    std::uint64_t prior=last_share_at.load(std::memory_order_relaxed);
    unsigned n=share_events.fetch_add(1,std::memory_order_relaxed)+1;
    if(prior&&at>=prior&&at-prior<=350)double_presses.fetch_add(1,std::memory_order_relaxed);
    last_share_at.store(at,std::memory_order_relaxed);
    if(n<=5||n%50==0)note_async("SHARE n=%u delta=%lldms buttons=%x",n,(long long)(prior?at-prior:0),
        last_buttons.load(std::memory_order_relaxed));
}
// Runs on the pad thread; timestamps are explicit for deterministic host tests.
std::uint32_t poll_open_gesture_state(std::uint32_t buttons,std::uint64_t now,int device,bool& gated){
    const int d=pad_slot(device);
    consumed_buttons[d].fetch_and(buttons,std::memory_order_relaxed);
    const bool rec=recording_buttons.load(std::memory_order_acquire);
    const std::uint64_t cfg=open_config.load(std::memory_order_acquire);
    const std::uint32_t mask=std::uint32_t(cfg),gen=std::uint32_t(cfg>>32);
    if(pad_open_gen[d].load(std::memory_order_relaxed)!=gen){
        pad_open_gen[d].store(gen,std::memory_order_relaxed);
        options_since[d].store(0,std::memory_order_relaxed);
        options_fired[d].store(false,std::memory_order_relaxed);
        gesture_release[d].store(true,std::memory_order_release);
    }
    if(rec||gesture_release[d].load(std::memory_order_acquire)){
        options_since[d].store(0,std::memory_order_relaxed);
        options_fired[d].store(false,std::memory_order_relaxed);
        if(!buttons&&!rec)gesture_release[d].store(false,std::memory_order_release);
        gated=true;
        return mask;}
    gated=false;
    if((buttons&mask)==mask){
        const std::uint64_t since=options_since[d].load(std::memory_order_relaxed);
        if(!since)options_since[d].store(now,std::memory_order_relaxed);
        else if(now>=since&&now-since>=options_hold_ms.load(std::memory_order_relaxed)&&
                !options_fired[d].exchange(true,std::memory_order_acq_rel)){
            if(capture.load(std::memory_order_acquire)&&mask!=bit_options){
                deferred_down[d].store(0,std::memory_order_release);
                consumed_buttons[d].store(mask,std::memory_order_release);
            }
            chords.fetch_add(1,std::memory_order_relaxed);
            gesture_requested.store(true,std::memory_order_release);}}
    else{
        options_since[d].store(0,std::memory_order_relaxed);
        options_fired[d].store(false,std::memory_order_relaxed);}
    return mask;
}
[[maybe_unused]] void poll_open_gesture(std::uint32_t buttons,std::uint64_t now,int device=0){ // tests drive the gesture through this
    bool gated=false;(void)poll_open_gesture_state(buttons,now,device,gated);
}
PadData pad_hook(int device){
    hook_diag::Scope diagnostic(hook_diag::pad);
    hook_diag::stage(hook_diag::pad,2); // original GetData / pad read
    PadCall prior=pad_original.load(std::memory_order_acquire);
    PadData data{};
    if(prior)data=prior(device);
    hook_diag::stage(hook_diag::pad,3); // pad read returned
    ActiveGuard active(pad_active);
    if(!input_enabled.load(std::memory_order_seq_cst))return data;
    pad_polls.fetch_add(1,std::memory_order_relaxed);
    // Intercepted is PSM metadata, not a held physical button.
    std::uint32_t buttons=data.buttons&0x7fffffffu;
    last_buttons.store(buttons,std::memory_order_relaxed);
    const int d=pad_slot(device);
    held_by_pad[d].store(buttons,std::memory_order_relaxed);held_at[d].store(now_ms(),std::memory_order_relaxed);
    hook_diag::stage(hook_diag::pad,4); // opening gesture
    bool gesture_gated=false;
    const auto mask=poll_open_gesture_state(buttons,now_ms(),device,gesture_gated);
    hook_diag::stage(hook_diag::pad,5); // capture / repeats
    if(capture.load(std::memory_order_acquire)){
        std::uint32_t down=data.down&~(bit_l3|bit_r3);
        const bool defer=mask!=bit_options&&!gesture_gated;
        if(defer){
            down&=~consumed_buttons[d].load();
            deferred_down[d].fetch_or(down&mask&buttons);
            // Deliver each released member once; no repeats while reserved.
            const auto released=deferred_down[d].fetch_and(buttons)&~buttons;
            down=(down&~mask)|released;
        }else deferred_down[d].store(0);
        // Held D-pad, Square, L1 and R1 repeat, as in the system's own menus and keyboard:
        // after 350 ms, every 60 ms. Per controller (the hook is called per device).
        {constexpr std::uint32_t repeat=0x1|0x2|0x4|0x8|0x10|0x400|0x800;
         static std::uint64_t held[8][12],last[8][12];
         const std::uint64_t now=now_ms();
         if(repeat_reset.exchange(false,std::memory_order_acq_rel)){std::memset(held,0,sizeof held);std::memset(last,0,sizeof last);}
         for(int i=0;i<12;i++){const std::uint32_t bit=1u<<i;if(!(repeat&bit)||(defer&&(mask&bit)))continue;
             if(!(buttons&bit)){held[d][i]=0;continue;}
             if(!held[d][i]){held[d][i]=last[d][i]=now;continue;}
             if(now-held[d][i]>=350&&now-last[d][i]>=60){last[d][i]=now;down|=bit|oui::app::kPadRepeat;}}}
        if(down){
            last_input_ms.store(now_ms(),std::memory_order_relaxed);
            pending_down.fetch_or(down,std::memory_order_acq_rel);
            // Calibration evidence: which bit each button is (only Cross, L3, R3 are known).
            if(pad_logged.fetch_add(1,std::memory_order_relaxed)<200)note_async("PAD down=%x",down);}
        std::uint32_t x,y;std::memcpy(&x,&data.lx,4);std::memcpy(&y,&data.ly,4);
        stick_x.store(x,std::memory_order_relaxed);stick_y.store(y,std::memory_order_relaxed);}
    hook_diag::stage(hook_diag::pad,6); // capture returned / quiet pad
    if(holding.load(std::memory_order_acquire)||capture.load(std::memory_order_acquire)){
        // ShellUI has the controller for our panel: its own menus get a quiet pad (Kabuki
        // swallows these events too). We read the presses above.
        PadData quiet{};quiet.skip=data.skip;return quiet;}
    return data;
}
void share_hook(void* event){
    hook_diag::Scope diagnostic(hook_diag::share);
    hook_diag::stage(hook_diag::share,2); // original OnShareButton
    if(ShareCall prior=share_original.load(std::memory_order_acquire))prior(event);
    if(!input_enabled.load(std::memory_order_acquire))return;
    hook_diag::stage(hook_diag::share,3); // original returned / share handling
    note_share(now_ms());
}
bool resolve_update_methods(){
    void* pui=image("/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
    void* app=image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
    Method* update=method(pui,"Sce.PlayStation.PUI","Application","Update",0);
    find_scene=method(app,"Sce.Vsh.ShellUI.AppSystem","LayerManager","FindContainerSceneByPath",1);
    root_getter=method(pui,"Sce.PlayStation.PUI.UI2","Scene","get_RootWidget",0);
    if(!update||!find_scene||!root_getter||!signature(update,true,0,kind_void)||
       !signature(find_scene,false,1,kind_class)||!signature(root_getter,true,0,kind_class)){
        note("REFUSED required methods/signature missing update=%p find=%p root=%p",update,find_scene,root_getter);return false;}
    if(draws(request.mode)){
        class_application=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI","Application");
        class_scene=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Scene");
        Method* root_scene_getter=class_application?fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_application,"get_RootScene",0):nullptr;
        class_widget=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Widget");
        class_panel=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Panel");
        class_label=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Label");
        method_text_width=class_label?fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_label,"GetTextWidth",0):nullptr;
        if(method_text_width&&!signature(method_text_width,true,0,0x0c))method_text_width=nullptr;
        class_font=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","UIFont");
        // Classes are validated before every MethodFromName: a null class is not a
        // safe lookup input in the real runtime, only in our fake.
        if(!class_widget||!class_panel||!class_label||!class_font||!class_application||!class_scene){
            note("REFUSED widget classes missing widget=%p panel=%p label=%p font=%p app=%p scene=%p",
                class_widget,class_panel,class_label,class_font,class_application,class_scene);return false;}
        if(!root_scene_getter||!signature(root_scene_getter,true,0,kind_class)){
            note("REFUSED Application.RootScene signature missing getter=%p",root_scene_getter);return false;}
        method_append=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_widget,"AppendChild",1);
        method_find=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_widget,"FindWidgetByName",1);
        Method* font_ctor=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_font,".ctor",3);
        method_font_ctor=font_ctor;
        class_image=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","ImageBox");
        class_asset=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI","ImageAsset");
        method_asset_ctor=class_asset?method_taking(class_asset,".ctor","System.String"):nullptr;
        describe_types();
        if(!validate_uicolor_abi())return false;
        void* core=image("/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
        if(!validate_paddata_abi(method(core,"Sce.PlayStation.Core.Input","GamePad","GetData",1)))return false;
        note("PICTURES image=%p asset=%p ctor=%p",class_image,class_asset,method_asset_ctor);
        Method* remove_scene=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_scene,"RemoveFromSuperScene",0);
        if(!method_append||!font_ctor||!remove_scene||
           !signature(method_append,true,1,kind_void)||!signature(font_ctor,true,3,kind_void)||
           !signature(remove_scene,true,0,kind_void)){
            note("REFUSED widget methods/signature missing append=%p find=%p detach=%p font_ctor=%p",
                method_append,method_find,remove_scene,font_ctor);return false;}}
    void* entry=fn<void*(*)(void*)>(CompileMethod)(update);
    note("RESOLVED Update=%p FindContainerSceneByPath=%p RootWidget=%p",entry,find_scene,root_getter);
    if(entry){ // log-only evidence for the hook stage. Never read code bytes:
        // Mono JIT pages here are not data-readable (a memcpy at the entry
        // killed SceShellUI on console, 2026-11-02).
        auto query=fn<ProtectionQuery>(QueryProtection);
        void* lo=nullptr,*hi=nullptr;int prot=0;
        int qrc=query?query(entry,&lo,&hi,&prot):-999;
        note("HOOKDIAG entry=%p qrc=%d prot=%d lo=%p hi=%p",entry,qrc,prot,lo,hi);}
    resolved_update_entry=entry;
    return entry&&now_ms()<request.deadline_ms;
}
void hook_step(const char* text){note("HOOKSTEP %s",text);}
void cleanup_uninstalled_hooks(){
    auto do_munmap=fn<MunmapCall>(TargetMunmap);
    if(!update_hook_store.was_installed){
        original.store(nullptr,std::memory_order_release);
        discard_uninstalled_hook(update_hook_store,do_munmap);
    }
    if(!pad_hook_store.was_installed){
        pad_original.store(nullptr,std::memory_order_release);
        discard_uninstalled_hook(pad_hook_store,do_munmap);
    }
    if(!share_hook_store.was_installed){
        share_original.store(nullptr,std::memory_order_release);
        discard_uninstalled_hook(share_hook_store,do_munmap);
    }
}
void hook_failure(const Hook& hook,void* entry){
    std::uint8_t bytes[16]{};std::memcpy(bytes,hook.before,sizeof bytes);
    void* lo=nullptr;void* hi=nullptr;int prot=0;
    auto at=reinterpret_cast<std::uintptr_t>(entry);
    bool readable=entry&&fn<ProtectionQuery>(QueryProtection)(entry,&lo,&hi,&prot)==0&&
        (prot&PROT_READ)&&reinterpret_cast<std::uintptr_t>(lo)<=at&&
        at<=UINTPTR_MAX-16&&at+16<=reinterpret_cast<std::uintptr_t>(hi);
    if(readable)std::memcpy(bytes,entry,sizeof bytes);
    // If reading was refused, report only bytes already captured by prepare_hook.
    const auto* b=bytes;
    note("HOOKFAIL bytes=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x readable=%d prot=0x%x",
        b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15],readable,prot);
}
bool prepare_update_hook(void* entry){
    auto query=fn<ProtectionQuery>(QueryProtection);
    note("HOOKSTEP prepare begin");
    if(!prepare_hook(update_hook_store,entry,reinterpret_cast<void*>(&update_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)){
        hook_failure(update_hook_store,entry);
        note("REFUSED Update alignment, permissions or relocatable prologue");return false;}
    auto length=native_patch_length(update_hook_store.before);
    note("HOOKSTEP prepared len=%zu bytes=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x tramp=%p",
        (std::size_t)length,
        update_hook_store.before[0],update_hook_store.before[1],update_hook_store.before[2],update_hook_store.before[3],
        update_hook_store.before[4],update_hook_store.before[5],update_hook_store.before[6],update_hook_store.before[7],
        update_hook_store.before[8],update_hook_store.before[9],update_hook_store.before[10],update_hook_store.before[11],
        update_hook_store.before[12],update_hook_store.before[13],update_hook_store.before[14],update_hook_store.before[15],
        update_hook_store.trampoline);
    original.store(reinterpret_cast<Update>(update_hook_store.trampoline),std::memory_order_release);
    note("HOOKSTEP install begin");
    if(!install_hook(update_hook_store,query)){cleanup_uninstalled_hooks();note("REFUSED hook installation/protection restore");return false;}
    note("HOOKSTEP installed");
    return true;
}
bool install_pad_hook(){
    void* core=image("/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    Method* get_data=method(core,"Sce.PlayStation.Core.Input","GamePad","GetData",1);
    if(!get_data||!validate_paddata_abi(get_data)){
        note("REFUSED GamePad.GetData missing for toggle");return false;}
    void* pad_entry=fn<void*(*)(void*)>(CompileMethod)(get_data);
    if(!pad_entry||now_ms()>=request.deadline_ms)return false;
    auto query=fn<ProtectionQuery>(QueryProtection);
    if(!prepare_hook(pad_hook_store,pad_entry,reinterpret_cast<void*>(&pad_hook),query,
                     fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap))){
        hook_failure(pad_hook_store,pad_entry);
        note("REFUSED pad hook preparation");return false;}
    pad_original.store(reinterpret_cast<PadCall>(pad_hook_store.trampoline),std::memory_order_release);
    if(!install_hook(pad_hook_store,query)){cleanup_uninstalled_hooks();note("REFUSED pad hook installation");return false;}
    return true;
}
bool resolve_input_methods(){
    void* core=image("/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    void* capture=image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.CaptureMenu.dll");
    Method* get_data=method(core,"Sce.PlayStation.Core.Input","GamePad","GetData",1);
    Method* on_share=method(capture,"Sce.Vsh.ShellUI.CaptureMenu","EventManager","OnShareButton",1);
    if(!get_data||!on_share||!validate_paddata_abi(get_data)||!signature(on_share,false,1,kind_void)){
        note("REFUSED input methods/signature missing get=%p share=%p",get_data,on_share);return false;}
    void* pad_entry=fn<void*(*)(void*)>(CompileMethod)(get_data);
    void* share_entry=fn<void*(*)(void*)>(CompileMethod)(on_share);
    note("RESOLVED GamePad.GetData=%p EventManager.OnShareButton=%p",pad_entry,share_entry);
    if(!pad_entry||!share_entry||now_ms()>=request.deadline_ms)return false;
    auto query=fn<ProtectionQuery>(QueryProtection);
    if(!prepare_hook(pad_hook_store,pad_entry,reinterpret_cast<void*>(&pad_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)||
       !prepare_hook(share_hook_store,share_entry,reinterpret_cast<void*>(&share_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)){
        hook_failure(pad_hook_store,pad_entry);hook_failure(share_hook_store,share_entry);
        cleanup_uninstalled_hooks();
        note("REFUSED input hook preparation");return false;}
    pad_original.store(reinterpret_cast<PadCall>(pad_hook_store.trampoline),std::memory_order_release);
    share_original.store(reinterpret_cast<ShareCall>(share_hook_store.trampoline),std::memory_order_release);
    if(!install_hook(pad_hook_store,query)||!install_hook(share_hook_store,query)){
        cleanup_uninstalled_hooks();
        note("REFUSED input hook installation");return false;}
    input_enabled.store(true,std::memory_order_release);
    return true;
}
void publish(State state){
    Status s;s.token=request.token;s.at_ms=now_ms();s.state=state;s.updates=updates.load();
    s.scene_attempts=scene_attempts.load();s.game_found=game_found.load();s.root_found=root_found.load();
    s.hook_installed=(update_hook_store.was_installed?1:0)+(pad_hook_store.was_installed?1:0)+(share_hook_store.was_installed?1:0);
    s.hook_removed=(update_hook_store.was_installed&&!update_hook_store.installed?1:0)+
        (pad_hook_store.was_installed&&!pad_hook_store.installed?1:0)+
        (share_hook_store.was_installed&&!share_hook_store.installed?1:0);
    s.widgets_created=widgets_created.load();s.widget_removed=widget_removed.load();
    s.create_attempts=create_attempts.load();s.text_updates=text_updates.load();
    s.pad_polls=pad_polls.load();s.share_events=share_events.load();s.chords=chords.load();
    s.double_presses=double_presses.load();s.last_buttons=last_buttons.load();
    (void)write_file(worker_dir,"status.bin",s);
}
// Lab-only: no Mono, hooks, focus calls or Observing status heartbeat.
State run_audio_probe(){
    using Open=int(*)(int,int,int,unsigned,unsigned,unsigned);
    using Output=int(*)(int,const void*);using Input=int(*)(int,void*);using Close=int(*)(int);
    for(unsigned i=AudioOutInit;i<=AudioOutClose;i++)if(!request.functions[i]){
        note("AUDIOPROBE missing %s",symbols[i]);return State::Refused;}
    const int init=fn<int(*)()>(AudioOutInit)();note("AUDIOPROBE init rc=0x%08x",unsigned(init));
    if(init!=0&&init!=static_cast<int>(0x8026000e))return State::Failed;
    const int out=fn<Open>(AudioOutOpen)(0xff,0,0,256,48000,1);
    note("AUDIOPROBE out open user=0xff type=0 grain=256 rate=48000 param=1 rc=0x%08x",unsigned(out));
    if(out<0)return State::Failed;
    alignas(64) std::int16_t tone[512],samples[256];
    int mic=-1,mic_rc=-1,user=-1,user_rc=-1,last_out=0,last_in=0,peak=0;
    std::uint64_t passes=0,out_errors=0,in_errors=0,count=0,next_open=0;
    const auto began=now_ms();auto last_log=began;double phase=0,squares=0;
    const bool have_mic=request.functions[AudioInOpen]&&request.functions[AudioInInput]&&
        request.functions[AudioInClose]&&request.functions[UserGetForegroundUser];
    if(!have_mic)note("AUDIOPROBE mic functions missing; tone-only, rc=-1 means unavailable/not called");
    auto foreground=[&]{user=-1;user_rc=request.functions[UserGetForegroundUser]?
        fn<int(*)(int*)>(UserGetForegroundUser)(&user):-1;};
    auto report=[&]{
        foreground();int app=-1;
        if(request.functions[RunningBigApp])app=fn<RunningBigAppCall>(RunningBigApp)();
        const double peak_db=peak?20*std::log10(double(peak)/32768.0):-INFINITY;
        const double rms_db=count&&squares>0?10*std::log10(squares/double(count)/(32768.0*32768.0)):-INFINITY;
        note("AUDIOPROBE elapsed=%.1fs passes=%llu out_fail=%llu out_rc=0x%08x mic=%d mic_open_rc=0x%08x "
             "peak=%.1fdBFS rms=%.1fdBFS samples=%llu in_fail=%llu in_rc=0x%08x user=0x%x user_rc=0x%08x app=0x%x",
             double(now_ms()-began)/1000,(unsigned long long)passes,(unsigned long long)out_errors,unsigned(last_out),
             mic,unsigned(mic_rc),peak_db,rms_db,(unsigned long long)count,(unsigned long long)in_errors,
             unsigned(last_in),unsigned(user),unsigned(user_rc),unsigned(app));
        peak=0;squares=0;count=0;last_log=now_ms();};
    char stop[256];path(stop,sizeof stop,worker_dir,"stop-probe");
    note("AUDIOPROBE start 440Hz -20dBFS peak; stop=%s deadline=%llu",stop,(unsigned long long)request.deadline_ms);
    while(now_ms()<request.deadline_ms){
        if(access(stop,F_OK)==0){note("AUDIOPROBE stop-probe found");break;}
        const auto now=now_ms();
        if(mic<0&&now>=next_open){next_open=now+5000;foreground();
            mic_rc=have_mic&&user_rc==0?fn<Open>(AudioInOpen)(user,0,0,256,48000,1):-1;
            note("AUDIOPROBE mic open user=0x%x user_rc=0x%08x type=0 grain=256 rate=48000 param=1 rc=0x%08x",
                unsigned(user),unsigned(user_rc),unsigned(mic_rc));
            if(mic_rc>=0)mic=mic_rc;}
        for(unsigned i=0;i<256;i++){
            const auto sample=std::int16_t(std::sin(phase)*3276.7);tone[2*i]=sample;tone[2*i+1]=sample;
            phase+=2*3.141592653589793*440/48000;if(phase>=2*3.141592653589793)phase-=2*3.141592653589793;}
        // Keep capture and blocking playback in step: exactly one grain each per pass.
        last_out=fn<Output>(AudioOutOutput)(out,tone);++passes;if(last_out<0)++out_errors;
        if(mic>=0){last_in=fn<Input>(AudioInInput)(mic,samples);
            if(last_in<0){++in_errors;note("AUDIOPROBE input rc=0x%08x close rc=0x%08x",unsigned(last_in),
                    unsigned(fn<Close>(AudioInClose)(mic)));mic=-1;next_open=now_ms()+5000;}
            else {for(int sample:samples){int a=sample<0?-sample:sample;if(a>peak)peak=a;squares+=double(sample)*sample;}count+=256;}}
        if(last_out<0)usleep(5333); // failed output must not spin at full CPU
        if(now_ms()-last_log>=1000)report();
    }
    report();
    if(mic>=0)note("AUDIOPROBE mic close rc=0x%08x",unsigned(fn<Close>(AudioInClose)(mic)));
    const int drained=fn<Output>(AudioOutOutput)(out,nullptr);note("AUDIOPROBE drain rc=0x%08x",unsigned(drained));
    const int closed=fn<Close>(AudioOutClose)(out);note("AUDIOPROBE out close rc=0x%08x",unsigned(closed));
    const State result=passes&&!out_errors&&drained>=0&&closed>=0?State::Passed:State::Failed;
    note("AUDIOPROBE final state=%d (output API result; inspect mic metrics and listen for tone)",int(result));return result;
}
#include "relay_worker.inc"
void drain_callbacks(){
    enabled.store(false,std::memory_order_seq_cst);
    input_enabled.store(false,std::memory_order_seq_cst);
    for(unsigned wait=0;wait<200&&(update_active.load(std::memory_order_acquire)||pad_active.load(std::memory_order_acquire));wait++)
        usleep(10000);
}
State run(){
    if(request.mode==Mode::AudioProbe)return run_audio_probe();
    domain=fn<void*(*)()>(RootDomain)();if(!domain){note("REFUSED root domain missing");return State::Refused;}
    void* thread=fn<void*(*)(void*)>(ThreadAttach)(domain);if(!thread){note("REFUSED Mono thread attach");return State::Refused;}
    State result=State::Refused;
    do {
        if(request.mode==Mode::Input){
            if(!resolve_input_methods())break;
            note("OBSERVING pad and share for at most60seconds; pure pass-through, no button changes");
        } else {
            void* entry=nullptr;
            if(!resolve_update_methods()||!(entry=resolved_update_entry))break;
            if(request.mode==Mode::Resolve){result=State::Resolved;break;}
            if(!prepare_update_hook(entry))break;
            if(draws(request.mode)){
                if(!install_pad_hook())break;
                input_enabled.store(true,std::memory_order_release);
            }
            enabled.store(true,std::memory_order_release);
            note("OBSERVING Update%s for %s; %s",
                draws(request.mode)?" plus the app's widgets":"",
                request.mode==Mode::Service?"as long as the loader's keepalive is fresh":
                request.mode==Mode::Widget?"at most 60 seconds":"at most 8 seconds",
                draws(request.mode)?"widgets removed on stop or deadline":"no widgets, pad hooks or focus calls");
        }
        if(request.mode==Mode::Service)relay_worker.start();
        auto deadline=now_ms()+(request.mode==Mode::Widget||request.mode==Mode::Input?60000:8000);
        if(deadline>request.deadline_ms)deadline=request.deadline_ms;
        const std::uint64_t began=now_ms();
        for(;;){
            std::uint64_t stop=0;if(read_file(worker_dir,"stop.bin",stop)&&stop==request.token)break;
            if(request.mode==Mode::Service){
                // No fixed end: the loader's heartbeat keeps it. A stale or foreign one
                // (the loader is gone) ends it, after a grace for the first beat.
                Keepalive k;const std::uint64_t now=now_ms();
                const bool fresh=read_file(worker_dir,"keepalive.bin",k)&&k.signature==magic&&
                    k.token==request.token&&k.at_ms<=now+1000&&(k.at_ms>now||now-k.at_ms<keepalive_stale_ms);
                if(!fresh&&now-began>2*keepalive_stale_ms){note("SERVICE keepalive stale; tearing down");break;}
            } else if(now_ms()>=deadline)break;
            publish(State::Observing);
            for(unsigned slice=0;slice<10;slice++){
                if(!capture.load(std::memory_order_acquire)&&(focus_held.load(std::memory_order_acquire)||impose_held.load(std::memory_order_acquire)))
                    (void)release_game("background retry",true,true);
                if(draws(request.mode))oui::app::pump_io();
                note_flush();
                usleep(20000);
            }
        }
        const bool relay_stopped=request.mode!=Mode::Service||relay_worker.finish();
        if(draws(request.mode)){
            teardown.store(true,std::memory_order_release);
            for(unsigned wait=0;wait<100&&widget_removed.load(std::memory_order_acquire)==0;wait++){
                publish(State::Observing);note_flush();usleep(20000);}
            // CAS so a removal completing on the UI thread in this window is
            // never overwritten by the timeout verdict.
            int stalled=0;
            if(widget_removed.compare_exchange_strong(stalled,-1))
                note("WIDGET teardown timed out; UI thread stalled, cleanup left to ShellUI restart");
            note("WIDGET teardown result=%d",widget_removed.load());
            result=updates.load()>0&&widgets_created.load()==1&&widget_removed.load()==1
                ?State::Passed:State::Failed;
        } else if(request.mode==Mode::Input){
            result=pad_polls.load()>0?State::Passed:State::Failed;
        } else {
            result=updates.load()>0&&root_found.load()?State::Passed:State::Failed;
        }
        if(!relay_stopped)result=State::Failed;
    }while(false);
    drain_callbacks();
    capture.store(false,std::memory_order_release);
    // ~3 s covers the 2 s impose backoff after three failed attempts (CodeRabbit #58).
    bool game_released=false;
    for(unsigned attempt=0;attempt<16;attempt++){
        if(release_game("teardown",false,true)){game_released=true;break;}
        if(attempt+1<16)usleep(200000); // pace teardown attempts too; never leave the game without its controller
    }
    if(!game_released||focus_held.load(std::memory_order_acquire)||impose_held.load(std::memory_order_acquire)){
        note("TEARDOWN game release unresolved focus_held=%d impose_held=%d",
            int(focus_held.load(std::memory_order_acquire)),int(impose_held.load(std::memory_order_acquire)));
        if(result==State::Passed)result=State::Failed;
    }
    auto query=fn<ProtectionQuery>(QueryProtection);
    // Every installed hook gets its removal attempted; a failed one must not
    // short-circuit the rest.
    bool removed=true;
    if(share_hook_store.installed)removed&=remove_hook(share_hook_store,query);
    if(pad_hook_store.installed)removed&=remove_hook(pad_hook_store,query);
    if(update_hook_store.installed)removed&=remove_hook(update_hook_store,query);
    Hook* hooks[]={&share_hook_store,&pad_hook_store,&update_hook_store};
    for(auto* hook:hooks)if(!restore_hook_protection(*hook)){
        note("HOOK protection restore unresolved page=%p size=%zu prot=%x",
            hook->page,hook->page_size,hook->original_prot);removed=false;}
    cleanup_uninstalled_hooks();
    if(!removed)result=State::RemoveFailed;
    // A pending callback may still use Mono and installed trampolines. The module and
    // installed trampolines stay mapped; widget handles were freed after tree removal.
    fn<void(*)(void*)>(ThreadDetach)(thread);
    note_flush();
    note("RESULT state=%d updates=%llu pad_polls=%llu share=%u chords=%u doubles=%u game=%d root=%d widgets=%d removed=%d",
        int(result),(unsigned long long)updates.load(),(unsigned long long)pad_polls.load(),share_events.load(),chords.load(),
        double_presses.load(),game_found.load(),root_found.load(),widgets_created.load(),removed);
    publish(result);
    return result;
}
}
extern "C" __attribute__((visibility("default"))) void* elf_main(void* context){
    if(!context)return nullptr;
    const auto epoch=static_cast<const common_fps::ps5::PayloadStartupContext*>(context)->expected_epoch;
    char p[256];if(!path(p,sizeof p,worker_dir,"worker.lock"))return nullptr;
    int lock=open(p,O_CREAT|O_RDWR,0600);if(lock<0)return nullptr;
    if(flock(lock,LOCK_EX|LOCK_NB)){
        Request pending;if(read_file(worker_dir,"request.bin",pending)&&pending.mode==Mode::AudioProbe)
            note("AUDIOPROBE refused: worker.lock busy; turn visual overlay off");
        close(lock);return nullptr;}
    if(!read_file(worker_dir,"request.bin",request)||!valid(request,getpid(),OVERLAY_BUILD,epoch,now_ms())){
        close(lock);return nullptr;}
    note("START build=%016llx mode=%u",(unsigned long long)request.build,unsigned(request.mode));
    State result=run();
    publish(result);close(lock);return nullptr;
}
