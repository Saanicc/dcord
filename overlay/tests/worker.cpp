// SPDX-License-Identifier: AGPL-3.0-or-later
// Fake Mono runtime only. Exercises the production resolver, UI callback,
// widget lifecycle and pad/share hooks. No console calls.
#include <time.h>
char test_ipc_dir[256]="/tmp/overlay-worker-unset";
char test_log_dir[256]="/tmp/overlay-worker-unset";
#define OVERLAY_PARENT_DIR test_ipc_dir
#define OVERLAY_WORKER_DIR test_ipc_dir
#define OVERLAY_PARENT_LOGS test_log_dir
#define OVERLAY_WORKER_LOGS test_log_dir
static bool fake_time=false;
static unsigned long long test_ms=100000;
static int worker_clock_gettime(clockid_t clock,timespec* out){
    if(!fake_time)return clock_gettime(clock,out);
    out->tv_sec=test_ms/1000;out->tv_nsec=(test_ms%1000)*1000000;return 0;
}
#define clock_gettime worker_clock_gettime
#include "../src/core/worker.cpp"
#undef clock_gettime
#include <cassert>
#include <cstdlib>
#include <dirent.h>
#include <map>
#include <string>
#include <vector>
#include <algorithm>
static unsigned attaches,detaches,invokes,prior_calls,object_inits,setter_calls,getter_calls,ctor_calls;
static int scenario;
static int abi_case;
static void* ptr(unsigned n){return reinterpret_cast<void*>(std::uintptr_t(n));}
// class and method identities used by the fake registry
enum :unsigned {c_application=3,c_layer=4,c_scene=5,c_widget=30,c_panel=31,c_label=32,c_uifont=33,c_uicolor=34,
    c_gamepad=35,c_eventmgr=36,c_image=37,c_asset=38,c_root_scene_obj=31,c_scene_widget=32,c_runtime_root=70,
    m_update=6,m_find_scene=7,m_root_widget=8,m_append=40,m_find_widget=41,m_detach=42,
    m_font_ctor=43,m_color_ctor=44,m_getdata=45,m_onshare=46,m_root_scene=48,m_remove_scene=49,m_add_scene=50,
    m_asset_ctor=51,
    t_void=9,t_class=10,t_value=47};
struct MethodDef{unsigned id,cls;const char* name;int params;bool stat;int ret;};
static const MethodDef table[]={
    {m_update,c_application,"Update",0,false,1},{m_find_scene,c_layer,"FindContainerSceneByPath",1,true,0x12},
    {m_root_widget,c_scene,"get_RootWidget",0,false,0x12},{m_append,c_widget,"AppendChild",1,false,1},
    {m_find_widget,c_widget,"FindWidgetByName",1,false,0x12},{m_detach,c_widget,"RemoveFromParent",0,false,1},
    {m_font_ctor,c_uifont,".ctor",3,false,1},{m_color_ctor,c_uicolor,".ctor",4,false,1},
    {m_getdata,c_gamepad,"GetData",1,true,0x11},{m_onshare,c_eventmgr,"OnShareButton",1,true,1},
    {m_root_scene,c_application,"get_RootScene",0,false,0x12},
    {m_remove_scene,c_scene,"RemoveFromSuperScene",0,false,1},
    {m_add_scene,c_runtime_root,"AddScene",1,true,1}};
static const MethodDef* def_of(unsigned id){for(auto&d:table)if(d.id==id)return &d;return nullptr;}
// widget tree, handles, strings and property bookkeeping
static std::map<void*,std::vector<void*>> children;
static std::map<void*,std::string> object_name;
static std::map<void*,unsigned> object_class;
static std::map<void*,std::string> string_of;
static std::map<std::string,void*> string_ptr;
static std::map<std::uint32_t,void*> handles;
static std::uint32_t next_handle=0,next_object=0,prop_counter=0;
static std::map<void*,std::pair<void*,void*>> prop_accessors; // property -> (getter method, setter method)
static std::map<void*,char> accessor_kind;
static std::map<void*,std::string> accessor_name;
static std::string pending_prop;
static std::vector<std::pair<std::string,void*>> property_sets;
static std::map<std::pair<void*,std::string>,float> property_floats;
static std::uint32_t pad_buttons_next=0;
static std::uint32_t pad_down_next=0x22;
static unsigned char fake_appended=0;
static unsigned add_scene_calls=0;
static int pad_device_seen=-1;
static unsigned share_orig_calls=0,freed_handles=0;
static void* root(){return scenario==1?nullptr:ptr(1);}
static void* attach(void*){++attaches;return scenario==2?nullptr:ptr(2);}
static void detach(void*){++detaches;}
static void* assembly(void*,const char* name){
    if(std::strstr(name,"AppSystem"))return ptr(12);
    if(std::strstr(name,"Sce.PlayStation.Core"))return ptr(13);
    if(std::strstr(name,"CaptureMenu"))return ptr(14);
    return ptr(11);}
static void* image_of(void* a){return a;}
static void* klass(void*,const char*,const char* name){
    if(scenario==3)return nullptr;

    if(scenario==13&&!std::strcmp(name,"Widget"))return nullptr;
    struct Named{const char* n;unsigned c;};
    static const Named names[]={{"Application",c_application},{"LayerManager",c_layer},{"Scene",c_scene},
        {"Widget",c_widget},{"Panel",c_panel},{"Label",c_label},{"UIFont",c_uifont},{"UIColor",c_uicolor},
        {"GamePad",c_gamepad},{"EventManager",c_eventmgr}};
    for(auto&n:names)if(!std::strcmp(n.n,name))return ptr(n.c);
    return nullptr;}
static unsigned id_of(void* m){return static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(m));}
static void* find_method(void* c,const char* name,int count){
    if(scenario==14&&!std::strcmp(name,"AddScene"))return nullptr;
    if(scenario==23&&!std::strcmp(name,"GetData"))return nullptr;
    for(auto&d:table)if(d.cls==id_of(c)&&!std::strcmp(d.name,name)&&d.params==count)return ptr(d.id);
    return nullptr;}
static void* method_sig(void* m){return m;}
static int instance(void* m){if(abi_case==4&&id_of(m)==m_getdata)return 1;auto d=def_of(id_of(m));return d&&!d->stat;}
static unsigned parameters(void* m){if(abi_case==11&&id_of(m)==m_getdata)return 2;auto d=def_of(id_of(m));return d?unsigned(d->params):0;}
static void* return_type(void* m){
    if(abi_case==12&&id_of(m)==m_getdata)return ptr(t_class);
    auto d=def_of(id_of(m));if(!d)return nullptr;
    return d->ret==1?ptr(t_void):d->ret==0x11?ptr(t_value):ptr(t_class);}
static int type_kind(void* t){if(scenario==4)return 0;return t==ptr(t_void)?1:(t==ptr(t_value)||t==ptr(903))?0x11:0x12;}
static void record_set(void* self){
    ++setter_calls;
    if(!pending_prop.empty()){property_sets.push_back({pending_prop,self});pending_prop.clear();}}
// The worker calls compiled accessors with their true signatures
// (object,float)/(object,bool)/(object,string); this one stub receives them as
// (object,pointer,pointer). Tolerated on x86-64 SysV only: extra argument
// registers are ignored. Function-type sanitizer is off for this reason.
static void setter_stub(void* self,void* a,void*){
    record_set(self);
    if(property_sets.back().first=="Name"&&!object_name.count(self))
        object_name[self]=string_of.count(a)?string_of[a]:"?";}
static float fake_root_width=1920.f;
static float getter_stub(void*){++getter_calls;pending_prop.clear();return 0.f;}
// readable stand-in for compiled method memory (HOOKDIAG copies 16 bytes)
alignas(16) static std::uint8_t fake_code[16]={0x55,0x48,0x89,0xe5,0x53,0x50,0x51,0x52,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90};
static void* hook_code_page=nullptr;
static std::size_t hook_code_size=0;
static void* compile(void* m){
    if(scenario==5)return nullptr;
    if(accessor_kind.count(m))return accessor_kind[m]=='g'?reinterpret_cast<void*>(&getter_stub)
                                                          :reinterpret_cast<void*>(&setter_stub);
    if((scenario==23||scenario==24)&&id_of(m)==m_update&&hook_code_page)return hook_code_page;
    return fake_code;}
static void* text(void*,const char* s){
    auto& slot=string_ptr[s];if(!slot)slot=ptr(0x30000+string_ptr.size());
    string_of[slot]=s;return slot;}
static void prune_scene_tree(){
    fake_appended=0;
    std::vector<void*> stack{ptr(c_scene_widget)}; // scene detach/disappearance prunes its subtree
    while(!stack.empty()){void* node=stack.back();stack.pop_back();
        auto it=children.find(node);if(it==children.end())continue;
        for(void* c:it->second)stack.push_back(c);children.erase(it);}
}
static void* runtime(void* m,void* obj,void** args,void** exception){
    assert(prior_calls>0);++invokes;*exception=nullptr;
    unsigned id=id_of(m);
    if(id==m_find_scene){assert(!obj&&args&&string_of.count(args[0])&&string_of[args[0]]=="Game");
        if(scenario==6)return nullptr;if(scenario==7){*exception=ptr(99);return nullptr;}return ptr(21);}
    if(id==m_root_widget){assert(obj==ptr(21));if(scenario==8){*exception=ptr(99);return nullptr;}return ptr(22);}
    if(id==m_append){assert(obj&&args&&args[0]);
        if(scenario==12){*exception=ptr(99);return nullptr;} // attach fails: clean refusal path
        children[obj].push_back(args[0]);return nullptr;}
    if(id==m_find_widget){assert(obj&&args&&args[0]&&string_of.count(args[0]));
        const std::string& want=string_of[args[0]];
        std::vector<void*> queue; // read via find: operator[] would insert into the tree
        auto seeded=children.find(obj);
        if(seeded!=children.end())queue=seeded->second;
        for(std::size_t i=0;i<queue.size();i++){void* c=queue[i];
            auto n=object_name.find(c);
            if(n!=object_name.end()&&n->second==want)return c;
            auto below=children.find(c);
            if(below!=children.end())for(void* g:below->second)queue.push_back(g);}
        return nullptr;}
    if(id==m_detach){assert(obj);for(auto&pair:children){auto& v=pair.second;
            for(std::size_t i=0;i<v.size();)if(v[i]==obj)v.erase(v.begin()+i);else ++i;}
        object_name.erase(obj);return nullptr;}
    if(id==m_font_ctor||id==m_color_ctor||id==m_asset_ctor){++ctor_calls;assert(obj);return nullptr;}
    if(id==m_add_scene){assert(obj&&args&&args[0]);
        if(scenario==15){*exception=ptr(99);return nullptr;}
        ++add_scene_calls;fake_appended=1;return nullptr;}
    if(id==m_remove_scene){assert(obj);prune_scene_tree();return nullptr;}
    if(accessor_kind.count(m)&&accessor_kind[m]=='g'){
        ++getter_calls;const std::string which=accessor_name.count(m)?accessor_name[m]:"";pending_prop.clear();
        if(which=="Width")return &fake_root_width;
        if(which=="RootScene")return ptr(c_root_scene_obj);
        if(which=="RootWidget")return ptr(c_scene_widget);
        if(which=="IsAppended")return &fake_appended;
        return nullptr;}
    if(accessor_kind.count(m)&&accessor_kind[m]=='s'){
        const std::string which=accessor_name.count(m)?accessor_name[m]:"";
        if((which=="X"||which=="Y")&&args&&args[0])property_floats[{obj,which}]=*static_cast<float*>(args[0]);
        record_set(obj);return nullptr;}
    assert(!"unexpected runtime invoke");return nullptr;}
static std::uint32_t gc_new(void* obj,int pinned){
    assert(obj);(void)pinned;
    if(scenario==17&&object_class.count(obj)&&object_class[obj]==c_scene)return 0;
    if(scenario==19&&obj==ptr(c_root_scene_obj))return 0;
    if(scenario==22&&obj==ptr(c_scene_widget))return 0;
    if(scenario==25&&object_class.count(obj)&&(object_class[obj]==c_panel||object_class[obj]==c_label))return 0;
    handles[++next_handle]=obj;return next_handle;}
static void* gc_target(std::uint32_t h){
    assert(handles.count(h));
    if(scenario==18&&h==scene_handle)return nullptr;
    return handles[h];}
static void gc_free(std::uint32_t h){
    assert(handles.count(h));
    // A published handle must be cleared before Mono can reclaim its pin.
    assert(h!=app_handle&&h!=root_scene_handle&&h!=scene_handle&&h!=scene_root_handle);
    for(const auto& slot:widget_slots)assert(h!=slot.handle&&h!=slot.asset);
    // Pins detach-before-free once the scene is published; before that the
    // real runtime collects the whole unreachable subtree with the scene.
    if(add_scene_calls)for(auto&pair:children)for(void* c:pair.second)assert(c!=handles[h]);
    handles.erase(h);++freed_handles;}
static void* object_new(void*,void* klass){
    if(!klass)return nullptr;
    if(scenario==10&&id_of(klass)==c_label)return nullptr;
    if(scenario==16&&id_of(klass)==c_scene)return nullptr;
    void* o=ptr(0x50000+(++next_object));
    object_class[o]=id_of(klass);return o;}
static void object_init(void* obj){assert(obj);++object_inits;}
static void* class_property(void*,const char* name){
    if(scenario==11&&!std::strcmp(name,"Text"))return nullptr;
    if(scenario==20&&!std::strcmp(name,"ScreenRenderOverlay"))return nullptr;
    if(scenario==21&&!std::strcmp(name,"RootWidget"))return nullptr;
    pending_prop=name;
    void* prop=ptr(0x21000+(++prop_counter));
    void* get=ptr(0x20000+2*prop_counter),*set=ptr(0x20001+2*prop_counter);
    accessor_kind[get]='g';accessor_kind[set]='s';accessor_name[get]=name;accessor_name[set]=name;
    prop_accessors[prop]={get,set};
    return prop;}
static void* property_getter(void* prop){auto it=prop_accessors.find(prop);return it==prop_accessors.end()?nullptr:it->second.first;}
static void* property_setter(void* prop){auto it=prop_accessors.find(prop);return it==prop_accessors.end()?nullptr:it->second.second;}
static void* unbox(void* obj){assert(obj);return obj;}
// Reflection: boxed field offsets, exact managed type names and optional value sizes.
static void* iter_none(void*,void**){return nullptr;}
static const char* name_none(void*){return nullptr;}
static void* signature_param(void* m,void** iter){
    if(*iter)return nullptr;*iter=ptr(1);
    if(id_of(m)==m_getdata)return ptr(abi_case==3?902:901);
    if(accessor_name.count(m)&&(accessor_name[m]=="BackgroundColor"||accessor_name[m]=="TextColor"||accessor_name[m]=="FilterColor"))return ptr(903);
    return nullptr;
}
static const char* type_name_fake(void* type){
    switch(id_of(type)){
    case t_value:return abi_case==5?"Other.Value":"Sce.PlayStation.Core.Input.GamePadData";
    case 901:return "System.Int32";case 902:return "System.Single";case 903:return "Sce.PlayStation.PUI.UIColor";
    default:return nullptr;}
}
static void* class_type_fake(void* type){return type==ptr(t_value)?ptr(904):type==ptr(903)?ptr(c_uicolor):nullptr;}
static void* class_fields_fake(void* klass,void** iter){
    unsigned i=id_of(*iter);*iter=ptr(i+1);
    if(klass==ptr(c_uicolor)&&i<4)return ptr(910+i);
    if(klass==ptr(904)&&i<9)return ptr(920+i);
    return nullptr;
}
static const char* field_name_fake(void* field){
    static const char* rgba[]={"R","G","B","A"};
    static const char* pad[]={"skip","buttons","prev","down","up","lx","ly","rx","ry"};
    if(abi_case==13&&field==ptr(910))return "red";
    unsigned id=id_of(field);return id>=910&&id<914?rgba[id-910]:id>=920&&id<929?pad[id-920]:nullptr;
}
static void* field_type_fake(void* field){return ptr(id_of(field)<914||id_of(field)>=925?902:901);}
static unsigned offset_fake(void* field){
    unsigned id=id_of(field);return 16+(id>=920?id-920:id-910)*4+(abi_case==7&&id==910?4:0);
}
static int value_size_fake(void* klass,unsigned*){if(abi_case==8)return 0;if(abi_case==9)return -1;return klass==ptr(904)?(abi_case==1?40:36):abi_case==2?24:abi_case==10?12:abi_case==6?16:20;}
// The system menu's hold (hold_game/release_game): who has focus, and the impose flag.
static int focus_now=0x60000001,impose_now=0,big_app_result=0x60000001;
static int focus_rc=0,impose_rc=0;
static bool fail_impose_release=false,check_rollback_lock=false,cancel_hold=false,fail_focus_release=false,reopen_on_release=false;
static std::atomic<bool> stall_focus{false},focus_entered{false},resume_focus{false};
static unsigned focus_calls=0,impose_calls=0,big_app_calls=0,munmap_calls=0;
static int big_app_fake(){++big_app_calls;return big_app_result;}
static int impose_fake(int on){
    if(!on&&check_rollback_lock)assert(game_busy.test_and_set());
    ++impose_calls;if(!on&&fail_impose_release)return -1;if(impose_rc<0)return impose_rc;impose_now=on;return 0;}
static int focus_fake(int app){
    if(stall_focus.load()&&app==request.shell_app){
        focus_entered.store(true);
        while(!resume_focus.load())usleep(1000);
    }
    ++focus_calls;
    if(app!=request.shell_app&&check_rollback_lock)assert(game_busy.test_and_set());
    if(focus_rc<0||(app!=request.shell_app&&fail_focus_release))return -1;
    focus_now=app;
    if(app!=request.shell_app&&reopen_on_release){reopen_on_release=false;engine_set_capture(nullptr,true);}
    if(app==request.shell_app&&cancel_hold){enabled=false;teardown=true;}
    return 0;}
static int query_fake(void* at,void** lo,void** hi,int* prot){
    if(hook_code_page&&at==hook_code_page){*lo=hook_code_page;*hi=static_cast<char*>(hook_code_page)+hook_code_size;*prot=PROT_READ|PROT_EXEC;return 0;}
    return -1;}
static int mprotect_fake(void* at,std::size_t n,int prot){
    if(hook_code_page)return mprotect(at,n,prot);
    return 0;}
static void* mmap_fake(void* at,std::size_t n,int p,int f,int fd,long off){
    if(hook_code_page)return mmap(at,n,p,f,fd,off);
    return nullptr;}
static int munmap_fake(void* at,std::size_t n){
    ++munmap_calls;
    if(hook_code_page&&at)return munmap(at,n);
    return 0;}
static void* object_class_fake(void* o){return o==ptr(c_root_scene_obj)?ptr(c_runtime_root):o?ptr(60):nullptr;}
static const char* class_name_fake(void*){return "FakeException";}
static void* class_parent_fake(void* c){return c==ptr(70)?nullptr:nullptr;}
static void prior(void*){
    assert(hook_diag::counters[hook_diag::upd].in>hook_diag::counters[hook_diag::upd].out);
    assert(hook_diag::counters[hook_diag::upd].stage==2);++prior_calls;
}
static PadData fake_pad(int device){
    assert(hook_diag::counters[hook_diag::pad].in>hook_diag::counters[hook_diag::pad].out);
    assert(hook_diag::counters[hook_diag::pad].stage==2);pad_device_seen=device;
    PadData d;d.skip=true;d.buttons=pad_buttons_next;d.prev=0x11;d.down=pad_down_next;d.up=0x33;
    d.lx=0.25f;d.ly=0.75f;d.rx=-0.5f;d.ry=0.5f;return d;}
static void fake_share(void*){
    assert(hook_diag::counters[hook_diag::share].in>hook_diag::counters[hook_diag::share].out);
    assert(hook_diag::counters[hook_diag::share].stage==2);++share_orig_calls;
}
static void bind(){
    std::uint64_t values[]={reinterpret_cast<std::uintptr_t>(&root),reinterpret_cast<std::uintptr_t>(&attach),
        reinterpret_cast<std::uintptr_t>(&detach),reinterpret_cast<std::uintptr_t>(&assembly),
        reinterpret_cast<std::uintptr_t>(&image_of),reinterpret_cast<std::uintptr_t>(&klass),
        reinterpret_cast<std::uintptr_t>(&find_method),reinterpret_cast<std::uintptr_t>(&method_sig),
        reinterpret_cast<std::uintptr_t>(&instance),reinterpret_cast<std::uintptr_t>(&parameters),
        reinterpret_cast<std::uintptr_t>(&return_type),reinterpret_cast<std::uintptr_t>(&type_kind),
        reinterpret_cast<std::uintptr_t>(&compile),reinterpret_cast<std::uintptr_t>(&text),
        reinterpret_cast<std::uintptr_t>(&runtime),reinterpret_cast<std::uintptr_t>(&gc_new),
        reinterpret_cast<std::uintptr_t>(&gc_target),reinterpret_cast<std::uintptr_t>(&gc_free),
        reinterpret_cast<std::uintptr_t>(&query_fake),reinterpret_cast<std::uintptr_t>(&object_new),
        reinterpret_cast<std::uintptr_t>(&object_init),reinterpret_cast<std::uintptr_t>(&class_property),
        reinterpret_cast<std::uintptr_t>(&property_getter),reinterpret_cast<std::uintptr_t>(&property_setter),
        reinterpret_cast<std::uintptr_t>(&unbox),reinterpret_cast<std::uintptr_t>(&mprotect_fake),reinterpret_cast<std::uintptr_t>(&mmap_fake),
        reinterpret_cast<std::uintptr_t>(&munmap_fake),reinterpret_cast<std::uintptr_t>(&object_class_fake),
        reinterpret_cast<std::uintptr_t>(&class_name_fake),reinterpret_cast<std::uintptr_t>(&class_parent_fake),
        reinterpret_cast<std::uintptr_t>(&signature_param),reinterpret_cast<std::uintptr_t>(&type_name_fake),
        reinterpret_cast<std::uintptr_t>(&class_type_fake),reinterpret_cast<std::uintptr_t>(&class_fields_fake),
        reinterpret_cast<std::uintptr_t>(&field_name_fake),reinterpret_cast<std::uintptr_t>(&field_type_fake),
        reinterpret_cast<std::uintptr_t>(&offset_fake),reinterpret_cast<std::uintptr_t>(&iter_none),
        reinterpret_cast<std::uintptr_t>(&name_none),
        reinterpret_cast<std::uintptr_t>(&iter_none),reinterpret_cast<std::uintptr_t>(&name_none),
        reinterpret_cast<std::uintptr_t>(&value_size_fake),
        reinterpret_cast<std::uintptr_t>(&big_app_fake),reinterpret_cast<std::uintptr_t>(&impose_fake),
        reinterpret_cast<std::uintptr_t>(&focus_fake),
        0,0,0,0,0,0,0,0,
        0,0,0,0,0,0,0,0,0,0,0}; // Audio and relay functions remain optional.
    static_assert(sizeof values==sizeof request.functions);std::memcpy(request.functions,values,sizeof values);
    request.mode=Mode::Resolve;request.deadline_ms=now_ms()+18000;
}
static void reset_runtime(){
    for(int i=0;i<8;i++){held_by_pad[i]=0;held_at[i]=0;}
    attaches=detaches=invokes=prior_calls=object_inits=setter_calls=getter_calls=ctor_calls=0;
    children.clear();object_name.clear();object_class.clear();handles.clear();freed_handles=0;
    prop_accessors.clear();accessor_kind.clear();accessor_name.clear();pending_prop.clear();property_sets.clear();property_floats.clear();
    pad_buttons_next=0;pad_down_next=0x22;share_orig_calls=0;fake_appended=0;add_scene_calls=0;
    request=Request{};update_hook_store=Hook{};pad_hook_store=Hook{};share_hook_store=Hook{};
    domain=nullptr;find_scene=nullptr;root_getter=nullptr;resolved_update_entry=nullptr;
    class_image=nullptr;class_asset=nullptr;method_asset_ctor=nullptr;
    original.store(nullptr);pad_original.store(nullptr);share_original.store(nullptr);
    enabled.store(false);input_enabled.store(false);teardown.store(false);
    for(auto& c:hook_diag::counters){c.in=0;c.out=0;c.stage=0;}
    hook_diag::last_upd_ms=0;
    updates.store(0);pad_polls.store(0);scene_attempts.store(0);create_attempts.store(0);text_updates.store(0);
    share_events.store(0);chords.store(0);double_presses.store(0);last_buttons.store(0);last_share_at.store(0);
    game_found.store(0);root_found.store(0);widgets_created.store(0);widget_removed.store(0);
    open_config.store(pack_open_config(0,bit_options));recording_buttons.store(false);
    for(auto& gen:pad_open_gen)gen.store(0);
    for(auto& rel:gesture_release)rel.store(false);
    for(auto& s:options_since)s.store(0);
    for(auto& f:options_fired)f.store(false);
    options_hold_ms.store(600);
    gesture_requested.store(false);oui::app::reset();last_text[0]=0;
    capture.store(false);pending_down.store(0);pad_logged.store(0);
    game_busy.clear();release_attempts=0;next_release_ms=next_hold_ms=0;
    fake_time=false;test_ms=100000;
    holding.store(false);focus_held.store(false);impose_held.store(false);game_app.store(-1);
    update_active.store(0);pad_active.store(0);
    check_rollback_lock=false;cancel_hold=false;fail_focus_release=false;
    reopen_on_release=false;fail_impose_release=false;stall_focus=false;focus_entered=false;resume_focus=false;
    big_app_result=0x60000001;focus_rc=0;impose_rc=0;focus_calls=0;impose_calls=0;big_app_calls=0;munmap_calls=0;
    for(auto& slot:log_slots)slot.state.store(0);
    log_dropped.store(0);log_io_busy.clear();
    clear_deferred_down();for(auto& consumed:consumed_buttons)consumed.store(0);
    for(auto&slot:widget_slots)slot=WidgetSlot{};
    app_handle=0;root_scene_handle=0;scene_handle=0;
    scene_root_handle=0;removal_requested=false;cleanup_retry_used=false;
}
static bool attached(void* obj){for(auto&pair:children)for(void* c:pair.second)if(c==obj)return true;return false;}
static bool tree_detached(){for(auto&pair:children)if(!pair.second.empty())return false;return true;}
static bool set_recorded(const char* name,void* obj){
    for(auto&s:property_sets)if(s.first==name&&s.second==obj)return true;return false;}
// Direct update_hook tests bypass run(), so bind what resolve_update_methods would.
static void bind_widget_runtime(){
    find_scene=ptr(m_find_scene);root_getter=ptr(m_root_widget);
    class_application=ptr(c_application);class_scene=ptr(c_scene);
    class_widget=ptr(c_widget);class_panel=ptr(c_panel);class_label=ptr(c_label);
    class_font=ptr(c_uifont);
    method_append=ptr(m_append);method_find=ptr(m_find_widget);method_font_ctor=ptr(m_font_ctor);}
static unsigned relay_open_out,relay_open_in,relay_close_out,relay_close_in;
static int relay_input_result=22;
static int relay_init(){return 0;}
static int relay_out_open(int user,int type,int index,unsigned grain,unsigned rate,unsigned format){
    assert(user==0xff&&type==0&&index==0&&grain==256&&rate==48000&&format==1);++relay_open_out;return 11;} // MAIN only: no verified jack detector
static int relay_in_open(int user,int type,int index,unsigned grain,unsigned rate,unsigned format){
    assert(user==7&&type==0&&index==0&&grain==256&&rate==48000&&format==1);++relay_open_in;return relay_input_result;}
static int relay_out_close(int handle){assert(handle==11);++relay_close_out;return 0;}
static int relay_in_close(int handle){assert(handle==22);++relay_close_in;return 0;}
static int relay_user(int* user){*user=7;return 0;}
static ssize_t relay_send(int,const void*,size_t n,int){return ssize_t(n);}
static void relay_lifecycle(){
    bind();
    auto set=[](Function index,auto value){request.functions[index]=reinterpret_cast<std::uintptr_t>(value);};
    set(AudioOutInit,relay_init);set(AudioOutOpen,relay_out_open);set(AudioInOpen,relay_in_open);
    set(AudioOutClose,relay_out_close);set(AudioInClose,relay_in_close);set(UserGetForegroundUser,relay_user);set(RelaySend,relay_send);
    const std::uint8_t generation[12] = {1,0,0,0,7,0,0,0,1,0,0,0};
    RelayWorker relay;relay.fd=123; // fake send only; no OS socket is touched
    assert(relay.update_audio()&&!relay_open_out&&!relay_open_in); // standby closes both
    assert(RelayWorker::frame(&relay,'C',3,generation,12));assert(relay.update_audio());
    assert(relay_open_out==1&&relay_open_in==1&&relay.status()==3);
    assert(relay.update_audio()&&relay_open_out==1&&relay_open_in==1); // no repeated opens
    assert(RelayWorker::frame(&relay,'C',0,generation,12));assert(relay.update_audio());
    assert(relay_close_out==1&&relay_close_in==1&&relay.status()==0);
    relay_input_result=-1;
    assert(RelayWorker::frame(&relay,'C',2,generation,12));assert(relay.update_audio());
    assert(relay.status()==4&&relay_open_in==2);
    assert(relay.update_audio()&&relay_open_in==2); // unavailable latches per connection
    assert(!RelayWorker::frame(&relay,'C',0,nullptr,1));
    const std::uint8_t odd[3]{};assert(!RelayWorker::frame(&relay,'P',0,odd,3));
    RelayWorker missing;missing.start();assert(!missing.started); // optional absence doesn't fail overlay
    bind();
}
static void remove_flat_dir(const char* dir_path){
    DIR* d=opendir(dir_path);
    if(!d)return;
    for(unsigned i=0;i<256;i++){
        const dirent* e=readdir(d);if(!e)break;
        if(e->d_name[0]=='.')continue;
        char p[512];
        if(std::snprintf(p,sizeof p,"%s/%s",dir_path,e->d_name)<int(sizeof p))(void)unlink(p);
    }
    closedir(d);
    (void)rmdir(dir_path);
}
static int probe_out_output(int,const void*){return 0;}
int main(){
    // R9-30: isolate all worker IPC and log paths in a temporary test directory.
    char test_root[]="/tmp/overlay-worker-test-XXXXXX";
    assert(mkdtemp(test_root));
    assert(std::snprintf(test_ipc_dir,sizeof test_ipc_dir,"%s/overlay",test_root)<int(sizeof test_ipc_dir));
    assert(std::snprintf(test_log_dir,sizeof test_log_dir,"%s/logs",test_root)<int(sizeof test_log_dir));
    assert(mkdir(test_ipc_dir,0700)==0&&mkdir(test_log_dir,0700)==0);
    struct TempGuard{
        const char* root;
        ~TempGuard(){remove_flat_dir(test_ipc_dir);remove_flat_dir(test_log_dir);(void)rmdir(root);}
    } temp_guard{test_root};
    // Only definite size/signature mismatches refuse before hook preparation.
    scenario=0;reset_runtime();bind();
    for(abi_case=0;abi_case<=13;abi_case++){
        assert(validate_paddata_abi(ptr(m_getdata))==(abi_case!=1&&abi_case!=4&&abi_case!=11&&abi_case!=12));
        assert(!pad_hook_store.target&&!pad_hook_store.was_installed);
        class_panel=ptr(c_panel);
        assert(validate_uicolor_abi()==(abi_case!=2&&abi_case!=10));
    }
    for(int mismatch:{1,2,4,10,11,12}){
        abi_case=mismatch;reset_runtime();bind();request.mode=Mode::Widget;
        assert(run()==State::Refused);
        assert(!update_hook_store.was_installed&&!pad_hook_store.was_installed);
    }
    abi_case=0;
    request.functions[ClassValueSize]=0;
    assert(validate_paddata_abi(ptr(m_getdata))&&validate_uicolor_abi());
    request.mode=Mode::Widget;
    assert(resolve_update_methods()); // Missing optional size API preserves the old path.
    for(int warning:{3,5,7,8,9,13}){
        abi_case=warning;reset_runtime();bind();request.mode=Mode::Widget;
        assert(resolve_update_methods());
    }
    char abi_log_path[256];assert(path(abi_log_path,sizeof abi_log_path,test_log_dir,"overlay-worker.log"));
    FILE* abi_log=std::fopen(abi_log_path,"r");assert(abi_log);
    char abi_line[1024];bool pad_warning=false,color_warning=false,pad_unknown=false,color_unknown=false;
    while(std::fgets(abi_line,sizeof abi_line,abi_log)){
        pad_warning|=std::strstr(abi_line,"ABI warning: GamePad.GetData")!=nullptr;
        color_warning|=std::strstr(abi_line,"ABI warning: UIColor")!=nullptr;
        pad_unknown|=std::strstr(abi_line,"ABI GamePadData unverified")!=nullptr;
        color_unknown|=std::strstr(abi_line,"ABI UIColor unverified")!=nullptr;
    }
    std::fclose(abi_log);assert(pad_warning&&color_warning&&pad_unknown&&color_unknown);
    abi_case=0;reset_runtime();bind();
    relay_lifecycle();
    // Resolver refusal paths (mode Resolve).
    for(scenario=0;scenario<=5;++scenario){reset_runtime();bind();
        State result=run();assert(result==(scenario==0?State::Resolved:State::Refused));assert(!invokes);
        assert(attaches==(scenario==1?0u:1u));assert(detaches==((scenario==1||scenario==2)?0u:1u));}
    // Update callback pass-through, bounded scene probes, GC roots, managed exceptions.
    for(scenario=0;scenario<=8;scenario=scenario==0?6:scenario+1){
        reset_runtime();bind();domain=ptr(1);find_scene=ptr(m_find_scene);root_getter=ptr(m_root_widget);
        original=&prior;enabled=true;
        for(unsigned i=0;i<130;i++)update_hook(nullptr);
        enabled=false;update_hook(nullptr);assert(prior_calls==131&&updates.load()==130);
        assert(hook_diag::counters[hook_diag::upd].in==131&&hook_diag::counters[hook_diag::upd].out==131);
        assert(hook_diag::counters[hook_diag::upd].stage==0);
        assert(handles.empty());
        if(!scenario){assert(scene_attempts==1&&game_found&&root_found&&invokes==2);}
        else{assert(scene_attempts==3&&!root_found);assert(game_found==(scenario==8?1:0));}
    }
    // Widget lifecycle: creation at frame 30, attach tree, teardown removal, handle release.
    {scenario=0;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88)); // instance IS the Application
        assert(prior_calls==200&&updates.load()==200);
        assert(create_attempts==1&&widgets_created==1&&widget_removed==0);
        assert(object_inits==3&&ctor_calls==1&&add_scene_calls==1); // scene+panel+label; the label's UIFont
        assert(set_recorded("ScreenRenderOverlay",nullptr)||!property_sets.empty());
        bool seen_overlay=false;for(auto&e:property_sets)if(e.first=="ScreenRenderOverlay")seen_overlay=true;
        assert(seen_overlay);
        void* panel=nullptr,*label=nullptr;
        for(auto&pair:object_class)if(pair.second==c_panel)panel=pair.first;else if(pair.second==c_label)label=pair.first;
        assert(panel&&label);
        assert(attached(panel)&&attached(label)&&set_recorded("Text",label)&&set_recorded("Visible",panel));
        // R9-14: demo label inside panel uses parent-relative offsets, not scene coordinates.
        const std::pair<void*,std::string> lx{label,"X"},ly{label,"Y"};
        assert(property_floats[lx]==oui::app::kInset&&property_floats[ly]==9.0f);
        assert(handles.size()==6&&last_text[0]==0&&text_updates.load()==0);
        teardown.store(true);update_hook(ptr(88)); // queues RemoveFromSuperScene: still pending
        assert(widget_removed==0&&!handles.empty()&&fake_appended==0);
        update_hook(ptr(88)); // next callback confirms not appended, frees handles
        assert(widget_removed==1&&handles.empty()&&!attached(panel)&&!attached(label));
        assert(prior_calls==202&&create_attempts==1);
        assert(hook_diag::counters[hook_diag::add_panel].in>0&&hook_diag::counters[hook_diag::add_label].in>0);
        for(auto& c:hook_diag::counters)assert(c.in==c.out&&c.stage==0);}
    // Widget refusal: Label class missing, three bounded attempts, nothing attached,
    // globals unpublished before free, and teardown releases the remaining app pin.
    {scenario=10;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==3&&widgets_created==-1&&handles.size()==1); // app pin only
        assert(!scene_handle&&!root_scene_handle&&!scene_root_handle);
        teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==1&&handles.empty()&&!app_handle);}
    // Widget refusal: Text property unavailable, no attach, no handles after teardown.
    {scenario=11;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==3&&widgets_created==-1&&handles.size()==1);
        assert(!scene_handle&&!root_scene_handle&&!scene_root_handle);
        teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==1&&handles.empty()&&!app_handle);}
    // Widget attach failure: three clean refusals, nothing attached, no handles after teardown.
    {scenario=12;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==3&&widgets_created==-1&&tree_detached()&&handles.size()==1);
        assert(!scene_handle&&!root_scene_handle&&!scene_root_handle);
        teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==1&&handles.empty()&&!app_handle);}
    // R9-1: AddScene missing (14) and AddScene exception (15) must unpublish and free all
    // scene/widget pins so teardown never uses or double-frees stale handles.
    for(int fail_scenario:{14,15}){
        scenario=fail_scenario;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==3&&widgets_created==-1&&handles.size()==1);
        assert(!scene_handle&&!root_scene_handle&&!scene_root_handle);
        teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==1&&handles.empty()&&!app_handle);}
    // R9-1: Fail each pre-publication step: scene allocation (16), scene pin (17),
    // root scene pin (19), scene flags (20), RootWidget (21), root widget pin (22).
    for(int fail_scenario:{16,17,19,20,21,22}){
        scenario=fail_scenario;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==3&&widgets_created==0&&handles.size()==1);
        assert(!scene_handle&&!root_scene_handle&&!scene_root_handle);
        teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==1&&handles.empty()&&!app_handle);}
    // R9-1: when the published scene vanishes (subtree gone, GcTarget(scene_handle) null),
    // remove_widgets frees all remaining pins, returns -1, and subsequent ticks do not retry.
    {scenario=0;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;
        for(unsigned i=0;i<40;i++)update_hook(ptr(88));
        assert(widgets_created==1&&scene_handle!=0&&handles.size()==6);
        // observe_scene() already allocated and freed a temporary probe pin.
        const unsigned freed_before=freed_handles;
        const unsigned live_before=static_cast<unsigned>(handles.size());
        prune_scene_tree();scenario=18;teardown.store(true);update_hook(ptr(88));
        assert(widget_removed==-1&&!scene_handle&&!root_scene_handle&&!scene_root_handle&&!app_handle);
        assert(handles.empty()&&freed_handles==freed_before+live_before&&!cleanup_retry_used);
        update_hook(ptr(88));
        assert(widget_removed==-1&&handles.empty()&&freed_handles==freed_before+live_before&&!cleanup_retry_used);}
    // Stop before create: no widget is ever built, removal still completes.
    {scenario=0;reset_runtime();bind();request.mode=Mode::Widget;domain=ptr(1);
        bind_widget_runtime();original=&prior;enabled=true;teardown=true;
        for(unsigned i=0;i<200;i++)update_hook(ptr(88));
        assert(create_attempts==0&&widgets_created==0&&widget_removed==1&&handles.empty()&&children.empty());}
    // Widget refusal end to end: missing Widget class refuses before any
    // method lookup on a null class, attach never happens, thread detaches.
    {scenario=13;reset_runtime();bind();request.mode=Mode::Widget;
        State result=run();assert(result==State::Refused);assert(attaches==1&&detaches==1);
        assert(children.empty()&&handles.empty());}
    // Pad hook: pass-through, chord edges, share double press.
    {scenario=0;reset_runtime();bind();request.mode=Mode::Input;
        enabled=true;input_enabled.store(true);pad_original.store(&fake_pad);share_original.store(&fake_share);
        pad_buttons_next=bit_l3|128u;PadData out=pad_hook(3); // Cross, device 3
        assert(pad_device_seen==3&&out.skip&&out.buttons==(bit_l3|128u)&&out.prev==0x11&&out.down==0x22&&
               out.up==0x33&&out.lx==0.25f&&out.ly==0.75f&&out.rx==-0.5f&&out.ry==0.5f);
        assert(pad_polls==1&&chords==0);
        // Default mode: L3+R3 never fires, even after the hold duration.
        engine_set_open(nullptr,0,bit_l3|bit_r3);
        poll_open_gesture(bit_l3|bit_r3,1000);poll_open_gesture(bit_l3|bit_r3,3000);
        assert(chords==0&&!gesture_requested.load());
        poll_open_gesture(0,3001);
        // Hold Options: exact threshold, one gesture per hold, release rearms.
        poll_open_gesture(bit_options,4000);poll_open_gesture(bit_options,4599);
        assert(chords==0);poll_open_gesture(bit_options,4600);assert(chords==1&&gesture_requested.load());
        poll_open_gesture(bit_options,5000);assert(chords==1);
        poll_open_gesture(0,5001);gesture_requested=false;
        // Custom mode: all bits held together, extras allowed; partial release resets.
        engine_set_open(nullptr,1,0x480);poll_open_gesture(0,5002);
        poll_open_gesture(0x400,6000);poll_open_gesture(0x400,7000);assert(chords==1);
        poll_open_gesture(0x480,8000);poll_open_gesture(0x80,8500);
        poll_open_gesture(0x480,9000);poll_open_gesture(0x480,9599);assert(chords==1);
        poll_open_gesture(0x4c0,9600);assert(chords==2);
        poll_open_gesture(0x480,11000);assert(chords==2);
        // L3+R3 remains available when explicitly configured, with the same hold.
        engine_set_open(nullptr,1,bit_l3|bit_r3);poll_open_gesture(0,11001);
        poll_open_gesture(bit_l3|bit_r3,12000);poll_open_gesture(bit_l3|bit_r3,12600);assert(chords==3);
        // Empty and one-bit masks fall back to Options, including a configured L3.
        for(unsigned mask:{0u,bit_l3}){
            engine_set_open(nullptr,1,mask);poll_open_gesture(0,13000);
            const auto before=chords.load();
            poll_open_gesture(bit_l3,14000);poll_open_gesture(bit_l3,15000);assert(chords==before);
            poll_open_gesture(bit_options,16000);poll_open_gesture(bit_options,16600);assert(chords==before+1);
        }
        // Recorder suppresses gestures; finishing requires release before a new hold.
        engine_set_recording(nullptr,true);poll_open_gesture(bit_options,17000);poll_open_gesture(bit_options,20000);
        const auto before=chords.load();assert(!gesture_requested.load());
        engine_set_recording(nullptr,false);poll_open_gesture(bit_options,22000);assert(chords==before);
        poll_open_gesture(0,22001);poll_open_gesture(bit_options,23000);poll_open_gesture(bit_options,23600);
        assert(chords==before+1);poll_open_gesture(0,23601);gesture_requested=false;
        note_share(1000);note_share(1150);assert(double_presses==1);
        note_share(3000);assert(double_presses==1);note_share(3100);assert(double_presses==2);
        assert(share_events==4);
        share_hook(ptr(77));assert(share_orig_calls==1&&share_events==5);
        // Capture: newly pressed buttons (down) collect for the app, the stick is kept;
        // nothing collects while the app's panel is closed.
        pad_buttons_next=0;pad_hook(0);assert(pending_down.load()==0);
        oui::Builder b=ui_builder();b.set_capture(true);
        pad_hook(0);assert(pending_down.load()==0x22&&pad_logged.load()==1);
        float y=0;std::uint32_t by=stick_y.load();std::memcpy(&y,&by,4);assert(y==0.75f);
        b.set_capture(false);pending_down.store(0);pad_hook(0);assert(pending_down.load()==0);
        // Capture holds the game like the system menu: impose on, focus to the system (-1);
        // closing gives both back.
        assert(focus_now==0x60000001&&impose_now==0);
        request.shell_app=0x60000002;
        b.set_capture(true);assert(holding.load()&&focus_now==0x60000002&&impose_now==1);
        {PadData quiet=pad_hook(0);assert(pending_down.load()==0x22&&quiet.buttons==0&&quiet.down==0&&quiet.ly==0);}
        b.set_capture(false);assert(!holding.load()&&focus_now==0x60000001&&impose_now==0);
        assert(pad_hook(0).down==0x22); // released: ShellUI sees the pad again
        // Teardown never leaves it held.
        b.set_capture(true);release_game("test");assert(focus_now==0x60000001&&impose_now==0);
        input_enabled.store(false);std::uint64_t polls_before=pad_polls.load();pad_hook(0);assert(pad_polls==polls_before);
        assert(hook_diag::counters[hook_diag::share].in==1);
        for(auto& c:hook_diag::counters)assert(c.in==c.out&&c.stage==0);}
    // Custom closing chord: fake pad presses cannot reach on_pad before the
    // hold completes; an abandoned chord delivers each member exactly once.
    {scenario=0;reset_runtime();fake_time=true;bind();request.mode=Mode::Input;
        enabled=true;input_enabled=true;pad_original=&fake_pad;
        oui::Builder b=ui_builder();b.set_capture(true);
        engine_set_open(nullptr,1,0x80|bit_l3);
        pad_down_next=0;pad_buttons_next=0;pad_hook(0); // configuration release gate
        pad_buttons_next=0x80;pad_down_next=0x80;pad_hook(0);
        assert(pending_down.load()==0&&deferred_down[0].load()==0x80);
        // An idle second controller cannot release controller 0's reserved Cross.
        pad_buttons_next=0;pad_down_next=0;pad_hook(1);
        assert(pending_down.load()==0&&deferred_down[0].load()==0x80&&deferred_down[1].load()==0);
        assert(engine_held_buttons(nullptr)==0x80); // the recorder still sees controller 0's Cross
        pad_buttons_next=0x80;pad_hook(0);
        assert(pending_down.load()==0&&deferred_down[0].load()==0x80);
        pad_buttons_next|=bit_l3;pad_down_next=bit_l3;pad_hook(0);
        assert(pending_down.load()==0);
        options_since[0]=now_ms()-options_hold_ms.load();pad_down_next=0;pad_hook(0);
        assert(gesture_requested.load()&&pending_down.load()==0&&deferred_down[0].load()==0);
        assert(consumed_buttons[0].load()==(0x80|bit_l3));
        pad_buttons_next=0;pad_hook(1);
        assert(pending_down.load()==0&&consumed_buttons[0].load()==(0x80|bit_l3));
        pad_buttons_next=bit_l3;pad_hook(0); // release before the UI processes closure
        assert(pending_down.load()==0&&deferred_down[0].load()==0);
        b.set_capture(false); // UI consumes the close gesture before on_pad
        pad_buttons_next=0;pad_hook(0);assert(pending_down.load()==0);
        gesture_requested=false;b.set_capture(true);
        // Cross alone: buffered while down, delivered once on release.
        pad_buttons_next=0x80;pad_down_next=0x80;pad_hook(0);
        assert(pending_down.load()==0&&deferred_down[0].load()==0x80);
        pad_buttons_next=0;pad_down_next=0;pad_hook(1);
        assert(pending_down.load()==0&&deferred_down[0].load()==0x80);
        pad_buttons_next=0x80;
        pad_down_next=0;pad_hook(0);assert(pending_down.load()==0);
        pad_buttons_next=0;pad_hook(0);assert(pending_down.exchange(0)==0x80);
        assert(deferred_down[0].load()==0);
        pad_hook(0);assert(pending_down.load()==0);
        // Full chord released early: same single delivery.
        pad_buttons_next=0x80|bit_l3;pad_down_next=pad_buttons_next;pad_hook(0);
        assert(pending_down.load()==0&&!gesture_requested.load());
        pad_buttons_next=0;pad_down_next=0;pad_hook(0);
        assert(pending_down.exchange(0)==0x80);pad_hook(0);assert(pending_down.load()==0);
        // Releasing one member abandons the full chord and delivers that press.
        pad_buttons_next=0x80|bit_l3;pad_down_next=pad_buttons_next;pad_hook(0);
        pad_buttons_next=bit_l3;pad_down_next=0;pad_hook(0);
        assert(pending_down.exchange(0)==0x80&&!gesture_requested.load());
        pad_buttons_next=0;pad_hook(0);assert(pending_down.load()==0);
        // Nonmembers stay immediate, even during chord recognition.
        pad_buttons_next=0x80|0x20;pad_down_next=pad_buttons_next;pad_hook(0);
        assert(pending_down.exchange(0)==0x20);
        b.set_capture(false);pad_buttons_next=0;pad_down_next=0;pad_hook(0);
        engine_set_open(nullptr,0,0x80|bit_l3);pad_hook(0);b.set_capture(true);
        pad_buttons_next=0x80;pad_down_next=0x80;pad_hook(0);
        assert(pending_down.exchange(0)==0x80); // Options mode unchanged
        // Idle watchdog forces closure and returns focus, even if already hidden.
        request.mode=Mode::Widget; // Input mode returns before the UI/watchdog path.
        enabled=true;widgets_created=1;root_found=1;
        // A pad timestamp newer than update's clock read is fresh input, not an unsigned wrap.
        b.set_capture(true);oui::app::shown=true;
        assert(capture.load()&&holding.load());
        last_input_ms=test_ms+60000;update_hook(nullptr);
        assert(capture.load()&&holding.load()&&oui::app::shown);
        for(bool shown:{true,false})for(bool recording:{false,true}){
            b.set_capture(true);oui::app::shown=shown;
            b.set_recording(recording); // forced close must cancel even an active recorder
            gesture_requested=true;pending_down=0x80; // stale chord must never reopen
            test_ms+=hold_idle_ms+1;update_hook(nullptr);
            assert(!capture.load()&&!holding.load()&&!oui::app::shown);
            assert(!recording_buttons.load()&&!gesture_requested.load()&&pending_down.load()==0);
            assert(focus_now==0x60000001&&impose_now==0);
            test_ms+=16;update_hook(nullptr); // hidden stays hidden on the next update too
            assert(!capture.load()&&!holding.load()&&!oui::app::shown);
        }
        // Repeatable combo members also stay reserved until release.
        enabled=true;engine_set_open(nullptr,1,0x80|0x10);b.set_capture(true);
        pad_buttons_next=0;pad_down_next=0;pad_hook(0);
        pad_buttons_next=0x90;pad_down_next=0x90;pad_hook(0);
        assert(pending_down.load()==0);
        pad_buttons_next=0;pad_down_next=0;pad_hook(0);
        assert(pending_down.exchange(0)==0x90);pad_hook(0);assert(pending_down.load()==0);
        b.set_capture(false);
    }
    // Input mode run(): hooks cannot prepare against the fake query, refusal stays clean.
    {scenario=0;reset_runtime();bind();request.mode=Mode::Input;
        State result=run();assert(result==State::Refused);assert(attaches==1&&detaches==1);}
    // R9-24 & R19-11: missing or invalid RunningBigApp must not transfer focus/impose or set holding;
    // advance fake clock past next_hold_ms on each case so every identifier invokes RunningBigApp.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;request.shell_app=0x60000002;
        focus_now=0x60000001;impose_now=0;
        unsigned expected_calls=0;
        for(int bad_app:{0,-1,-2137784316}){
            test_ms=next_hold_ms;
            big_app_result=bad_app;
            hold_game();
            assert(big_app_calls==++expected_calls);
            assert(!holding.load()&&game_app.load()==-1&&focus_now==0x60000001&&impose_now==0);
            assert(focus_calls==0&&impose_calls==0);
        }
        test_ms=next_hold_ms;
        request.functions[RunningBigApp]=0;big_app_result=0x60000001;
        hold_game();
        assert(big_app_calls==expected_calls);
        assert(!holding.load()&&game_app.load()==-1&&focus_now==0x60000001&&impose_now==0);
        assert(focus_calls==0&&impose_calls==0);
    }
    // R9-6: release_game keeps holding until both focus and impose succeed, retrying only failed steps.
    {scenario=0;reset_runtime();bind();enabled=true;request.shell_app=0x60000002;
        focus_now=0x60000001;impose_now=0;
        hold_game();
        assert(holding.load()&&focus_now==0x60000002&&impose_now==1);
        focus_rc=-1;impose_rc=0;focus_calls=0;impose_calls=0;
        assert(!release_game("closed"));
        assert(holding.load()&&game_app.load()==0x60000001&&impose_now==0&&focus_now==0x60000002);
        assert(focus_calls==1&&impose_calls==1);
        // Retry restores focus without re-calling impose.
        focus_rc=0;fake_time=true;test_ms=next_release_ms;
        assert(release_game("retry",true));
        assert(!holding.load()&&game_app.load()==-1&&focus_now==0x60000001&&impose_now==0);
        assert(focus_calls==2&&impose_calls==1);
        // R9-6: drain_callbacks waits for an in-flight update_hook before returning.
        struct DrainCtx{
            std::atomic<bool> entered{false},allow_exit{false},drained{false};
        };
        static DrainCtx* drain_ctx=nullptr;
        DrainCtx ctx;drain_ctx=&ctx;
        enabled.store(true);
        original.store([](Object*){});
        // Park a thread inside update_hook by blocking inside a custom prior/callback:
        // update_active is incremented after prior(), so block inside observe_scene via GcNew?
        // Simpler: test drain_callbacks directly with an in-flight ActiveGuard on another thread.
        pthread_t th{};
        auto worker_fn=[](void* p)->void*{
            auto* c=static_cast<DrainCtx*>(p);
            ActiveGuard guard(update_active);
            c->entered.store(true,std::memory_order_release);
            while(!c->allow_exit.load(std::memory_order_acquire))usleep(1000);
            return nullptr;
        };
        assert(pthread_create(&th,nullptr,worker_fn,&ctx)==0);
        while(!ctx.entered.load(std::memory_order_acquire))usleep(1000);
        pthread_t drainer{};
        auto drain_fn=[](void* p)->void*{
            auto* c=static_cast<DrainCtx*>(p);
            drain_callbacks();
            c->drained.store(true,std::memory_order_release);
            return nullptr;
        };
        input_enabled.store(true,std::memory_order_release);
        assert(pthread_create(&drainer,nullptr,drain_fn,&ctx)==0);
        // R19-12: wait until drainer disables callbacks rather than assuming fixed scheduling latency.
        for(unsigned wait=0;wait<1000&&(enabled.load(std::memory_order_acquire)||input_enabled.load(std::memory_order_acquire));wait++)
            usleep(1000);
        assert(!enabled.load(std::memory_order_acquire)&&!input_enabled.load(std::memory_order_acquire));
        assert(!ctx.drained.load(std::memory_order_acquire));
        ctx.allow_exit.store(true,std::memory_order_release);
        pthread_join(th,nullptr);
        pthread_join(drainer,nullptr);
        assert(ctx.drained.load(std::memory_order_acquire)&&update_active.load()==0);
        (void)drain_ctx;
    }
    // Failed focus acquisition plus failed impose rollback retains retry ownership.
    {scenario=0;reset_runtime();bind();enabled=true;request.shell_app=0x60000002;
        focus_rc=-1;fail_impose_release=true;
        hold_game();
        assert(!holding.load()&&impose_held.load()&&!focus_held.load()&&impose_now==1);
        fail_impose_release=false;fake_time=true;test_ms=next_release_ms;
        assert(release_game("rollback retry"));
        assert(!holding.load()&&!impose_held.load()&&impose_now==0);
    }
    // R19-7: home pads resume after three attempts, but unresolved focus stays tracked
    // and continues paced background retries while the original game remains valid.
    for(int running:{0x60000001,-1,0x60000003}){
        const bool gone=running!=0x60000001;
        scenario=0;reset_runtime();bind();enabled=true;input_enabled=true;pad_original=&fake_pad;
        request.shell_app=0x60000002;hold_game();focus_rc=-1;focus_calls=0;
        big_app_result=running;
        const unsigned attempts=gone?1:3;
        fake_time=true;
        for(unsigned i=0;i<attempts;i++){test_ms=next_release_ms;(void)release_game("closed");}
        assert(!holding.load());
        assert(focus_calls==(gone?0:3));
        assert(pad_hook(0).down==pad_down_next);
        if(gone){
            assert(!focus_held.load()&&game_app.load()==-1);
            assert(release_game("already released")&&focus_calls==0);
        }else{
            assert(focus_held.load()&&game_app.load()==0x60000001);
            test_ms=next_release_ms;
            assert(!release_game("retry",true,false)&&focus_calls==3);
            assert(!release_game("background retry",true,true)&&focus_calls==4);
            assert(focus_held.load()&&game_app.load()==0x60000001);
            focus_rc=0;test_ms=next_release_ms;
            assert(release_game("background retry",true,true));
            assert(!focus_held.load()&&game_app.load()==-1&&focus_now==0x60000001&&focus_calls==5);
        }
    }
    // Even impose failure cannot keep pads suppressed past the release attempt bound.
    {scenario=0;reset_runtime();bind();enabled=true;request.shell_app=0x60000002;
        hold_game();fail_impose_release=true;
        fake_time=true;
        for(int i=0;i<3;i++){test_ms=next_release_ms;assert(!release_game("closed"));}
        assert(!holding.load()&&impose_held.load());
        fail_impose_release=false;test_ms=next_release_ms;assert(release_game("impose retry"));
    }
    // A hold stalled longer than the callback drain must roll back its late acquisition.
    for(bool tearing_down:{false,true}){
        scenario=0;reset_runtime();bind();enabled=true;capture=true;request.shell_app=0x60000002;
        stall_focus=true;
        pthread_t ui{};
        assert(!pthread_create(&ui,nullptr,[](void*)->void*{
            ActiveGuard active(update_active);hold_game();return nullptr;
        },nullptr));
        while(!focus_entered.load())usleep(1000);
        teardown=tearing_down;drain_callbacks();capture=false;
        assert(update_active.load()==1&&!release_game("teardown busy"));
        resume_focus=true;assert(!pthread_join(ui,nullptr));
        assert(!holding.load()&&!focus_held.load()&&!impose_held.load()&&!capture.load());
        assert(focus_now==0x60000001&&impose_now==0);
        const unsigned before=focus_calls;hold_game();assert(focus_calls==before);
    }
    // A retry caller's closed-panel observation can be stale by lock acquisition.
    for(bool background:{false,true}){
        scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.shell_app=0x60000002;hold_game();
        capture=true; // panel opened after caller decided to retry
        const unsigned before=focus_calls;
        assert(!release_game(background?"background retry":"retry",true,background));
        assert(capture.load()&&holding.load()&&focus_now==request.shell_app);
        assert(focus_calls==before&&release_attempts==0);
    }
    // Failed focus retries never count as user input; the idle watchdog must win.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.mode=Mode::Widget;root_found=1;widgets_created=1;
        request.shell_app=0x60000002;focus_rc=-1;
        engine_set_capture(nullptr,true);
        const auto opened=last_input_ms.load();
        for(unsigned i=1;i<=hold_idle_ms/200+1;++i){
            test_ms=opened+200*i;update_hook(nullptr);
            assert(last_input_ms.load()==opened);
        }
        assert(!capture.load());
    }
    // Impose-only holds must not retry or log after their first acquisition.
    for(int shell:{0,-1}){scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.mode=Mode::Widget;root_found=1;widgets_created=1;request.shell_app=shell;
        engine_set_capture(nullptr,true);
        assert(holding.load()&&impose_held.load()&&!focus_held.load());
        unsigned before=0;for(const auto& slot:log_slots)if(slot.state.load()==2)++before;
        const auto deadline=next_hold_ms;
        for(unsigned i=1;i<=5;++i){test_ms+=200;update_hook(nullptr);hold_game();}
        unsigned after=0;for(const auto& slot:log_slots)if(slot.state.load()==2)++after;
        assert(next_hold_ms==deadline&&before==after&&impose_calls==1&&focus_calls==0);
    }
    // Release restored focus after capture reopened, while impose stayed acquired.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.mode=Mode::Widget;root_found=1;widgets_created=1;
        request.shell_app=0x60000002;engine_set_capture(nullptr,true);
        fail_impose_release=true;reopen_on_release=true;
        engine_set_capture(nullptr,false); // Focus restoration reopens capture before returning.
        assert(capture.load()&&holding.load()&&impose_held.load()&&!focus_held.load());
        test_ms+=200;const unsigned before=focus_calls;
        update_hook(nullptr);
        assert(focus_held.load()&&focus_now==request.shell_app&&focus_calls==before+1);
    }
    // A contended opening must recover in Update; failed holds retry only every 200 ms.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.mode=Mode::Widget;root_found=1;widgets_created=1;
        request.shell_app=0x60000002;
        assert(!game_busy.test_and_set());engine_set_capture(nullptr,true);
        assert(capture.load()&&!holding.load());game_busy.clear();
        focus_rc=-1;update_hook(nullptr);
        assert(!holding.load()&&focus_calls==1);
        for(unsigned ms:{0,16,199}){test_ms=100000+ms;update_hook(nullptr);}
        assert(focus_calls==1);
        test_ms=100200;focus_rc=0;update_hook(nullptr);
        assert(holding.load()&&focus_calls==2&&focus_now==request.shell_app);
    }
    // UI and worker share one deadline and bound. Stuck impose retries only in worker.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.mode=Mode::Widget;root_found=1;widgets_created=1;
        request.shell_app=0x60000002;hold_game();fail_impose_release=true;
        assert(!release_game("closed"));assert(release_attempts==1);
        const unsigned base=impose_calls;
        for(unsigned ms:{16,199,200,216,399,400}){
            test_ms=100000+ms;update_hook(nullptr);
            (void)release_game("background retry",true,true);
            assert(release_attempts==1+ms/200&&impose_calls==base+ms/200);
        }
        assert(release_attempts==3&&impose_calls==base+2);
        assert(!holding.load()&&impose_held.load()&&!focus_held.load());
        unsigned ready=0;for(const auto& slot:log_slots)if(slot.state.load()==2)++ready;
        assert(ready==3); // HOLD, first release failure, final give-up
        for(unsigned ms:{600,2399,2400,2416,4399}){
            test_ms=100000+ms;update_hook(nullptr);
            (void)release_game("background retry",true,true);
            assert(impose_calls==base+2+(ms>=2400));
        }
        assert(impose_calls==base+3);
        unsigned after=0;for(const auto& slot:log_slots)if(slot.state.load()==2)++after;
        assert(after==ready); // repeated impose failures stay quiet
        test_ms=104400;update_hook(nullptr);assert(impose_calls==base+3);
        big_app_result=0x60000003;engine_set_capture(nullptr,true);
        assert(holding.load()&&focus_held.load()&&impose_held.load());
        assert(game_app.load()==big_app_result&&release_attempts==0&&focus_now==request.shell_app);
        assert(!release_game("background retry",true,true));
        fail_impose_release=false;engine_set_capture(nullptr,false);
        assert(!holding.load()&&!impose_held.load()&&focus_now==big_app_result);
    }
    // Failed focus rollback executes with game_busy held, once, even if it fails.
    {scenario=0;reset_runtime();bind();enabled=true;fake_time=true;
        request.shell_app=0x60000002;focus_rc=-1;fail_impose_release=true;check_rollback_lock=true;
        hold_game();assert(release_attempts==1&&impose_calls==2);
        assert(!game_busy.test_and_set());game_busy.clear();
    }
    // Late acquisition rolls back under the lock once; failures wait for the deadline.
    {scenario=0;reset_runtime();bind();enabled=true;capture=true;fake_time=true;
        request.shell_app=0x60000002;cancel_hold=true;check_rollback_lock=true;
        fail_focus_release=true;fail_impose_release=true;hold_game();
        assert(!capture.load()&&release_attempts==1&&focus_calls==2&&impose_calls==2);
        assert(focus_held.load()&&impose_held.load());
        assert(!release_game("teardown"));assert(focus_calls==2&&impose_calls==2);
        test_ms+=200;fail_focus_release=false;fail_impose_release=false;
        assert(release_game("teardown"));assert(!holding.load());
    }
    // R9-5: idle polls on controller 1 must not reset controller 0's hold timer or gesture_release.
    {scenario=0;reset_runtime();bind();
        poll_open_gesture(bit_options,1000,0);
        poll_open_gesture(0,1200,1);
        poll_open_gesture(0,1400,1);
        poll_open_gesture(bit_options,1599,0);
        assert(chords.load()==0&&!gesture_requested.load());
        poll_open_gesture(0,1600,1);
        poll_open_gesture(bit_options,1600,0);
        assert(chords.load()==1&&gesture_requested.load());
        gesture_requested.store(false);
        engine_set_open(nullptr,1,0x480);
        // Controller 1 is idle, but controller 0 is still holding the new combo: pad 0 stays gated.
        poll_open_gesture(0,2000,1);
        poll_open_gesture(0x480,2000,0);
        poll_open_gesture(0x480,3000,0);
        assert(chords.load()==1&&!gesture_requested.load());
        // Once controller 0 releases, it rearms and fires after options_hold_ms.
        poll_open_gesture(0,3100,0);
        poll_open_gesture(0x480,4000,0);
        poll_open_gesture(0x480,4600,0);
        assert(chords.load()==2&&gesture_requested.load());
    }
    // R9-3: note() and note_async() never spin behind held log_io_busy; overflow drops without blocking.
    {scenario=0;reset_runtime();bind();
        assert(!log_io_busy.test_and_set(std::memory_order_acquire));
        note("queued while busy");
        for(unsigned i=0;i<log_slot_count+5;i++)note_async("hook msg %u",i);
        assert(log_dropped.load()>=6);
        unsigned ready=0;
        for(const auto& slot:log_slots)if(slot.state.load()==2)++ready;
        assert(ready==log_slot_count);
        log_io_busy.clear(std::memory_order_release);
        note_flush();
        assert(log_dropped.load()==0);
        for(const auto& slot:log_slots)assert(slot.state.load()==0);
    }
    // Missing GetData is refused in preflight, before Update or pad patches.
    {scenario=23;reset_runtime();bind();request.mode=Mode::Widget;
        hook_code_size=std::size_t(sysconf(_SC_PAGESIZE));
        hook_code_page=mmap(nullptr,hook_code_size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        assert(hook_code_page!=MAP_FAILED);
        std::memset(hook_code_page,0x90,32);
        std::memcpy(hook_code_page,fake_code,16);
        static_cast<std::uint8_t*>(hook_code_page)[16]=0xc3;
        assert(mprotect(hook_code_page,hook_code_size,PROT_READ|PROT_EXEC)==0);
        State result=run();
        assert(result==State::Refused);
        assert(!update_hook_store.was_installed&&!pad_hook_store.was_installed);
        assert(!enabled.load()&&!input_enabled.load());
        assert(std::memcmp(hook_code_page,fake_code,16)==0);
        if(update_hook_store.trampoline)munmap(update_hook_store.trampoline,update_hook_store.page_size);
        munmap(hook_code_page,hook_code_size);
        hook_code_page=nullptr;hook_code_size=0;
    }
    // R19-8: changing open_config coherently resets prior hold timer without firing on new mask.
    {scenario=0;reset_runtime();bind();
        poll_open_gesture(bit_options|0x80,1000,0);
        poll_open_gesture(bit_options|0x80,1550,0);
        assert(options_since[0].load()==1000&&chords.load()==0);
        engine_set_open(nullptr,1,bit_options|0x80);
        poll_open_gesture(bit_options|0x80,1600,0);
        assert(chords.load()==0&&!gesture_requested.load()&&options_since[0].load()==0&&gesture_release[0].load());
        poll_open_gesture(0,1700,0);assert(!gesture_release[0].load());
        poll_open_gesture(bit_options|0x80,2000,0);
        poll_open_gesture(bit_options|0x80,2600,0);
        assert(chords.load()==1&&gesture_requested.load());
    }
    // R9-33: failed slot/pin reservation must not attach an untracked child.
    {scenario=25;reset_runtime();bind();domain=ptr(1);bind_widget_runtime();prior_calls=1;
        scene_root_handle=gc_new(ptr(c_scene_widget),1);
        const oui::Rect r{0,0,100,40};const oui::Color c{1,1,1,1};
        assert(!engine_add_panel(nullptr,&r,&c));
        assert(!engine_add_label(nullptr,nullptr,&r,"hello"));
        assert(tree_detached()&&handles.size()==1);
        free_handle(scene_root_handle);
    }
    // R9-13: engine_set_image must not cache an unreadable path, and loads once readable.
    {scenario=0;reset_runtime();bind();domain=ptr(1);bind_widget_runtime();prior_calls=1;
        class_image=ptr(c_image);class_asset=ptr(c_asset);method_asset_ctor=ptr(m_asset_ctor);
        scene_root_handle=gc_new(ptr(c_scene_widget),1);
        const oui::Rect r{0,0,64,64};
        void* img=engine_add_image(nullptr,&r,"");assert(img);
        char img_path[300];
        assert(std::snprintf(img_path,sizeof img_path,"%s/late.png",test_ipc_dir)<int(sizeof img_path));
        (void)unlink(img_path);
        assert(!engine_set_image(nullptr,img,img_path));
        assert(slot_of(img)->path[0]==0);
        FILE* f=std::fopen(img_path,"wb");assert(f);std::fputc(1,f);assert(std::fclose(f)==0);
        assert(engine_set_image(nullptr,img,img_path));
        assert(!std::strcmp(slot_of(img)->path,img_path));
        assert(unlink(img_path)==0);
        release_scene_handles();
    }
    // R9-34: AudioProbe invokes RunningBigApp with the shared no-argument signature.
    {scenario=0;reset_runtime();bind();request.mode=Mode::AudioProbe;
        auto set=[](Function index,auto value){request.functions[index]=reinterpret_cast<std::uintptr_t>(value);};
        set(AudioOutInit,relay_init);set(AudioOutOpen,relay_out_open);
        set(AudioOutOutput,probe_out_output);set(AudioOutClose,relay_out_close);
        request.deadline_ms=now_ms(); // 0 loop passes -> immediate report() + drain + close
        big_app_result=0x60000001;
        assert(run_audio_probe()==State::Failed);
        assert(big_app_calls==1);
    }
    // R9-35: prepared-but-never-installed trampolines are unmapped after clearing published pointers,
    // while installed trampolines remain mapped.
    {scenario=0;reset_runtime();bind();
        hook_code_size=std::size_t(sysconf(_SC_PAGESIZE));
        hook_code_page=mmap(nullptr,hook_code_size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        assert(hook_code_page!=MAP_FAILED);
        std::memset(hook_code_page,0x90,32);std::memcpy(hook_code_page,fake_code,16);
        static_cast<std::uint8_t*>(hook_code_page)[16]=0xc3;
        assert(mprotect(hook_code_page,hook_code_size,PROT_READ|PROT_EXEC)==0);
        assert(prepare_hook(pad_hook_store,hook_code_page,reinterpret_cast<void*>(&pad_hook),query_fake,
                            mprotect_fake,mmap_fake,munmap_fake));
        pad_original.store(reinterpret_cast<PadCall>(pad_hook_store.trampoline),std::memory_order_release);
        const unsigned before_unmap=munmap_calls;
        cleanup_uninstalled_hooks();
        assert(!pad_hook_store.trampoline&&!pad_original.load()&&munmap_calls==before_unmap+1);
        assert(prepare_hook(update_hook_store,hook_code_page,reinterpret_cast<void*>(&update_hook),query_fake,
                            mprotect_fake,mmap_fake,munmap_fake));
        original.store(reinterpret_cast<Update>(update_hook_store.trampoline),std::memory_order_release);
        assert(install_hook(update_hook_store,query_fake)&&update_hook_store.was_installed);
        cleanup_uninstalled_hooks();
        assert(update_hook_store.trampoline&&munmap_calls==before_unmap+1);
        assert(remove_hook(update_hook_store,query_fake));
        munmap(update_hook_store.trampoline,update_hook_store.page_size);
        munmap(hook_code_page,hook_code_size);
        hook_code_page=nullptr;hook_code_size=0;
    }
    // R19-9: unresolved game release on teardown prevents State::Passed.
    {scenario=24;reset_runtime();bind();request.mode=Mode::Observe;
        hook_code_size=std::size_t(sysconf(_SC_PAGESIZE));
        hook_code_page=mmap(nullptr,hook_code_size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        assert(hook_code_page!=MAP_FAILED);
        std::memset(hook_code_page,0x90,32);std::memcpy(hook_code_page,fake_code,16);
        static_cast<std::uint8_t*>(hook_code_page)[16]=0xc3;
        assert(mprotect(hook_code_page,hook_code_size,PROT_READ|PROT_EXEC)==0);
        updates.store(1);root_found.store(1);
        holding.store(true);impose_held.store(true);game_app.store(0x60000001);
        fail_impose_release=true;
        request.deadline_ms=now_ms()+50;
        const State result=run();
        assert(result==State::Failed&&impose_held.load()&&!update_hook_store.installed);
        if(update_hook_store.trampoline)munmap(update_hook_store.trampoline,update_hook_store.page_size);
        munmap(hook_code_page,hook_code_size);
        hook_code_page=nullptr;hook_code_size=0;
    }
    // R9-30: verify worker log and status files were written inside the isolated test directory.
    {char log_file[320],status_file[320];
     assert(path(log_file,sizeof log_file,test_log_dir,"overlay-worker.log"));
     assert(path(status_file,sizeof status_file,test_ipc_dir,"status.bin"));
     assert(access(log_file,F_OK)==0&&access(status_file,F_OK)==0);}
    std::puts("PASS: fake Mono resolution/signature failures, thread detach, Update pass-through, bounded probes,"
              " GC roots, widget create/rollback/remove lifecycle, handle release, stop-before-create,"
              " pad/share pass-through and gestures; no console calls");
}
