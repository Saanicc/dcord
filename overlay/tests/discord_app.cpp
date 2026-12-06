// SPDX-License-Identifier: AGPL-3.0-or-later
// The Discord overlay UI against a fake Builder: the core's line, the talking card, the
// call panel, its tiles and focus.
#include "../src/app/overlay_ui.hpp"
static char pill_test_dir[160]{}; // holds the test's 160-byte temp paths
#define LIVE_PILL_HOST
#define LIVE_PILL_DIR pill_test_dir
#include "../src/app/discord_app.inc"
#include <cassert>
#include <dirent.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
struct Widget {
    bool label=false, image=false, visible=true;
    char text[2200]="", path[160]="";
    oui::Rect r{};
    int valign=0,weight=0,align=0;float size=0;
    oui::Color tint{},ink{};
};
Widget widgets[224];
int used=0,fail_widget_at=-1;

void* add(bool label,bool image,const oui::Rect* r,const char* text){
    assert(used<224); // the engine's limit
    if(used==fail_widget_at){++used;return nullptr;}
    Widget& w=widgets[used++];
    w=Widget{};w.label=label;w.image=image;w.r=*r;
    std::snprintf(image?w.path:w.text,image?160:2200,"%s",text?text:"");
    return &w;
}
void* add_panel(void*,const oui::Rect* r,const oui::Color*){return add(false,false,r,nullptr);}
void* add_label(void*,void*,const oui::Rect* r,const char* t){return add(true,false,r,t);}
void* add_image(void*,const oui::Rect* r,const char* p){return add(false,true,r,p);}
bool set_text(void*,void* w,const char* t){std::snprintf(static_cast<Widget*>(w)->text,2200,"%s",t);return true;}
bool set_visible(void*,void* w,bool on){if(w)static_cast<Widget*>(w)->visible=on;return true;}
bool set_color(void*,void*,const oui::Color*){return true;}
bool set_image(void*,void* w,const char* p){std::snprintf(static_cast<Widget*>(w)->path,160,"%s",p);return true;}
bool set_tint(void*,void* w,const oui::Color* c){static_cast<Widget*>(w)->tint=*c;return true;}
bool set_style(void*,void* w,float size,int weight,const oui::Color* c,int align){
    auto& item=*static_cast<Widget*>(w);item.size=size;item.weight=weight;item.ink=*c;item.align=align;return true;}
bool set_rect(void*,void* w,const oui::Rect* r){static_cast<Widget*>(w)->r=*r;return true;}
int hold_ms=600;
bool set_hold(void*,int ms){hold_ms=ms;return true;}
bool capturing=false;
char sent[64]="";
bool fail_send=false,fail_send_text=false;
bool set_capture(void*,bool on){capturing=on;return true;}
bool send(void*,const char* t){if(fail_send)return false;std::snprintf(sent,sizeof sent,"%s",t);return true;}
char sent_text[9000]="",sent_channel[32]="";int sent_texts=0;
bool send_text(void*,const char* t,const char* c){if(fail_send_text)return false;std::snprintf(sent_text,sizeof sent_text,"%s",t);std::snprintf(sent_channel,sizeof sent_channel,"%s",c);++sent_texts;return true;}
float text_width(void*,void* l){return 15.f*float(std::strlen(static_cast<Widget*>(l)->text));} // 15 px a byte
bool set_valign(void*,void* l,int v){static_cast<Widget*>(l)->valign=v;return true;}
std::uint32_t fake_held=0;
std::uint64_t fake_now=100000;
std::uint32_t configured_mask=0x100;
bool recorder_active=false;
bool set_open(void*,int mode,std::uint32_t combo){configured_mask=oui::open_buttons(mode,combo);return true;}
bool set_recording(void*,bool on){recorder_active=on;return true;}
std::uint32_t held_buttons(void*){return fake_held;}
std::uint64_t clock_ms(void*){return fake_now;}
float sw(void*){return 1920;}
float sh(void*){return 1080;}
const oui::Builder::Vt vt{add_panel,add_label,set_text,set_visible,set_color,sw,sh,set_capture,send,
                          add_image,set_image,set_tint,set_style,set_rect,set_hold,send_text,text_width,set_valign,set_open,set_recording,held_buttons,clock_ms};

Widget* w(void* p){return static_cast<Widget*>(p);}
bool shows(const char* text){
    for(int i=0;i<used;i++)if(widgets[i].visible&&widgets[i].label){
        char normalized[2200];std::snprintf(normalized,sizeof normalized,"%s",widgets[i].text);
        for(char* p=normalized;*p;++p)if(*p=='\n')*p=' ';
        if(!std::strcmp(normalized,text))return true;
    }
    return false;}
bool ends(const char* s,const char* tail){
    const std::size_t a=std::strlen(s),b=std::strlen(tail);return a>=b&&!std::strcmp(s+a-b,tail);}
}

int main(){
    using namespace oui::app;
    using oui::app::open; // disambiguate from POSIX ::open brought in by <fcntl.h>
    // A missing appended field keeps unity; future appended fields are ignored.
    State parsed;
    assert(parse("3|c|o|1||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",parsed));
    assert(parsed.set[kHeadsetVolume]==10&&parsed.set[2]==5&&parsed.bt_on);
    assert(parse("3|c|o|1||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1.4.999|1~~|",parsed));
    assert(parsed.set[kHeadsetVolume]==4&&parsed.set[2]==5&&parsed.bt_on);
    assert(parsed.audio[0].count==2&&parsed.audio[1].count==2&&!parsed.audio_wire);
    assert(parse("3|c|o|1||0|Call||720p||1~~|11~~Mira~t|4660.22136;in:2:0.0.0~Automatic,3.0.0~AirPods,4.4660.22136~Desk%7C%2C%3B%3A%7E%25;out:1:0.0.0~Automatic,1.0.0~TV / Controller|future",parsed));
    assert(parsed.count==1&&!std::strcmp(parsed.people[0].name,"Mira"));
    assert(parsed.audio_wire&&parsed.audio_vid[0]==4660&&parsed.audio_pid[0]==22136);
    assert(parsed.audio[0].count==3&&parsed.audio[0].selected==2);
    assert(!std::strcmp(parsed.audio[0].options[2].name,"Desk|,;:~%"));
    assert(parsed.audio[1].selected==1&&parsed.audio[1].options[1].choice==1);
    assert(parse("3|c|o|1||0|Call||720p||1~~||1739.5525.2830.3639;in:1:0.0.0~Automatic,4.2830.3639~Jabra;out:2:0.0.0~Automatic,1.0.0~TV,4.1739.5525~DAC",parsed));
    assert(parsed.audio_vid[0]==2830&&parsed.audio_pid[0]==3639);
    assert(parsed.audio_vid[1]==1739&&parsed.audio_pid[1]==5525);
    assert(parsed.audio[0].selected==1&&parsed.audio[1].selected==2);
    assert(parse("3|c|o|0||0|||||0~~||0.0;in:1:0.0.0~Automatic,1.0.0~TV / Controller;out:0:0.0.0~Automatic",parsed));
    assert(parsed.audio[0].count==2&&parsed.audio[0].selected==1);
    assert(parse("3|c|o|0||0|||||0~~||0.0;in:5:0.0.0~Automatic,4.1.1~One,4.2.2~Two,4.3.3~Three,4.4.4~Four,4.5.5~Five,4.6.6~Six;out:0:0.0.0~Automatic",parsed));
    assert(parsed.audio[0].count==kOptions&&parsed.audio[0].selected==5);
    assert(!std::strcmp(parsed.audio[0].options[5].name,"Five"));
    char decoded[40];audio_name("Mic%20%C3%A9%7C",decoded,sizeof decoded);
    assert(!std::strcmp(decoded,"Mic é|"));
    auto audio_line=[&](const std::string& audio){
        const std::string line="3|c|o|0||0|||||0~~||"+audio;
        // Exact allocation lets ASan catch reads past the line's terminating NUL.
        char* wire=new char[line.size()+1];std::memcpy(wire,line.c_str(),line.size()+1);
        assert(parse(wire,parsed));delete[] wire;
        for(const auto& list:parsed.audio){
            assert(list.count>=1&&list.count<=kOptions);
            assert(list.selected>=0&&list.selected<list.count);
            // Truncated lines can retain a valid partial name (even just "A").
            // Complete automatic labels are checked separately below.
            assert(list.options[0].choice==0&&list.options[0].name[0]);
        }
    };
    audio_line("0.0;in:0:0.0.0~Automatic (Desk mic),1.0.0~TV / Controller;out:0:0.0.0~Automatic (ddHiFi DAC),1.0.0~TV / Controller");
    assert(parsed.audio[0].selected==0&&parsed.audio[0].options[0].choice==0);
    assert(!std::strcmp(parsed.audio[0].options[0].name,"Automatic (Desk mic)"));
    assert(!std::strcmp(parsed.audio[1].options[0].name,"Automatic (ddHiFi DAC)"));
    audio_line("0.0;in:0:0.0.0~Automatic (xxxxxxxxxxxxxxxxxxxxxxxxxxx)");
    assert(std::strlen(parsed.audio[0].options[0].name)==39&&parsed.audio[0].options[0].name[38]==')');
    audio_line("0.0;in:0:0.0.0~Automatic (xxxxxxxxxxxxxxxxxxxxxxxxx%C3%A9)");
    assert(std::strlen(parsed.audio[0].options[0].name)==39&&parsed.audio[0].options[0].name[38]==')');
    audio_line("0.0;in:0:0.0.0~Default"); // Old core still gets the new fallback label.
    assert(!std::strcmp(parsed.audio[0].options[0].name,"Automatic"));
    const char* bad_entries[]={
        "4.1.2~", "4.1.2", "4.1~Mic", "4.1.2junk~Mic", "4.1.2.~Mic", "4.1x.2~Mic",
        "x.1.2~Mic", "4.x.2~Mic", "4.1.x~Mic", "-1.1.2~Mic", "9.1.2~Mic",
        "4.-1.2~Mic", "4.1.-2~Mic", "4.65536.2~Mic", "4.1.65536~Mic",
        "999999999999999999999.1.2~Mic", "4.999999999999999999999.2~Mic",
        "4.1.999999999999999999999~Mic", "4.1.2~%", "4.1.2~%E2%8", "4.1.2~%GG",
        "4.1.2~%E2", "4.1.2~%E2%80", "4.1.2~%80", "4.1.2~%FF", "4.1.2~%ED%A0%80"
    };
    for(const char* bad:bad_entries){
        audio_line(std::string("0.0;in:1:0.0.0~Automatic,")+bad+",4.3.4~Good");
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
        assert(!std::strcmp(parsed.audio[0].options[1].name,"Good"));
        audio_line(std::string("0.0;in:2:0.0.0~Automatic,")+bad+",4.3.4~Good");
        assert(parsed.audio[0].selected==1); // Skipped entries must not retarget the saved selection.
    }
    for(const char* selected:{"-1","99","2147483647","999999999999999999999","nope",""}){
        audio_line(std::string("0.0;in:")+selected+":0.0.0~Automatic,4.1.2~Mic");
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
    }
    for(const char* bad:{"0", "0.x", "0.0junk", "-1.0", "65536.0", "0.999999999999999999999"}){
        audio_line(std::string(bad)+";in:1:0.0.0~Automatic,4.1.2~Mic");
        assert(!parsed.audio_wire&&parsed.audio[0].selected==0);
    }
    for(const char* bad:{"in0:0.0.0~Automatic", "in:0.0.0~Automatic", "in:0:4.1.2~Mic"}){
        audio_line(std::string("0.0;")+bad);
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
    }
    audio_line("0.0;in:6:0.0.0~Automatic,4.1.1~One,4.2.2~Two,4.3.3~Three,4.4.4~Four,4.5.5~Five,4.6.6~Six");
    assert(parsed.audio[0].count==kOptions&&parsed.audio[0].selected==0);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~Headph"); // Line cut mid-name.
    assert(parsed.audio[0].count==2&&!std::strcmp(parsed.audio[0].options[1].name,"Headph"));
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%E2%8");
    assert(parsed.audio[0].count==1&&parsed.audio[0].selected==0);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%");
    assert(parsed.audio[0].count==1);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%7C%3B%3A%2C%7E%2E%25");
    assert(!std::strcmp(parsed.audio[0].options[1].name,"|;:,~.%"));
    const std::string complete="4660.22136;in:2:0.0.0~Automatic,3.0.0~Abhiram%E2%80%99s AirPods Pro,4.4660.22136~Headphone Zone;out:1:0.0.0~Automatic,4.1.2~Jabra Evolve2 30 SE";
    audio_line(complete.substr(0,23)); // First nonempty choice-0 name in the truncation sweep.
    assert(parsed.audio[0].count==1&&parsed.audio[0].selected==0);
    assert(!std::strcmp(parsed.audio[0].options[0].name,"A"));
    assert(!std::strcmp(parsed.audio[1].options[0].name,"Automatic")); // Missing direction keeps defaults.
    for(std::size_t cut=0;cut<=complete.size();++cut)audio_line(complete.substr(0,cut));
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~"+std::string(2000,'x'));
    assert(parsed.audio[0].count==1); // Oversized fields must not turn into valid partial entries.
    oui::Builder b{&vt,nullptr};
    char temp_dir[]="/tmp/discord-pill-XXXXXX";assert(mkdtemp(temp_dir));
    std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s",temp_dir);
    auto touch=[&](const char* name){char path[240];std::snprintf(path,sizeof path,"%s/%s",temp_dir,name);
        FILE* f=std::fopen(path,"wb");assert(f);std::fputs("sentinel",f);assert(std::fclose(f)==0);};
    reset();
    assert(build(b));
    assert(used==217&&used<=224);
    for(int i=0;i<used;i++)assert(!widgets[i].visible); // nothing before the core says anything

    // In a call, only talkers appear: no call title, self row, header or hints.
    on_text("3|c|o|1||0|Raid Night|42:10|720p \xc2\xb7 30 fps|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t,12~~Kenji~t,13~13_cd~Ana~m,14~14_ef~Theo~-",b);
    assert(w(card)->visible&&!w(live_background)->visible&&!shows("Raid Night"));
    assert(shows("Mira")&&shows("Kenji")&&!shows("You \xc2\xb7 mic on")&&!shows("Hold Options for controls"));
    assert(ends(w(talk_avatar[0])->path,"/av/11_ab.png")&&ends(w(talk_avatar[1])->path,"avatar_none.png")); // not fetched yet
    assert(w(card)->r.h==148&&ends(w(card)->path,"glance_2.png")&&w(talk_ring[0])->r.y==34+16);
    assert(!w(talk_avatar[2])->visible&&!w(dock)->visible);

    // Live and muted: independent compact pill; one-talker card below it.
    on_text("3|c|m|1|18:42|3|Raid Night|1:02:03|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    while(pump_io())poll_live_io(b);
    assert(w(live_background)->visible&&shows("18:42")&&shows("3")&&!shows("Raid Night")&&!shows("You \xc2\xb7 muted"));
    assert(w(card)->r.h==88&&w(card)->r.y==pill::get(pill::Height)+14&&ends(w(live_mic)->path,"mic_off.png"));
    assert(w(live_background)->r.y==0&&w(live_background)->r.h==pill::get(pill::Height)&&w(live_background)->r.x+w(live_background)->r.w==1920);
    on_gesture(oui::Gesture::Chord,b);assert(!w(live_background)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(w(live_background)->visible&&w(card)->visible);

    // The panel: four rows (talking ring on Mira), the tiles, focus on Mute, capture on.
    on_text("3|c|o|1||0|Raid Night|42:10|720p \xc2\xb7 30 fps|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t,13~13_cd~Ana~m,14~14_ef~Theo~d,15~~Sam~-,16~~Nova~-",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(capturing&&w(dock)->visible&&!w(card)->visible);
    assert(shows("Raid Night")&&shows("42:10")&&shows("Mira")&&shows("Ana")&&shows("Theo")&&shows("Sam")&&!shows("Nova"));
    assert(w(row_ring[0])->visible&&!w(row_ring[1])->visible);
    assert(ends(w(row_icon[1])->path,"mic_off.png")&&ends(w(row_icon[2])->path,"headphones_off.png"));
    assert(shows("Mute")&&shows("Deafen")&&shows("Go Live")&&shows("720p \xc2\xb7 30 fps")&&shows("Leave"));
    assert(w(tile_focus)->r.x==1347-6&&w(tile[0])->r.y==184+143*4+10&&w(dock_end)->r.y==1036-40&&w(dock_mid)->r.h==1036-34-80);
    on_pad(0x80,0,0,b);assert(!std::strcmp(sent,"mute"));
    on_pad(0x4,0,0,b);on_pad(0x80,0,0,b);assert(!std::strcmp(sent,"deafen")&&w(tile_focus)->r.x==1347+132-6);
    on_pad(0,0.9f,0,b);on_pad(0,0.9f,0,b);on_pad(0x80,0.9f,0,b);assert(!std::strcmp(sent,"golive")); // held: one step
    on_pad(0,0,0,b);on_pad(0x1,0,0,b);on_pad(0x1,0,0,b);on_pad(0x1,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"leave")); // left from Mute wraps to Leave
    on_pad(0x40,0,0,b); // Circle closes
    assert(!capturing&&!w(dock)->visible&&!w(tile[0])->visible&&w(card)->visible);
    // One person: the panel ends under them.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~-",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(w(tile[0])->r.y==184+143+10&&w(dock_end)->r.y==184+143+10+140+32+28+70-40&&w(rule)->r.y==184+143+10+172);
    on_gesture(oui::Gesture::Chord,b);

    // Muted and live: the tiles say so.
    on_text("3|c|m|1|0:12|1|Raid Night||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(shows("Unmute")&&shows("Stop")&&shows("0:12")&&ends(w(tile_icon[0])->path,"mic_off.png"));
    on_gesture(oui::Gesture::Chord,b);

    // The card off (Settings, or nobody talking), and out of the call.
    on_text("3|c|o|0||0|Raid Night||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|14~~Kenji~-",b);
    assert(!w(card)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(shows("Not in a call")&&!w(row_bg[0])->visible&&!w(tile[0])->visible&&!w(timer)->visible);
    sent[0]=0;on_pad(0x80,0,0,b);assert(!sent[0]); // nothing to act on
    on_gesture(oui::Gesture::Chord,b);

    // Tabs change display order without changing wire slots.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    on_gesture(oui::Gesture::Chord,b);on_pad(kOptionsButton,0,0,b);
    assert(settings&&tab==0&&shows("Mic volume")&&shows("Call volume"));
    assert(shows("Headset volume")&&shows("Input")&&shows("Output")&&w(slider_knob[2])->visible);
    // Console PUI is single-line and wider than the PC font. Check actual row rects
    // without shrinking the text, for defaults and every finite choice/slider value.
    {
        const State saved=st;
        auto chrome_fits=[&](){
            float right=w(chip_l1)->r.x+w(chip_l1)->r.w;
            assert(w(chip_l1)->r.x>=kDockX);
            for(int i=0;i<kTabCount;i++){
                const Widget* word=w(tab_word[i]);const Widget* pill=w(tab_pill[i]);
                assert(!std::strchr(word->text,'\n')&&word->size==18);
                assert(help_width(word->text,word->size)+12<=word->r.w);
                assert(word->r.x>=pill->r.x&&word->r.x+word->r.w<=pill->r.x+pill->r.w);
                assert(pill->r.x>=right+kTabGap-0.01f);
                right=pill->r.x+pill->r.w;
            }
            assert(w(chip_r1)->r.x>=right+kTabGap-0.01f);
            assert(w(chip_r1)->r.x+w(chip_r1)->r.w<=kDockX+kDockW);
            right=kDockX;
            for(int i=0;i<3;i++)if(w(hint_text[i])->visible){
                const Widget* word=w(hint_text[i]);const Widget* icon=w(hint_icon[i]);
                assert(!std::strchr(word->text,'\n')&&word->size==21);
                assert(help_width(word->text,word->size)<=word->r.w);
                assert(icon->r.x>=right&&word->r.x>=icon->r.x+icon->r.w);
                assert(word->r.x+word->r.w<=kDockX+kDockW);
                right=word->r.x+word->r.w;
            }
        };
        auto fits=[&](){
            render(b);chrome_fits();
            for(int i=0;i<rows_in(kTabs[tab]);i++){
                const Widget* name=w(set_name[i]);const Widget* value=w(set_value[i]);
                for(const Widget* label:{name,value})if(label->visible){
                    assert(!std::strchr(label->text,'\n'));
                    assert(help_width(label->text,label->size)<=label->r.w);
                    assert(label->valign==2&&label->r.h==36);
                    assert(label->r.y==w(set_bg[i])->r.y+(kItemH-36)/2);
                }
                assert(name->size==22&&value->size==21);
                if(value->visible)assert(name->r.x+name->r.w+16<=value->r.x+0.01f);
            }
            const float bottom=w(dock_end)->r.y+w(dock_end)->r.h;
            assert(bottom<=kDockY+kDockH);
            for(int i=0;i<3;i++){
                assert(w(hint_icon[i])->r.y+w(hint_icon[i])->r.h<=bottom);
                assert(w(hint_text[i])->r.y+w(hint_text[i])->r.h<=bottom);
            }
            for(void* note:combo_note)assert(!w(note)->visible);
        };
        for(tab=0;tab<kTabCount;tab++){
            fits();
            for(int i=0;i<rows_in(kTabs[tab]);i++){
                const int s=setting_at(kTabs[tab],i);
                if(s>=0){
                    const int before=st.set[s];
                    for(int v=kSettings[s].min;v<=kSettings[s].max;v++){st.set[s]=v;fits();}
                    st.set[s]=before;
                }
            }
        }
        // Expanded settings use Close; help hides Select and Help. Check both states.
        tab=1;row=0;expanded=true;render(b);chrome_fits();
        assert(!std::strcmp(w(hint_text[1])->text,"Close"));
        expanded=false;settings_help=true;render(b);chrome_fits();
        settings_help=false;
        tab=0;
        for(int d=0;d<2;d++)st.audio[d].selected=1; // TV / Controller on both routes.
        fits();assert(shows("TV / Controller"));
        tab=2;st.set[kOpenCombo]=kL3|kR3;fits(); // L3 + R3 belongs in the action row.
        assert(!std::strcmp(w(set_value[1])->text,"L3 + R3"));
        for(const char* status:{"Buttons saved","Saving buttons...","Recording cancelled","Save failed. Retry"}){
            combo_status=status;fits();
        }
        combo_status="";
        st=saved;tab=0;render(b);
    }
    const char* tabs[]={"Voice","Go Live","Overlay","Alerts","Headset"};
    const int voice_rows[]={1,2,kHeadsetVolume,kInput,kOutput};
    const int overlay_rows[]={kOpenMode,kSetButtons,5,3,kCardCorner,kPillCorner};
    for(int i=0;i<kTabCount;i++)assert(!std::strcmp(kTabs[i].name,tabs[i]));
    for(int i=0;i<5;i++)assert(kTabs[0].rows[i]==voice_rows[i]);
    for(int i=0;i<6;i++)assert(kTabs[2].rows[i]==overlay_rows[i]);
    assert(rows_in(kTabs[4])==1&&setting_at(kTabs[4],0)==kCallMode);
    for(const auto& set:kSettings)assert(std::strcmp(set.key,"golive_method")&&std::strcmp(set.key,"controller_audio"));
    assert(setting_help_text(nullptr)==nullptr&&setting_help_text("absent")==nullptr);
    char wrapped_help[20][512]={},joined_help[2048]={};
    const char* prose=setting_help_text("mic_gain");
    const int help_count=wrap_help(prose,wrapped_help,20,23,kRowW-44);
    for(int i=0;i<help_count;++i){
        assert(help_width(wrapped_help[i],23)<=kRowW-44);
        const auto n=std::strlen(joined_help);
        const int wrote=std::snprintf(joined_help+n,sizeof joined_help-n,"%s%s",i?" ":"",wrapped_help[i]);
        assert(wrote>=0&&std::size_t(wrote)<sizeof joined_help-n);
    }
    assert(!std::strcmp(joined_help,prose)); // wrapping drops no words

    assert(!std::strcmp(setting_help_id(kInput),"input")&&!std::strcmp(setting_help_id(kOutput),"output"));
    assert(!std::strcmp(setting_help_id(kSetButtons),"record_combo"));
    assert(w(hint_icon[2])->visible&&shows("Help")&&ends(w(hint_icon[2])->path,"glyph_triangle.png"));
    sent[0]=0;on_pad(kTriangle,0,0,b);
    assert(settings_help&&!expanded&&!kb&&!w(set_focus)->visible&&!w(set_bg[0])->visible);
    assert(shows("Microphone volume")&&!w(hint_icon[2])->visible);
    assert(!std::strncmp(w(combo_note[1])->text,"How loud others hear you.",25)); // src/settings_help.h, wrapped
    const int oldrow=row;on_pad(kDown|kRight|kCross|kR1,0,0,b);
    assert(settings_help&&row==oldrow&&tab==0&&!sent[0]);
    on_pad(kCircle,0,0,b);assert(settings&&!settings_help&&w(set_focus)->visible);
    row=1;render(b);assert(w(hint_icon[2])->visible); // every row has help in src/settings_help.h
    on_pad(kTriangle,0,0,b);assert(settings_help);on_pad(kCircle,0,0,b);assert(!settings_help);
    row=0;render(b);
    const float knob=w(slider_knob[0])->r.x;
    on_pad(0x4,0,0,b);assert(!std::strcmp(sent,"set mic_gain 6")&&w(slider_knob[0])->r.x>knob&&shows("120%"));
    // Fast presses: a line from before them does not pull the slider back.
    on_pad(0x4,0,0,b);assert(shows("140%"));
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.6.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    assert(shows("140%"));
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    assert(shows("140%")); // confirmed
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-|0.0;in:1:0.0.0~Automatic,3.0.0~AirPods,4.4660.22136~USB mic;out:0:0.0.0~Automatic,1.0.0~TV / Controller",b);
    row=3;on_pad(0x80,0,0,b);
    assert(shows("USB mic")&&w(drop_check)->r.y==w(drop_bg)->r.y+6+48+10);
    on_pad(0x8,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"set usb_in_vid 4660")&&audio_pick.active);
    on_tick(30,b);assert(!std::strcmp(sent,"set usb_in_vid 4660")); // Not echoed: retry, no overwrite.
    st.audio_vid[0]=4660;on_tick(60,b);assert(!std::strcmp(sent,"set usb_in_pid 22136"));
    st.audio_pid[0]=22136;on_tick(90,b);assert(!std::strcmp(sent,"set microphone 4")&&!audio_pick.active);
    st.audio[1].options[st.audio[1].count++]={4,1739,5525,"DAC"}; // R9-17: a pick needs a listed device
    audio_pick={true,1,{4,1739,5525,"DAC"},0,1000};
    on_tick(120,b);assert(!std::strcmp(sent,"set usb_out_vid 1739"));
    st.audio_vid[1]=1739;
    on_tick(150,b);assert(!std::strcmp(sent,"set usb_out_pid 5525"));
    st.audio_pid[1]=5525;
    on_tick(180,b);assert(!std::strcmp(sent,"set speaker 4")&&!audio_pick.active);
    assert(st.audio_vid[0]==4660&&st.audio_pid[0]==22136);
    row=4;on_pad(0x80,0,0,b);on_pad(0x8,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"set speaker 1"));
    row=3;on_pad(0x80,0,0,b);option=2;
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-",b);
    assert(expanded&&option==1&&shows("Automatic")&&shows("TV / Controller")&&!shows("USB mic")); // Hot unplug / old core.
    on_pad(0x40,0,0,b);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    on_pad(kR1,0,0,b);assert(tab==1&&shows("Stream quality"));
    on_pad(kCross,0,0,b);assert(expanded&&shows("1080p \xc2\xb7 60 fps"));
    assert(!w(nitro_note[0])->visible);
    on_pad(kDown,0,0,b);assert(shows("Needs Nitro or a boosted server"));
    on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set golive_quality 1")&&!expanded);
    on_pad(kR1,0,0,b);assert(tab==2&&shows("Overlay button")&&shows("Record combo"));
    assert(shows("Card position")&&shows("Badge position")&&shows("Button hold time"));
    row=5;on_pad(kCross,0,0,b);assert(expanded&&shows("Bottom left"));
    assert(w(drop_check)->r.y==w(drop_bg)->r.y+6+48+10);
    on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set overlay_pill_corner 2"));
    row=4;on_pad(kCross,0,0,b);on_pad(kUp,0,0,b);on_pad(kCross,0,0,b);
    assert(!std::strcmp(sent,"set overlay_card_corner 0"));
    row=2;on_pad(kLeft,0,0,b);assert(!std::strcmp(sent,"set overlay_hold 2")&&hold_ms==500);
    on_pad(kR1,0,0,b);assert(tab==3&&shows("Alerts while gaming"));
    assert(w(set_toggle[0])->visible);on_pad(kCross,0,0,b);
    assert(!std::strcmp(sent,"set notify_dm 0"));on_pad(kCross,0,0,b);
    on_pad(kR1,0,0,b);assert(tab==4&&shows("Call quality")&&!shows("Bluetooth"));
    on_pad(kCross,0,0,b);assert(expanded&&shows("Low latency"));
    on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set bt_handsfree 1"));
    on_pad(kR1,0,0,b);assert(tab==0&&shows("Mic volume"));
    on_pad(kCircle,0,0,b);assert(!settings&&w(tile[0])->visible);
    on_gesture(oui::Gesture::Chord,b);
    // Confirm the corner choices, then change the card independently. Legacy position is ignored.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.5.3.1.1.1.0.0.2.0|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->visible&&w(card)->r.x==31&&w(card)->r.y==34);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.3|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->r.x==1574&&w(card)->r.y==1080-34-88);
    // Live: the quality row is fixed.
    on_text("3|c|o|1|0:05|2|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);on_pad(0x100,0,0,b);on_pad(kR1,0,0,b);
    sent[0]=0;on_pad(0x80,0,0,b);assert(!sent[0]&&shows("Live now")&&!w(drop_bg)->visible&&!w(set_chevron[0])->visible);
    on_pad(0x40,0,0,b);on_gesture(oui::Gesture::Chord,b);

    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The core quit: an open panel closes and gives the pad back; nothing opens until it is back.
    on_gesture(oui::Gesture::Chord,b);assert(capturing&&w(dock)->visible);
    on_text("3|x|o|0||0||||||",b);
    assert(!capturing&&!w(dock)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing&&!w(dock)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The core crashed: no new line (no beat) for 10 s acts like the quit line.
    on_tick(1,b);on_text("3|c4|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->visible); // the beat digit after the state is ignored
    on_gesture(oui::Gesture::Chord,b);assert(capturing);
    on_tick(300,b);on_text("3|c9|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b); // only the beat
    on_tick(300+60*10,b);assert(capturing); // not yet: 10 s from the last beat
    on_tick(301+60*10,b);assert(!capturing&&!w(dock)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing);
    on_text("3|c5|o|1||0|Raid Night|1:01|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);assert(w(card)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The keyboard: Triangle on the Chat tab opens it for that chat; the call page has none.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    on_gesture(oui::Gesture::Chord,b);assert(capturing);
    auto pad=[&](std::uint32_t d,float lx=0,float ly=0){on_pad(d,lx,ly,b);};
    auto key=[&](int r,int c){kb_row=r;kb_col=c;kb_x=key_center(r,c);pad(0x80);}; // press that key
    assert(open&&page==0&&!settings&&!settings_help&&!kb);
    pad(kTriangle); // The call page has neither settings help nor a keyboard.
    assert(open&&capturing&&page==0&&!settings&&!settings_help&&!kb);
    assert(w(dock)->visible&&w(tile[0])->visible&&!w(set_focus)->visible);
    assert(!w(kb_field)->visible&&!w(hint_icon[3])->visible);
    on_chat("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n",b);
    auto open_kb=[&]{
        assert(open&&!settings&&!settings_help&&!kb);
        page=1;render(b);pad(kTriangle); // Chat routes Triangle to its keyboard, never settings help.
        assert(page==1&&!settings&&!settings_help&&kb);
        assert(w(kb_field)->visible&&w(kb_pages)->visible&&w(kb_hl)->visible);
    };
    sent[0]=0;open_kb();
    assert(w(kb_input)->visible&&!std::strcmp(w(kb_input)->text,"Message #raid-night")&&ends(w(kb_pages)->path,"kb_lower.png"));
    assert(w(kb_hl)->r.x==86&&w(kb_hl)->r.y==726&&w(kb_hl)->r.w==100&&w(kb_hl)->r.h==62&&ends(w(kb_hl)->path,"kb_hl_1.png"));
    assert(capturing&&w(dock)->visible&&!sent[0]); // the panel stays; the pad is the keyboard's now
    // Moving: D-pad right (+Cross types), left wraps, up/down change rows, stick one step per push.
    pad(0x80);assert(!std::strcmp(kb_text,"q")&&shows("q"));
    pad(0x4);assert(w(kb_hl)->r.x==86+108);pad(0x80);assert(!std::strcmp(kb_text,"qw"));
    pad(0x1);pad(0x1);assert(kb_col==10&&w(kb_hl)->r.x==86+1080); // wrapped to '#'
    pad(0x4);assert(kb_col==0);pad(0x1);assert(kb_col==10);
    pad(0,0.9f);pad(0,0.9f);assert(kb_col==0); // the stick: one step at once
    {const int c=kb_col;for(int i=0;i<23;i++)pad(0,0.9f); // held: a step at 300 ms, then every 6 frames
     assert(kb_col==(c+2)%11);pad(0,0);pad(0,0.9f);assert(kb_col==(c+3)%11);
     for(int i=0;i<19;i++)pad(0,0.97f);assert(kb_col==(c+4)%11); // pushed all the way: every 4
     for(int i=0;i<4;i++)pad(0,0.97f);assert(kb_col==(c+5)%11);pad(0,0);
     for(int i=0;i<6;i++)pad(0,-0.9f);pad(0,0);pad(0,0.9f);pad(0,0); // back where it was
     while(kb_col)pad(0x4);}
    pad(0,0);pad(0,-0.9f);assert(kb_col==10);pad(0,0);
    pad(0x2);assert(kb_row==0);pad(0x2);assert(kb_row==0); // no wrap up
    pad(0,0,0.9f);pad(0,0,0.9f);assert(kb_row==1);pad(0,0,0);pad(0,0,-0.9f);assert(kb_row==0);pad(0,0,0); // stick down is positive
    // Different key widths: from '#' (the 11th) down to the function row lands on Send (1.5 wide),
    // up again returns to the same column; from the 5th column, Space (3 wide).
    kb_row=1;kb_col=10;kb_x=key_center(1,10);
    pad(0x8);pad(0x8);pad(0x8);assert(kb_row==4&&kb_col==6&&ends(w(kb_hl)->path,"kb_hl_15.png")&&w(kb_hl)->r.x==86+108*9.5f&&w(kb_hl)->r.w==154);
    pad(0x2);assert(kb_row==3&&kb_col==10);
    kb_row=1;kb_col=4;kb_x=key_center(1,4);pad(0x8);pad(0x8);pad(0x8);
    assert(kb_row==4&&kb_col==2&&ends(w(kb_hl)->path,"kb_hl_3.png")&&w(kb_hl)->r.w==316&&w(kb_hl)->r.y==630+26+280);
    pad(0x1);assert(kb_col==1);pad(0x2);assert(kb_row==3&&kb_col==2); // from the @#: key (middle 2.25): the third column
    kb_row=4;kb_col=0;pad(0x1);assert(kb_col==6); // wraps along the function row
    kb_row=4;kb_col=0;kb_x=key_center(4,0);pad(0x2);assert(kb_row==3&&kb_col==0);
    pad(0x8);assert(kb_row==4&&kb_col==0);pad(0x8);assert(kb_row==4);
    // Typing letters and numbers; Shift is one-shot, twice is caps lock, a third time off.
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0;
    key(1,0);key(0,0);key(0,10);assert(!std::strcmp(kb_text,"q1@")&&shows("q1@"));
    pad(0x1000);assert(kb_shift==1&&ends(w(kb_pages)->path,"kb_upper.png"));
    key(1,1);key(1,2);assert(!std::strcmp(kb_text,"q1@We")&&kb_shift==0&&ends(w(kb_pages)->path,"kb_lower.png"));
    pad(0x1000);pad(0x1000);assert(kb_shift==2&&ends(w(kb_pages)->path,"kb_caps.png"));
    key(1,3);key(1,4);key(0,1);assert(!std::strcmp(kb_text,"q1@WeRT2")&&kb_shift==2); // digits stay digits
    key(4,0);assert(kb_shift==0&&ends(w(kb_pages)->path,"kb_lower.png")); // the Shift key too
    key(4,0);key(1,5);assert(!std::strcmp(kb_text,"q1@WeRT2Y"));
    // The symbols page and back; Shift does nothing there.
    key(4,1);assert(kb_page==1&&ends(w(kb_pages)->path,"kb_symbols.png"));
    pad(0x1000);assert(kb_shift==0);
    key(3,9);key(3,10);key(1,0);key(2,10);key(0,3);
    assert(!std::strcmp(kb_text,"q1@WeRT2Y\xe2\x82\xac\xc2\xa3!^4"));
    key(4,1);assert(kb_page==0&&ends(w(kb_pages)->path,"kb_lower.png"));
    // Backspace (Square) and the caret (L1/R1) move by whole characters.
    pad(0x10);pad(0x10);pad(0x10);assert(!std::strcmp(kb_text,"q1@WeRT2Y\xe2\x82\xac\xc2\xa3")&&kb_chars==11);
    pad(0x400);assert(kb_caret==int(std::strlen("q1@WeRT2Y\xe2\x82\xac"))); // over the pound sign (2 bytes)
    pad(0x400);assert(kb_caret==int(std::strlen("q1@WeRT2Y")));            // over the euro (3 bytes)
    pad(0x10);assert(!std::strcmp(kb_text,"q1@WeRT2\xe2\x82\xac\xc2\xa3"));  // erased the Y before it
    pad(0x800);assert(kb_caret==int(std::strlen("q1@WeRT2\xe2\x82\xac")));
    pad(0x800);assert(kb_caret==kb_len);pad(0x800);assert(kb_caret==kb_len); // stays at the end
    for(int i=0;i<20;i++)pad(0x400);assert(kb_caret==0);pad(0x10);assert(kb_len>0&&kb_chars==10); // and at the start
    pad(0x20);assert(!std::strcmp(kb_text," q1@WeRT2\xe2\x82\xac\xc2\xa3")&&kb_caret==1); // Triangle: a space at the caret
    key(1,0);assert(!std::strncmp(kb_text," qq1@",5));
    // Select the whole thing empty again by erasing.
    for(int i=0;i<40;i++)pad(0x800);for(int i=0;i<40;i++)pad(0x10);
    assert(kb_len==0&&kb_chars==0&&!std::strcmp(w(kb_input)->text,"Message #raid-night"));
    // 2000 characters at most, multi-byte ones included.
    for(int i=0;i<2005;i++)key(2,0);
    assert(kb_chars==2000&&kb_len==2000);
    for(int i=0;i<2005;i++)pad(0x10);
    assert(kb_len==0);
    kb_page=1;for(int i=0;i<2005;i++)key(3,9);
    kb_page=0;
    assert(kb_chars==2000&&kb_len==6000);
    // A long text: the field shows the part around the caret, with an ellipsis at the cut end.
    // No caret character in the text: a bar over it, after the measured text before the caret.
    assert(!std::strstr(w(kb_input)->text,"|")&&!std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&std::strlen(w(kb_input)->text)<400);
    assert(w(kb_bar)->r.x==kKbTextX+15.f*float(std::strlen(w(kb_input)->text))); // at the end
    for(int i=0;i<2000;i++)pad(0x400);
    assert(kb_caret==0&&std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&ends(w(kb_input)->text,"\xe2\x80\xa6")&&w(kb_bar)->r.x==kKbTextX);
    for(int i=0;i<1000;i++)pad(0x800);
    assert(!std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&ends(w(kb_input)->text,"\xe2\x80\xa6"));
    assert(w(kb_bar)->r.x>kKbTextX&&w(kb_bar)->r.x<kKbTextX+15.f*float(std::strlen(w(kb_input)->text)));
    assert(!std::strcmp(w(kb_measure)->text,"")||std::strlen(w(kb_measure)->text)<std::strlen(w(kb_input)->text));
    for(int i=0;i<2005;i++)pad(0x800);for(int i=0;i<2005;i++)pad(0x10);assert(kb_len==0);
    // Send with R2: the exact text goes to send_text; the keyboard closes and the draft is gone.
    const char* long_text="Hello w\xc3\xb6rld \xe2\x82\xac 5! This one is longer than the 48 bytes of a command, with \"quotes\" and \\ in it.";
    for(const char* c=long_text;*c;){int n;const unsigned cp=cp_at(long_text,int(c-long_text),&n);(void)cp;assert(n>0&&n<8);char one[8];std::memcpy(one,c,std::size_t(n));one[n]=0;kb_type(one);c+=n;}
    render_kb(b);
    sent_texts=0;pad(0x2000);
    assert(sent_texts==1&&!std::strcmp(sent_text,long_text)&&std::strlen(sent_text)>48);
    assert(!std::strcmp(sent_channel,"555")); // the chat it was opened on
    assert(!kb&&!w(kb_field)->visible&&!w(kb_input)->visible&&!w(kb_pages)->visible&&!w(kb_hl)->visible&&kb_len==0);
    assert(capturing&&w(dock)->visible);
    open_kb();assert(!std::strcmp(w(kb_input)->text,"Message #raid-night"));
    pad(0x2000);assert(sent_texts==1&&kb); // nothing typed: nothing sent, still open
    // Send through its key (Cross on Send) also works.
    key(1,0);key(4,6);assert(sent_texts==2&&!std::strcmp(sent_text,"q")&&!kb);
    // Circle closes the keyboard and keeps the draft; reopening shows it.
    open_kb();key(1,0);key(1,1);pad(0x40);
    assert(!kb&&!w(kb_field)->visible&&capturing&&w(dock)->visible&&kb_len==2);
    open_kb();assert(shows("qw"));
    // Options taps do nothing while typing; Cross with no key moves nothing else.
    pad(0x100);assert(kb&&!settings&&w(kb_field)->visible);
    // The gesture (holding Options) closes the keyboard with the panel; the draft stays.
    on_gesture(oui::Gesture::Chord,b);
    assert(!kb&&!capturing&&!w(kb_field)->visible&&!w(dock)->visible&&kb_len==2);
    on_gesture(oui::Gesture::Chord,b);open_kb();assert(shows("qw"));
    // The core quits: the keyboard goes with the panel.
    on_text("3|x|o|0||0||||||",b);
    assert(!kb&&!capturing&&!w(kb_field)->visible&&!w(kb_hl)->visible);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // No beat for 10 s: inert too.
    on_gesture(oui::Gesture::Chord,b);open_kb();
    on_tick(10000,b);on_tick(10000+60*10+1,b);
    assert(!kb&&!capturing&&!w(kb_field)->visible);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // The call ends while typing in a chat: the keyboard stays (it types in that chat, not the call).
    on_gesture(oui::Gesture::Chord,b);open_kb();
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    assert(kb&&w(kb_field)->visible&&capturing&&kb_len==2);
    pad(0x40);assert(!kb&&kb_len==2);
    on_gesture(oui::Gesture::Chord,b);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // In settings, Triangle opens help; Circle restores rows before leaving settings.
    on_gesture(oui::Gesture::Chord,b);
    assert(open&&page==0&&!settings&&!settings_help&&!kb);
    pad(kOptionsButton);
    assert(settings&&!settings_help&&tab==0&&row==0&&w(set_focus)->visible);
    assert(selected_help()&&shows("Help")&&w(hint_icon[2])->visible);
    pad(kTriangle);
    assert(open&&settings&&settings_help&&!kb&&!expanded);
    assert(shows("Microphone volume")&&!w(set_focus)->visible&&!w(set_bg[0])->visible);
    assert(!w(kb_field)->visible&&!w(hint_icon[2])->visible&&!w(hint_icon[3])->visible);
    pad(kCircle);
    assert(open&&settings&&!settings_help&&!kb&&tab==0&&row==0);
    assert(w(set_focus)->visible&&w(set_bg[0])->visible&&w(hint_icon[2])->visible);
    pad(kCircle);
    assert(open&&capturing&&page==0&&!settings&&!settings_help&&!kb&&w(tile[0])->visible);
    open_kb(); // Chat opens its keyboard; the draft is still "qw".
    assert(shows("qw"));pad(0x40);
    // Another chat than the call's (a mention's Open chat): Square goes back, its hint at the header's right.
    on_chat("H\tc\t556\t#other\tSomewhere\t\t0\t901\t1\n",b);page=1;render(b);
    assert(w(hint_icon[3])->visible&&!std::strcmp(w(hint_text[3])->text,"Chats")&&ends(w(hint_icon[3])->path,"glyph_square.png"));
    assert(w(hint_icon[3])->r.y==w(hint_icon[0])->r.y&&w(hint_icon[3])->r.x>w(hint_text[0])->r.x); // in the hint row, after Type
    for(int i=0;i<4;i++)for(int j=0;j<4;j++)if(i!=j) // the four hints do not overlap
        assert(w(hint_text[i])->r.x+w(hint_text[i])->r.w<=w(hint_icon[j])->r.x||w(hint_icon[j])->r.x+w(hint_icon[j])->r.w<=w(hint_icon[i])->r.x||w(hint_icon[j])->r.x<w(hint_icon[i])->r.x);
    assert(w(hint_text[1])->r.x+w(hint_text[1])->r.w<=kDockX+kDockW-37+1); // Close still inside the panel
    sent[0]=0;pad(0x10);assert(!std::strcmp(sent,"targets 0")&&picker&&w(hint_icon[3])->visible);pad(kCircle);assert(!picker&&open);
    on_chat("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\t2\n",b);assert(w(hint_icon[3])->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!kb&&!capturing);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);

    // ---- the tabs, Chat and Mentions ----
    const char* kCall="3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t";
    std::uint64_t frame=20000;
    on_tick(frame,b);on_text(kCall,b); // (a quiet stretch: the core's beat is stale after the long jump)
    auto step=[&](int n){frame+=std::uint64_t(n);on_tick(frame,b);on_text(kCall,b);};
    auto padx=[&](std::uint32_t d){on_pad(d,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);}; // a switch: its page shows after a frame, the highlight slides 8
    char feedbuf[9000];
    auto chat_feed=[&](const char* head,const char* body){std::snprintf(feedbuf,sizeof feedbuf,"%s%s",head,body);on_chat(feedbuf,b);};
    const char* kHead="H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n";
    const char* kConvo="M\t1\t11_ab\tMira\t6:14 PM\t0\tboss at 9, bring fire res\n"
                       "M\t2\t\tTheo\t6:15 PM\t0\twho has the key?\n"
                       "M\t3\t13_cd\tAna\t6:16 PM\t0\tme, omw\n"
                       "M\t4\t14_ef\tKenji\t6:17 PM\t1\tyou coming?\n"
                       "M\t5\t14_ef\tKenji\t6:18 PM\t0\twhere are you\n"
                       "M\t6\t\tMira\t6:19 PM\t0\tlast one\n";
    const char* kMentions="N\t901\t555\tNight Shift \xc2\xb7 #raid-night\t14_ef\tKenji\t2m\tyou coming?\n"
                          "N\t902\t777\tDirect message\t\tTheo\t14m\tcan you stream it later?\n"
                          "N\t903\t557\tSpeedrun Lab \xc2\xb7 #routes\t11_ab\tSam\t1h\tcheck this skip\n"
                          "N\t904\t558\tCo-op Club \xc2\xb7 #general\t\tNova\t3h\tgg last night\n"
                          "N\t905\t559\tCo-op Club \xc2\xb7 #general\t\tMiro\t5h\tolder one\n";
    auto strip_on=[&]{return w(tabs_bg)->visible&&w(page_word[0])->visible&&w(page_word[1])->visible&&w(page_word[2])->visible;};
    chat_feed(kHead,kConvo);
    // The tab strip is on the panel (not on the settings); the card and a closed panel show none of it.
    assert(!strip_on()&&!w(head_title)->visible);
    on_gesture(oui::Gesture::Chord,b);
    assert(strip_on()&&page==0&&shows("Call")&&shows("Chat")&&shows("Mentions")&&w(tab_on)->r.x==1347+3);
    // The timer: a fixed box as wide as its format's widest text (probe measured two frames on),
    // right-aligned, ending at the cards' edge; the seconds change nothing; both on one baseline.
    assert(w(title)->valign==1&&w(timer)->valign==1&&w(timer)->r.y==kTitleY+12&&w(title)->r.y==kTitleY);
    assert(!std::strcmp(w(timer_probe)->text,"8:88")&&w(timer)->r.x+w(timer)->r.w==kRowX+kRowW+7);
    for(int i=0;i<3;i++)on_tick(++frame,b); // the probe is read two frames after the panel opened
    assert(w(timer)->r.w==15*4+8&&w(oui::app::clock)->r.x==w(timer)->r.x-34); // 15 px a byte in this fake
    {const float tx=w(timer)->r.x,cx=w(oui::app::clock)->r.x,cy=w(oui::app::clock)->r.y;
     on_text("3|c|o|1||0|Raid Night|1:01|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
     assert(!std::strcmp(w(timer)->text,"1:01")&&w(timer)->r.x==tx&&w(oui::app::clock)->r.x==cx&&w(oui::app::clock)->r.y==cy);
     on_text("3|c|o|1||0|Raid Night|10:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b); // a new format
     assert(!std::strcmp(w(timer_probe)->text,"88:88"));
     for(int i=0;i<3;i++)on_tick(++frame,b);
     assert(w(timer)->r.w==15*5+8&&w(timer)->r.x+w(timer)->r.w==kRowX+kRowW+7&&w(oui::app::clock)->r.x<cx);
     assert(cy>kTitleY&&cy+26<kTitleY+12+kTitleH); // the clock inside the title line
     on_text(kCall,b);for(int i=0;i<3;i++)on_tick(++frame,b);assert(w(timer)->r.x==tx);}
    // A tab switch: the page's rows show a frame later; the highlight slides over 8 frames.
    on_pad(0x800,0,0,b);assert(page==1&&!w(head_title)->visible&&w(tab_on)->r.x==1347+3);
    {const float ry=w(rule)->r.y,mh=w(dock_mid)->r.h; // the panel is already the new page's size
     for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(w(rule)->r.y==ry&&w(dock_mid)->r.h==mh&&w(head_title)->visible);
     on_pad(0x400,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);on_pad(0x800,0,0,b);assert(!w(head_title)->visible);}
    on_tick(++frame,b);assert(!w(head_title)->visible&&w(tab_on)->r.x>1347+3&&w(tab_on)->r.x<1347+3+173);
    on_tick(++frame,b);assert(w(head_title)->visible);
    for(int i=0;i<6;i++)on_tick(++frame,b);assert(w(tab_on)->r.x==1347+3+173);
    on_pad(0x400,0,0,b);on_pad(0x800,0,0,b);assert(page==1&&!w(head_title)->visible); // fast: the last one shows
    for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(w(head_title)->visible&&w(tab_on)->r.x==1347+3+173);
    on_pad(0x400,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(page==0&&w(tile[0])->visible);
    assert(!w(head_title)->visible&&!w(mrow[0].bg)->visible&&w(tile[0])->visible&&shows("Raid Night"));
    // L1/R1 switch (wrapping); a held button's repeats do not.
    padx(0x800);assert(page==1&&w(tab_on)->r.x==1347+3+173&&w(head_title)->visible&&!w(tile[0])->visible&&!w(row_bg[0])->visible);
    step(40);padx(0x800);assert(page==2&&w(tab_on)->r.x==1347+3+346);
    step(40);padx(0x800);assert(page==0&&w(tile[0])->visible);
    step(40);padx(0x400);assert(page==2); // L1 from Call wraps to Mentions
    step(40);padx(0x400);assert(page==1);
    step(40);padx(0x400);step(0);assert(page==0);
    // Held R1: the press switches once; the engine's repeats (kPadRepeat) do not.
    step(40);padx(0x800);assert(page==1);
    for(int i=0;i<8;i++){step(4);padx(0x800|kPadRepeat);}
    assert(page==1);
    padx(0x800);assert(page==2); // quick new presses always switch (no gate)
    padx(0x800);assert(page==0);
    padx(0x8|kPadRepeat);assert(page==0&&focus==1);padx(0x2);assert(focus==0); // repeats still move the focus
    // Not while the settings are open: L1/R1 are the settings' tabs there.
    step(40);padx(0x100);assert(settings&&!strip_on());
    padx(0x800);assert(page==0&&tab==1);padx(0x40);assert(!settings&&page==0&&strip_on()&&tab==1);
    // Options on another page opens the settings too, and Circle comes back to it.
    step(40);padx(0x800);assert(page==1);padx(0x100);assert(settings&&!w(head_title)->visible&&!w(mrow[0].bg)->visible);
    padx(0x40);assert(!settings&&page==1&&w(head_title)->visible);
    step(40);padx(0x400);assert(page==0);

    // Chat: header, four messages (the newest at the bottom), @you on the one that mentions us.
    step(40);padx(0x800);assert(page==1);
    assert(!std::strcmp(w(head_title)->text,"#raid-night")&&!std::strcmp(w(head_sub)->text,"Night Shift"));
    assert(ends(w(head_icon)->path,"hash_icon.png")&&w(head_icon)->visible);
    assert(chat.n==6&&scroll==0);
    assert(!std::strcmp(w(mrow[0].name)->text,"Ana")&&!std::strcmp(w(mrow[3].name)->text,"Mira"));
    assert(!std::strcmp(w(mrow[2].name)->text,"Kenji")&&!std::strcmp(w(mrow[2].time)->text,"6:18 PM")&&!std::strcmp(w(mrow[2].text)->text,"where are you"));
    for(int i=0;i<kMsgRows;i++)assert(w(mrow[i].bg)->visible&&w(mrow[i].avatar)->visible&&w(mrow[i].name)->visible&&!w(mrow[i].loc)->visible&&w(mrow[i].chip)->visible==(i==1));
    assert(ends(w(mrow[0].avatar)->path,"/av/13_cd.png")&&ends(w(mrow[1].avatar)->path,"/av/14_ef.png")&&ends(w(mrow[3].avatar)->path,"avatar_none.png"));
    assert(w(men_focus)->visible&&!w(empty_text)->visible);
    assert(w(in_field)->visible&&!std::strcmp(w(in_text)->text,"Message #raid-night")&&w(in_kb)->visible);
    assert(!std::strcmp(w(hint_text[0])->text,"Type")&&!std::strcmp(w(hint_text[2])->text,"Tabs")&&!std::strcmp(w(hint_text[1])->text,"Close"));
    assert(ends(w(hint_icon[0])->path,"glyph_triangle.png")&&ends(w(hint_icon[2])->path,"chip_l1r1.png")&&w(hint_icon[3])->visible);
    assert(w(dock_end)->r.y+40==kInputY+30+kInputH+32+28+70&&w(rule)->r.y==kInputY+30+kInputH+32);
    // Scrolling: up shows older, down newer, never past the fetched ones.
    padx(0x2);padx(0x2);padx(0x2); // R20-18: select within newest page first
    padx(0x2);assert(scroll==1&&!std::strcmp(w(mrow[3].name)->text,"Kenji")&&!std::strcmp(w(mrow[0].name)->text,"Theo"));
    padx(0x2);assert(scroll==2&&!std::strcmp(w(mrow[0].name)->text,"Mira")&&!std::strcmp(w(mrow[0].text)->text,"boss at 9, bring fire res"));
    padx(0x2);assert(scroll==2);
    assert(!w(mrow[0].chip)->visible&&w(mrow[3].chip)->visible&&ends(w(mrow[3].bg)->path,"msg_row_me.png")&&ends(w(mrow[0].bg)->path,"msg_row.png"));
    assert(w(mrow[3].text)->r.x==1347+112+72&&w(mrow[1].text)->r.x==1347+112); // the chip's room
    // A new message arriving while scrolled keeps the view where it was; at the end it follows.
    chat_feed(kHead,(std::string(kConvo)+"M\t7\t\tTheo\t6:20 PM\t0\tnew one\n").c_str());
    assert(scroll==3&&!std::strcmp(w(mrow[0].name)->text,"Mira")&&chat.n==7);
    padx(kR2);assert(scroll==0&&!std::strcmp(w(mrow[3].text)->text,"new one"));
    padx(0x8);assert(scroll==0);
    // Only the Chat page reacts to the D-pad that way: the call page's tiles did not move.
    assert(focus==0);

    // A DM: the header is the person (their avatar), "Direct message" under it.
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t\n","M\t1\t\tTheo\t6:15 PM\t0\thi\n");
    assert(!std::strcmp(w(head_title)->text,"Theo")&&!std::strcmp(w(head_sub)->text,"Direct message")&&ends(w(head_icon)->path,"/av/14_ef.png"));
    assert(!std::strcmp(w(in_text)->text,"Message Theo")&&scroll==0); // another chat: the view starts at its end
    chat_feed("H\td\t777\tTheo\tDirect message\t\t0\t\n","M\t1\t\tTheo\t6:15 PM\t0\thi\n");
    assert(ends(w(head_icon)->path,"hash_icon.png")); // no picture yet

    // Empty states, short.
    chat_feed(kHead,"");
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"No messages yet")&&!w(mrow[0].bg)->visible&&w(in_field)->visible);
    chat_feed("H\t-\t\t\t\t\t0\t\n","");
    assert(!std::strcmp(w(head_title)->text,"No chat")&&!std::strcmp(w(head_sub)->text,"Open one in Dcord")&&!w(in_field)->visible&&!w(empty_text)->visible);
    assert(!w(hint_icon[0])->visible&&w(hint_icon[1])->visible&&w(hint_icon[2])->visible); // nothing to type in
    sent_texts=0;padx(0x20);assert(!kb);
    assert(w(dock_end)->r.y<400); // a short panel
    chat_feed(kHead,kConvo);

    // Triangle opens the keyboard for THIS chat; R2 sends to its channel.
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0; // (the draft of the tests before)
    padx(0x20);assert(kb&&w(kb_field)->visible&&!std::strcmp(w(kb_input)->text,"Message #raid-night")&&!std::strcmp(kb_channel,"555"));
    key(1,0);key(1,1);assert(!std::strcmp(kb_text,"qw"));
    sent_texts=0;kb_text[0]=0;kb_len=kb_chars=kb_caret=0;
    key(1,2);key(1,3);
    pad(0x2000);assert(sent_texts==1&&!std::strcmp(sent_text,"er")&&!std::strcmp(sent_channel,"555")&&!kb);
    // The call page has no keyboard (the Chat tab types in the call's chat).
    step(40);padx(0x400);assert(page==0);
    step(40);padx(0x20);assert(!kb);
    // A channel's chat while not in a call: the chat is sent to its channel, the call page cannot type.
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    assert(page==0);
    padx(0x20);assert(!kb);
    frame+=40;on_tick(frame,b);padx(0x800);assert(page==1&&w(in_field)->visible);
    padx(0x20);assert(kb&&!std::strcmp(kb_channel,"555"));
    key(1,0);pad(0x2000);assert(sent_texts==2&&!std::strcmp(sent_channel,"555")&&!kb);
    // The call ending does not close a chat's keyboard.
    on_text(kCall,b);padx(0x20);assert(kb);on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);assert(kb);pad(0x40);
    on_text(kCall,b);
    step(40);padx(0x400);assert(page==0);
    pad(0x40); // (the panel is on the call page; Circle closes it: it opens again below)
    assert(!open);on_gesture(oui::Gesture::Chord,b);

    // Mentions: rows (place, person, text, age), the first selected; the badge counts them.
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t3\t\n",std::string(kMentions).c_str());
    assert(chat.unseen==3&&page==0&&w(tab_badge)->visible&&!std::strcmp(w(tab_count)->text,"3")); // on Call: the badge shows
    step(40);padx(0x800);assert(page==1&&w(tab_badge)->visible); // and on Chat
    sent[0]=0;step(40);padx(0x800);step(0);
    assert(page==2&&!std::strcmp(sent,"seen")&&chat.unseen==0&&!w(tab_badge)->visible&&!w(tab_count)->visible);
    assert(w(mrow[0].loc)->visible&&!std::strcmp(w(mrow[0].loc)->text,"Night Shift \xc2\xb7 #raid-night")&&!std::strcmp(w(mrow[0].name)->text,"Kenji"));
    assert(!std::strcmp(w(mrow[0].time)->text,"2m")&&!std::strcmp(w(mrow[0].text)->text,"you coming?"));
    assert(!std::strcmp(w(mrow[1].loc)->text,"Direct message")&&!std::strcmp(w(mrow[1].name)->text,"Theo")&&!std::strcmp(w(mrow[3].time)->text,"3h"));
    assert(!w(mrow[0].chip)->visible&&!w(head_title)->visible&&!w(in_field)->visible&&!w(empty_text)->visible);
    assert(ends(w(mrow[0].bg)->path,"men_row.png")&&w(mrow[0].bg)->r.h==172&&w(mrow[1].bg)->r.y==124+182);
    assert(w(men_focus)->visible&&w(men_focus)->r.y==124);
    assert(!std::strcmp(w(hint_text[0])->text,"Read")&&ends(w(hint_icon[0])->path,"glyph_cross.png")&&!std::strcmp(w(hint_text[2])->text,"Tabs"));
    assert(w(rule)->r.y==124+182*3+172+32);
    // Up and down select (no wrap); only four rows show, the list follows the selection.
    padx(0x2);assert(men_sel==0);
    padx(0x8);assert(men_sel==1&&w(men_focus)->r.y==124+182);
    padx(0x8);padx(0x8);assert(men_sel==3&&w(men_focus)->r.y==124+182*3);
    padx(0x8);assert(men_sel==4&&men_top==1&&!std::strcmp(w(mrow[0].name)->text,"Theo")&&!std::strcmp(w(mrow[3].name)->text,"Miro")&&w(men_focus)->r.y==124+182*3);
    padx(0x8);assert(men_sel==4);
    padx(0x2);padx(0x2);padx(0x2);padx(0x2);assert(men_sel==0&&men_top==0);
    // A new feed keeps the selection on the same mention, even when it moved.
    padx(0x8);padx(0x8);assert(men_sel==2);
    chat_feed(kHead,(std::string("")+"N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n"+kMentions).c_str());
    assert(men_sel==3&&!std::strcmp(men_id,"903")&&!std::strcmp(w(mrow[0].name)->text,"Zed")&&!std::strcmp(w(mrow[0].time)->text,"now"));
    // A new mention while the tab is open is read at once (the core is told).
    sent[0]=0;
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t1\t1\t\n",(std::string("")+"N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n"+kMentions).c_str());
    assert(!std::strcmp(sent,"seen")&&chat.unseen==0);
    // R20-16: Cross reads, Triangle opens chat. The command names the channel and the message; the Chat tab waits for it.
    padx(0x2);padx(0x2);padx(0x2);assert(men_sel==0);
    padx(0x8);padx(0x8);assert(men_sel==2);
    sent[0]=0;padx(0x80);assert(men_reader&&!std::strcmp(sent,"read 902"));padx(kTriangle);
    assert(!std::strcmp(sent,"chat 777 902")&&page==1);
    assert(pend_chan[0]&&!std::strcmp(w(head_title)->text,"Theo")&&!std::strcmp(w(head_sub)->text,"Direct message")); // a DM: the person
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&!w(in_field)->visible&&!w(mrow[0].bg)->visible);
    sent_texts=0;padx(0x20);assert(!kb); // not while it loads
    const std::string men2=std::string("N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n")+kMentions; // (every feed carries the mentions)
    // It arrives: the chat is that channel's, the mentioned message in view (and marked).
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t902\n",("M\t900\t\tTheo\t5:00 PM\t0\tfirst\nM\t901\t\tYou\t5:01 PM\t0\tmine\nM\t902\t\tTheo\t5:02 PM\t1\tcan you stream it later?\nM\t903\t\tTheo\t5:03 PM\t0\tafter\n"+men2).c_str());
    assert(!pend_chan[0]&&!w(empty_text)->visible&&w(in_field)->visible&&!std::strcmp(w(head_title)->text,"Theo"));
    assert(w(mrow[2].chip)->visible&&!std::strcmp(w(mrow[2].text)->text,"can you stream it later?"));
    // The choice holds: another feed of the same chat keeps it; the same focus does not scroll again.
    padx(0x2);assert(scroll==0); // four messages: nothing to scroll
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t902\n",("M\t900\t\tTheo\t5:00 PM\t0\tfirst\nM\t901\t\tYou\t5:01 PM\t0\tmine\nM\t902\t\tTheo\t5:02 PM\t1\tcan you stream it later?\nM\t903\t\tTheo\t5:03 PM\t0\tafter\n"+men2).c_str());
    assert(scroll==0);
    // Back to Mentions and open a channel one whose messages are many: the mentioned one is third of four.
    step(40);padx(0x400);assert(page==0);step(40);padx(0x400);assert(page==2);
    assert(men_sel==2);
    {std::string many="";for(int i=1;i<=20;i++){char one[96];std::snprintf(one,sizeof one,"M\t%d\t\tP%d\t5:%02d PM\t0\tmessage %d\n",100+i,i,i,i);many+=one;}
     sent[0]=0;padx(0x2);assert(men_sel==1);padx(0x80);padx(kTriangle);assert(!std::strcmp(sent,"chat 555 901")&&pend_chan[0]);
     chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t110\n",(many+men2).c_str());
     // the focus message (110, index 9) with one after it below: the last row is index 10
     assert(scroll==9&&!std::strcmp(w(mrow[3].text)->text,"message 11")&&!std::strcmp(w(mrow[2].text)->text,"message 10"));
     padx(0x2);assert(scroll==9&&msg_sel==8);
     chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t110\n",(many+men2).c_str());assert(scroll==9&&msg_sel==8);} // the same focus does not pull it back
    // A slow Open chat must never enable compose against the previous channel.
    step(40);padx(0x400);step(40);padx(0x400);assert(page==2);padx(0x80);padx(kTriangle);assert(pend_chan[0]&&page==1);
    chat_feed("H\tc\t556\t#other\tSomewhere\t\t0\t\n",men2.c_str()); // the core still has another chat
    assert(!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&!std::strcmp(w(head_title)->text,"#raid-night"));
    step(60*4+1);assert(pend_chan[0]&&loading()&&!w(in_field)->visible);
    padx(0x20);assert(!kb); // timeout cannot send to #other
    padx(0x10);assert(picker&&!std::strcmp(sent,"targets 0"));padx(kCircle);pend_chan[0]=0;render(b);
    // An oversized command is not sent (cmd.bin holds 47 bytes).
    padx(0x400);step(40);padx(0x400);
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n","N\t12345678901234567890123\t12345678901234567890123\tX\t\tA\t1m\tt\n");
    padx(0x80);sent[0]=0;padx(kTriangle);assert(!sent[0]&&page==2&&men_reader);padx(kCircle);
    // No mentions.
    chat_feed(kHead,"");
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"No mentions")&&!w(mrow[0].bg)->visible&&!w(men_focus)->visible);
    assert(!w(hint_icon[0])->visible&&w(hint_icon[1])->visible);
    sent[0]=0;padx(0x80);padx(0x8);assert(!sent[0]);
    // The badge's top: 9+.
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t12\t\n","");
    assert(!w(tab_badge)->visible); // read as it comes in, on the tab
    step(40);padx(0x400);assert(page==1);chat.unseen=12;render(b);assert(w(tab_badge)->visible&&!std::strcmp(w(tab_count)->text,"9+"));

    // A feed that is not one, or is damaged, changes nothing and breaks nothing.
    step(40);padx(0x800);step(40);padx(0x400);
    chat_feed(kHead,kConvo);
    const int was=chat.n;
    on_chat(nullptr,b);on_chat("",b);on_chat("M\t1\ta\tb\tc\t0\ttext\n",b);on_chat("3|c|o|1||0|Raid Night",b);on_chat("H",b);on_chat("Hx\t1",b);
    assert(chat.n==was&&!std::strcmp(chat.title,"#raid-night"));
    on_chat("H\tz\t\n",b);assert(chat.kind=='-'&&chat.n==0); // a header alone: an unknown kind is no chat
    on_chat("H\tc\t5\tT\tS\ti\tnot a number\tf\nM\n\n\tM\t\nM\tonly id\nX\t1\t2\nN\n",b);assert(chat.kind=='c'&&chat.unseen==0&&chat.n==1&&!std::strcmp(chat.msgs[0].id,"only id"));
    {std::string many="H\tc\t5\tT\tS\ti\t0\t\n";for(int i=0;i<40;i++)many+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\ttext\n";
     for(int i=0;i<30;i++)many+="N\t"+std::to_string(i)+"\t5\tp\ta\tn\t1m\ttext\n";
     std::vector<char> big(many.begin(),many.end());big.push_back(0);on_chat(big.data(),b);
     assert(chat.n==kMsgMax&&chat.nmen==kMenMax);}
    {std::string wide="H\tc\t"+std::string(100,'7')+"\t"+std::string(200,'T')+"\t"+std::string(100,'S')+"\t"+std::string(100,'I')+"\t5\t"+std::string(50,'F')+"\nM\t"+std::string(100,'1')+"\t\t"+std::string(150,'n')+"\t"+std::string(150,'t')+"\t1\t"+std::string(2000,'x')+"\n";
     on_chat(wide.c_str(),b);
     assert(std::strlen(chat.chan)<24&&std::strlen(chat.title)<72&&chat.unseen==5&&chat.n==1&&std::strlen(chat.msgs[0].text)<140);
     assert(std::strlen(chat.msgs[0].id)<24&&std::strlen(chat.msgs[0].name)<40&&std::strlen(chat.msgs[0].time)<12);}
    {std::string wide="H\tc\t"+std::string(3000,'7')+"\t5\n";on_chat(wide.c_str(),b); // a header longer than a line: cut, kept
     assert(chat.kind=='c'&&std::strlen(chat.chan)<24&&chat.unseen==0);}
    {std::string wide="H\tc\t1\tT\tS\ti\t0\t\n";for(int i=0;i<30;i++)wide+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\t"+std::string(300,'y')+"\n";
     on_chat(wide.c_str(),b);assert(chat.n==kMsgMax&&std::strlen(chat.msgs[0].text)<140);}
    {std::string wide="H\tc\t1\tT\tS\ti\t0\t\n";for(int i=0;i<10;i++)wide+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\t\xf0\x9f\x98\x80 \xe2\x82\xac\xc3\xa9\n";
     on_chat(wide.c_str(),b);step(40);padx(0x800);assert(page==2);step(40);padx(0x400);}
    on_chat("H\t-\t\t\t\t\t0\t\n",b);

    // The core quits: everything closes, the keyboard too, wherever it was.
    on_text(kCall,b);
    chat_feed(kHead,kConvo);
    padx(0x20);assert(page==1&&kb&&capturing);
    on_text("3|x|o|0||0||||||",b);
    assert(!kb&&!capturing&&!w(dock)->visible&&!w(kb_field)->visible&&!strip_on()&&!w(head_title)->visible&&!w(mrow[0].bg)->visible&&
           !w(men_focus)->visible&&!w(in_field)->visible&&!w(tab_badge)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing&&!w(dock)->visible);
    // Not beating for ten seconds: inert too, from the Mentions tab.
    on_text(kCall,b);
    chat_feed(kHead,kMentions);
    on_gesture(oui::Gesture::Chord,b);assert(page==0);step(40);padx(0x400);assert(page==2&&w(men_focus)->visible);
    on_tick(frame+1000,b);
    assert(!capturing&&!w(dock)->visible&&!strip_on()&&!w(men_focus)->visible&&!w(mrow[0].bg)->visible);
    on_text(kCall,b);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // Not ours: ignored.
    on_text("1|c|o|1||Raid Night|",b);on_text("",b);on_text(nullptr,b);
    assert(!w(card)->visible&&!w(dock)->visible);
    State s;
    assert(parse("3|c|o|1||0|Big|||||a~~A~t,b~~B~t,c~~C~-,d~~D~-,e~~E~-,f~~F~-,g~~G~-,h~~H~-,i~~I~-",s)&&s.count==8);
    // New settings append to the wire format. Older lines keep both TR defaults.
    assert(parse("3|c|o|0|12:34|12|Raid Night|||0.5.5.0.0.3.1.1.1.0.0|0~~|",s));
    assert(s.set[kPillCorner]==1&&s.set[kCardCorner]==1);
    assert(parse("3|c|o|1||||||0.5.5.1.0.3.1.1.1.0.0.2.3|0~~|",s));
    assert(s.set[kPillCorner]==2&&s.set[kCardCorner]==3);
    assert(s.set[kOpenMode]==0&&s.set[kOpenCombo]==0);
    assert(parse("3|c|o|1||||||0.5.5.1.0.12.1.2.1.4.1.2.3.10.1.65535|0~~|",s));
    assert(s.set[5]==12&&s.set[kHeadsetVolume]==10&&s.set[kOpenMode]==1&&s.set[kOpenCombo]==65535);
    char combo_names[256];oui::combo_text(0x4c0,combo_names,sizeof combo_names);
    assert(!std::strcmp(combo_names,"Circle + Cross + L1"));
    oui::combo_text(kTouchpad|0x200,combo_names,sizeof combo_names);
    assert(!std::strcmp(combo_names,"Touchpad + button 0x200"));
    // Recorder uses monotonic milliseconds, not frame count; all bits stay held.
    oui::ButtonRecorder r;
    assert(!r.poll(kCross,1000)&&!r.armed);assert(!r.poll(0,1001)&&r.armed);
    assert(!r.poll(kL1,1100)&&!r.poll(kL1,5000)); // one bit cannot save
    assert(!r.poll(kL1|kR1,5100)&&!r.poll(kL1|kR1,7099));
    assert(r.poll(kL1|kR1,7100)==int(kL1|kR1));
    r=oui::ButtonRecorder{};r.poll(0,0);
    r.poll(kL1|kR1,100);assert(!r.poll(kL1|kR1|kCircle,2000)); // adding resets timer
    assert(!r.poll(kL1|kR1|kCircle,3999));
    assert(r.poll(kL1|kR1|kCircle,4000)==int(kL1|kR1|kCircle)); // Circle in combo saves
    r=oui::ButtonRecorder{};r.poll(0,0);r.poll(kL1|kR1,100);
    r.poll(kL1,1500);assert(!r.poll(kL1|kR1,1600)&&!r.poll(kL1|kR1,3599));
    assert(r.poll(kL1|kR1,3600)==int(kL1|kR1)); // releasing resets timer
    r=oui::ButtonRecorder{};r.poll(0,0);r.poll(kCircle,100);
    assert(!r.poll(kCircle,2099)&&r.poll(kCircle,2100)==-1);
    r=oui::ButtonRecorder{};r.poll(0,0);
    assert(!r.poll(kTouchpad|kCircle,100)&&r.poll(kTouchpad|kCircle,2100)==int(kTouchpad|kCircle)); // Touchpad fits
    r=oui::ButtonRecorder{};r.poll(0,0);
    assert(!r.poll(0x100000u|kCircle,100)&&!r.poll(0x100000u|kCircle,5000)); // beyond 20 bits: never truncated
    auto live_feed=[&](int mode,int glance,int pc,int cc,const char* people,const char* duration="12:34",int viewers=12,char me='o'){
        char line[1024];
        std::snprintf(line,sizeof line,"3|c|%c|%d|%s|%d|Raid Night|||0.5.5.%d.0.3.1.1.1.0.0.%d.%d|0~~|%s",
                      me,glance,duration,viewers,mode,pc,cc,people);
        on_text(line,b);
        while(pump_io())poll_live_io(b);
    };
    // Card Off never suppresses live status, even with talkers.
    live_feed(0,0,1,1,"11~~Mira~t");
    assert(w(live_background)->visible&&!w(card)->visible&&!w(talk_name[0])->visible);
    // Mode 1 + live + nobody talking: pill only. Even mode 2 cannot show an empty card.
    live_feed(1,0,1,1,"11~~Mira~-");assert(w(live_background)->visible&&!w(card)->visible);
    live_feed(2,1,1,1,"");assert(w(live_background)->visible&&!w(card)->visible);
    // Always: the call's people even when nobody talks; ring and bars only on talkers.
    live_feed(2,1,1,1,"11~~Mira~-,12~~Kenji~m");
    assert(w(card)->visible&&shows("Mira")&&shows("Kenji")&&!w(talk_ring[0])->visible&&!w(talk_bars[1])->visible);
    live_feed(2,1,1,1,"12~~Kenji~t,11~~Mira~-");
    assert(w(card)->visible&&w(talk_ring[0])->visible&&w(talk_bars[0])->visible&&!w(talk_ring[1])->visible);
    live_feed(1,1,1,1,"11~~Mira~-");assert(!w(card)->visible); // defensive: stale glance bit
    // All corner pairs: flush pill, independent card insets, shared 14 px gap.
    for(int pc=0;pc<4;pc++)for(int cc=0;cc<4;cc++){
        live_feed(1,1,pc,cc,"11~~Mira~t,12~~Kenji~t");
        assert(w(live_background)->visible&&w(card)->visible&&w(card)->r.h==148);
        assert(w(live_background)->r.y==(pc<2?0:1080-pill::get(pill::Height)));
        if(pc%2)assert(w(live_background)->r.x+w(live_background)->r.w==1920);
        else assert(w(live_background)->r.x==0);
        const auto layout=pill::layout(pc,0,0,live_time_w,live_count_w);
        char suffix[64];std::snprintf(suffix,sizeof suffix,"_%d_%d.png",pc,int(layout.background.w*2));
        assert(ends(w(live_background)->path,suffix));
        const auto shape=pill::shape(layout.background.w,layout.divider_x,pc);
        assert(shape.radius[pc]==6&&shape.radius[pc^3]==shape.h/2); // shared clamp, raw inner=16
        assert(w(live_icon)->r.x==layout.live.x&&w(live_time)->r.y==layout.time.y);
        assert(w(live_eye)->r.x==layout.eye.x&&w(live_count)->r.x==layout.count.x&&w(live_mic)->r.x==layout.mic.x);
        const float inset=pc==cc?pill::get(pill::Height)+14:34;
        assert(w(card)->r.x==(cc%2?1574:31));
        assert(w(card)->r.y==(cc<2?inset:1080-inset-148));
    }
    // Bottom card grows upward; live ending restores the ordinary bottom inset.
    live_feed(1,1,3,3,"11~~Mira~t");const float bottom=w(card)->r.y+w(card)->r.h;
    live_feed(1,1,3,3,"11~~Mira~t,12~~Kenji~t,13~~Ana~t");
    assert(w(card)->r.h==208&&w(card)->r.y+w(card)->r.h==bottom);
    live_feed(1,1,3,3,"11~~Mira~t","",0);
    assert(!w(live_background)->visible&&w(card)->r.y==1080-34-88);
    // Mic state: normal white mic; muted and deafened both use the red slash.
    live_feed(1,1,1,1,"11~~Mira~t");assert(ends(w(live_mic)->path,"/mic.png"));
    live_feed(1,1,1,1,"11~~Mira~t","12:34",12,'m');assert(ends(w(live_mic)->path,"mic_off.png"));
    live_feed(1,1,1,1,"11~~Mira~t","12:34",12,'d');assert(ends(w(live_mic)->path,"mic_off.png"));
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    const float short_width=live_time_w,short_viewers=live_count_w;
    live_feed(1,1,1,1,"11~~Mira~t","1:02:45",128);
    assert(shows("1:02:45")&&shows("128"));
    assert(w(live_count)->r.x+w(live_count)->r.w<pill::layout(live_time_w,live_count_w).divider.x);
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    while(pump_io())poll_live_io(b);
    assert(live_time_w==105.5f&&live_count_w==45.5f&&live_time_w>short_width&&live_count_w>short_viewers); // shared lab measurement slack
    assert(w(live_background)->r.x+w(live_background)->r.w==1920);
    live_feed(1,1,1,1,"11~~Mira~t","1:02:46",129);
    assert(live_probe_wait==0&&live_time_w==105.5f); // stable format: no width jitter
    assert(w(live_time)->size==14&&w(live_time)->weight==1&&w(live_time)->align==1&&w(live_time)->valign==2);
    assert(w(live_count)->r.y==2.5f&&w(live_eye)->r.w==21.5f&&w(live_mic)->r.w==21.5f);
    assert(w(live_mic)->tint.r==1&&w(live_mic)->tint.g==1&&w(live_mic)->tint.b==1);
    live_feed(1,1,1,1,"11~~Mira~t","1:02:46",129,'m');
    assert(w(live_mic)->tint.r==237.f/255&&w(live_mic)->tint.g==60.f/255&&w(live_mic)->tint.b==69.f/255);
    char cached[200];std::snprintf(cached,sizeof cached,"%s",live_image_path);
    struct stat before{},after{};assert(stat(cached,&before)==0);
    const float fixed_width=w(live_background)->r.w;
    for(int i=0;i<20;i++){
        char duration[20];std::snprintf(duration,sizeof duration,"1:02:%02d",i);
        live_feed(0,0,1,1,"",duration,100+i);
        on_tick(frame_now+1,b);
        assert(live_probe_wait==0&&w(live_background)->r.w==fixed_width&&!std::strcmp(cached,live_image_path));
        assert(w(live_time)->visible&&w(live_icon)->visible&&!w(card)->visible);
    }
    assert(stat(cached,&after)==0&&before.st_ino==after.st_ino&&before.st_mtime==after.st_mtime);
    // Corner switch then return must reuse the original PNG without rewriting it.
    live_feed(0,0,0,1,"","1:02:45",128);live_feed(0,0,1,1,"","1:02:45",128);
    assert(stat(cached,&after)==0&&before.st_ino==after.st_ino&&before.st_mtime==after.st_mtime);
    live_feed(0,0,1,1,"","12:34",1);
    assert(w(live_count)->visible&&!std::strcmp(w(live_count)->text,"1"));
    // The shared rasterizer also rejects invalid geometry without hiding native content.
    pill::parameters[pill::RenderScale].value=0;
    live_feed(0,0,3,1,"","1:02:45",9999);
    assert(!live_background_ready&&!w(live_background)->visible&&shows("1:02:45")&&shows("9999"));
    assert(w(live_icon)->visible&&w(live_eye)->visible&&w(live_mic)->visible);
    pill::set(pill::RenderScale,2);
    live_feed(0,0,2,1,"","1:02:45",9999);assert(live_background_ready&&w(live_background)->visible);
    on_text("3|x|o|0|1:02:46|129||||||",b);assert(!w(live_background)->visible&&!w(card)->visible);
    // An unwritable cache (a regular file in place of the directory) never breaks build
    // or native pill content. No console path is used by this test.
    touch("blocked");
    std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s/blocked",temp_dir);
    reset();used=0;
    st.state='c';st.me='d';st.set[3]=0;st.viewers=1;std::snprintf(st.live,sizeof st.live,"12:34");
    assert(build(b)); // Includes an attempted raster write while constructing the live scene.
    live_feed(0,0,1,1,"","12:34",1,'d');
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    assert(!live_background_ready&&!w(live_background)->visible);
    assert(shows("12:34")&&shows("1")&&w(live_icon)->visible&&w(live_eye)->visible&&w(live_mic)->visible);
    assert(ends(w(live_mic)->path,"mic_off.png")&&w(live_mic)->tint.g==60.f/255);
    // Full recording UI: navigation/gestures suppressed, release gate, ordered saves.
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0|0~~|",b);
    if(!open)on_gesture(oui::Gesture::Chord,b);
    on_pad(kOptionsButton,0,0,b);assert(settings);
    on_pad(kR1,0,0,b);on_pad(kR1,0,0,b);assert(tab==2);
    on_pad(kDown,0,0,b);
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording&&recorder_active);
    assert(shows("Hold 2 or more buttons for 2 seconds."));
    on_gesture(oui::Gesture::Chord,b);on_pad(kOptionsButton|kCircle|kR1,0,0,b);
    assert(open&&settings&&tab==2&&row==1);
    on_tick(frame_now+1,b);assert(!recorder.armed);
    fake_held=0;on_tick(frame_now+1,b);assert(recorder.armed);
    fake_held=kCircle|kL1;fake_now=200000;on_tick(frame_now+1,b);
    fake_now=201999;on_tick(frame_now+1,b);assert(recording);
    fake_now=202000;on_tick(frame_now+1,b);
    assert(!recording&&record_release&&combo_save==1&&recorder_active);
    assert(!std::strcmp(sent,"set overlay_combo 1088"));
    const auto before_save=std::string(sent);
    on_tick(frame_now+1,b);assert(before_save==sent); // no second write before mask echo
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.1088|0~~|",b);
    assert(combo_save==2);on_tick(frame_now+1,b);assert(!std::strcmp(sent,"set overlay_open 1"));
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.1.1088|0~~|",b);
    assert(!combo_save&&configured_mask==1088&&shows("Buttons saved"));
    fake_held=0;on_tick(frame_now+1,b);assert(!record_release&&!recorder_active);
    // Circle alone cancels without changing either preference or writing a command.
    fake_held=kCross;on_pad(kCross,0,0,b);fake_held=0;on_tick(frame_now+1,b);
    fake_held=kCircle;fake_now=210000;on_tick(frame_now+1,b);
    const auto before_cancel=std::string(sent);
    fake_now=212000;on_tick(frame_now+1,b);
    assert(!recording&&!combo_save&&before_cancel==sent&&shows("Recording cancelled"));
    fake_held=0;on_tick(frame_now+1,b);
    // Idle closure cancels an armed recording before it can finish or save.
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording);
    fake_held=0;on_tick(frame_now+1,b);assert(recorder.armed);
    fake_held=kCross|0x4000;fake_now=220000;on_tick(frame_now+1,b);
    assert(recorder.timing&&recorder.combo==fake_held);
    const auto before_idle=std::string(sent);
    on_gesture(oui::Gesture::Chord,b);assert(open&&recording); // user gesture ignored
    fake_now=250001;capturing=false; // watchdog has already returned game focus
    on_gesture(oui::Gesture::ForcedClose,b);
    assert(!open&&!capturing&&!recording&&!record_release&&!recorder_active);
    assert(!recorder.armed&&!recorder.timing&&!recorder.combo&&!recorder.since);
    assert(!combo_save&&!recorded_combo&&!combo_next&&!combo_deadline);
    on_tick(frame_now+1,b);assert(before_idle==sent);
    on_gesture(oui::Gesture::ForcedClose,b);assert(!open&&!capturing); // never reopens
    // The post-recording release gate also blocks user gestures, but not idle close.
    open=true;capturing=true;record_release=true;recorder_active=true;
    combo_save=1;recorded_combo=int(kCross|0x4000);combo_next=frame_now+60;
    on_gesture(oui::Gesture::Chord,b);assert(open&&record_release);
    on_gesture(oui::Gesture::ForcedClose,b);
    assert(!open&&!capturing&&!record_release&&!recorder_active&&!combo_save);
    on_tick(frame_now+1,b);assert(before_idle==sent);
    fake_held=0;on_gesture(oui::Gesture::Chord,b);assert(open&&capturing);
    on_pad(kOptionsButton,0,0,b);assert(settings);
    tab=2;row=1;
    // Core disappearance always releases game capture, even during recording.
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording);
    on_text("3|x|o|0||0|||||0~~|",b);assert(!recording&&!recorder_active&&!capturing);

    // ---- Wave 3 regressions: R9-15, R9-19, R9-10, R9-11, R9-17, R9-18, R9-31 ----
    // R9-15: on_text()/render() queues LIVE pill PNG generation without writing on the UI thread.
    {
        char async_dir[128];
        std::snprintf(async_dir,sizeof async_dir,"%s/async_pill",temp_dir);
        std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s",async_dir);
        reset();used=0;assert(build(b));
        on_text("3|c|o|0|4:56|7|Raid Night|||0.5.5.0.0.3.1.1.1.0.0.0.1|0~~|",b);
        // Before worker pump_io(), no directory or PNG has been created synchronously.
        struct stat st_dir{};
        assert(!live_background_ready&&!w(live_background)->visible&&stat(async_dir,&st_dir)!=0);
        // Worker thread executes raster I/O, then UI on_tick publishes the asset.
        assert(pump_io());
        assert(!live_background_ready); // still not published until UI tick
        on_tick(frame_now+1,b);
        assert(live_background_ready&&w(live_background)->visible&&live_image_path[0]);
        assert(stat(live_image_path,&st_dir)==0&&S_ISREG(st_dir.st_mode));
        assert(unlink(live_image_path)==0&&rmdir(async_dir)==0);
    }
    // R9-19 & R9-10: per-channel drafts never leak across channels; failed send_text keeps draft/kb open.
    {
        reset();used=0;assert(build(b));
        on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        on_chat("H\tc\t111\t#alpha\tGuild\t\t0\t\t1\n",b);
        on_gesture(oui::Gesture::Chord,b);assert(open);
        on_pad(kR1,0,0,b);assert(page==1); // Chat tab
        on_pad(kTriangle,0,0,b);assert(kb&&!std::strcmp(kb_channel,"111"));
        kb_type("secret alpha");render_kb(b);
        on_pad(kCircle,0,0,b);assert(!kb&&!std::strcmp(kb_text,"secret alpha"));
        // Switch to channel 222: opening keyboard must NOT carry over channel 111's draft.
        on_chat("H\tc\t222\t#beta\tGuild\t\t0\t\t2\n",b);
        on_pad(kTriangle,0,0,b);assert(kb&&!std::strcmp(kb_channel,"222"));
        assert(kb_len==0&&kb_text[0]==0);
        kb_type("hello beta");
        // R9-10: failed send_text must preserve draft and keep keyboard open.
        fail_send_text=true;sent_texts=0;
        on_pad(kR2,0,0,b);
        assert(kb&&kb_len==10&&!std::strcmp(kb_text,"hello beta")&&sent_texts==0);
        fail_send_text=false;
        // Close keyboard on beta (keeps beta draft), return to alpha: alpha draft restored.
        on_pad(kCircle,0,0,b);assert(!kb);
        on_chat("H\tc\t111\t#alpha\tGuild\t\t0\t\t3\n",b);
        on_pad(kTriangle,0,0,b);assert(kb&&!std::strcmp(kb_channel,"111")&&!std::strcmp(kb_text,"secret alpha"));
        // Send alpha: succeeds, clears alpha draft; returning to beta still has beta draft.
        on_pad(kR2,0,0,b);
        assert(!kb&&sent_texts==1&&!std::strcmp(sent_channel,"111")&&!std::strcmp(sent_text,"secret alpha"));
        on_chat("H\tc\t222\t#beta\tGuild\t\t0\t\t4\n",b);
        on_pad(kTriangle,0,0,b);assert(kb&&!std::strcmp(kb_channel,"222")&&!std::strcmp(kb_text,"hello beta"));
    }
    // Account switches erase active compose state and all saved channel drafts.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_chat("H\tc\t111\t#alpha\tGuild\t\t0\t\t1\nA\t1\n",b);
        oui::app::open_kb("111","#alpha",b);kb_type("private draft");kb_save_draft(kb_channel);
        assert(kb&&kb_len&&kb_draft_clock);
        on_chat("H\tc\t111\t#alpha\tGuild\t\t0\t\t2\nA\t2\n",b);
        assert(!kb&&!kb_text[0]&&!kb_len&&!kb_chars&&!kb_caret&&!kb_channel[0]&&!kb_title[0]&&!kb_draft_clock);
        for(const KbDraft& d:kb_drafts)assert(!d.channel[0]);
        oui::app::open_kb("111","#alpha",b);assert(!kb_text[0]&&!kb_len);
    }
    // R20-16: full reader, clamp, collapse, refresh/reorder and removal.
    {
        reset();used=0;assert(build(b));
        on_text("3|c|o|1||0|Call||||||",b);on_gesture(oui::Gesture::Chord,b);
        std::string full;for(int i=0;i<100;i++)full+="wide words and UTF-8 \xc3\xa9 ";
        const std::string mentions="N\t901\t555\tServer #chat\t\tName\t1m\tshort row\n";
        const std::string body=mentions+"B\t901\t"+full+"\n";
        on_chat((std::string("H\tc\t555\t#chat\tServer\t\t0\t\n")+body).c_str(),b);
        set_page(2,b);for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        on_pad(kCross,0,0,b);assert(men_reader&&page==2&&open);
        assert(w(reader_line[0])->visible&&!w(mrow[0].text)->visible&&w(mrow[0].bg)->r.h==326);
        assert(reader_lines>5&&reader_scroll==0);
        on_pad(kDown,0,0,b);assert(reader_scroll==1);
        for(int i=0;i<500;i++)on_pad(kDown,0,0,b);
        assert(reader_scroll==reader_lines-5);
        on_chat((std::string("H\tc\t555\t#chat\tServer\t\t0\t\nN\t902\t555\tOther\t\tOther\tnow\tnew\n")+body).c_str(),b);
        assert(men_reader&&men_sel==1&&reader_scroll==reader_lines-5);
        on_pad(kCircle,0,0,b);assert(!men_reader&&open&&w(mrow[men_sel-men_top].bg)->r.h==kMenH);
        on_pad(kCross,0,0,b);assert(men_reader);
        on_chat("H\t-\t\t\t\t\t0\t\n",b);assert(!men_reader);
    }
    // R20-17: bounded parser, loading, paging, empty result, failed send and exact target.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        on_pad(kSquare,0,0,b);assert(picker&&picker_wait&&!std::strcmp(sent,"targets 0"));
        on_chat("H\t-\t\t\t\t\t0\t\nP\t0\t6\t1\nT\t11\t#general\tServer\t0\nT\t20\tTheo\tDirect message\t0\nT\t30\t#news\tRead only - Server\t1\n",b);
        assert(picker&&!picker_wait&&chat.ntargets==3&&w(men_focus)->visible);
        on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);
        sent[0]=0;on_pad(kCross,0,0,b);assert(picker&&!sent[0]&&!w(hint_icon[0])->visible);
        on_pad(kUp,0,0,b);assert(target_sel==1);
        fail_send=true;on_pad(kCross,0,0,b);assert(picker&&!pend_chan[0]);fail_send=false;
        on_pad(kCross,0,0,b);assert(!picker&&!std::strcmp(sent,"target 20")&&!std::strcmp(pend_chan,"20")&&loading());
        on_chat("H\td\t20\tTheo\tDirect message\t\t0\t\n",b);assert(!loading()&&chat_ready());
        on_pad(kSquare,0,0,b);
        on_chat("H\td\t20\tTheo\tDirect message\t\t0\t\nP\t0\t6\t2\nT\t11\t#general\tServer\t0\n",b);
        on_pad(kCircle,0,0,b);on_pad(kSquare,0,0,b);assert(picker_wait);
        sent[0]=0;on_pad(kCross,0,0,b);assert(picker_wait&&!sent[0]);
        on_chat("H\td\t20\tTheo\tDirect message\t\t0\t\nP\t0\t6\t2\nT\t11\t#general\tServer\t0\n",b);
        assert(picker_wait); // unchanged page cannot acknowledge refresh
        on_chat("H\td\t20\tTheo\tDirect message\t\t0\t\nP\t0\t6\t3\nT\t11\t#general\tServer\t0\n",b);
        on_pad(kRight,0,0,b);assert(picker_wait&&!std::strcmp(sent,"targets 4"));
        on_chat("H\td\t20\tTheo\tDirect message\t\t0\t\nP\t4\t6\t4\nT\t21\tCrew\tDirect message\t0\n",b);
        assert(!picker_wait&&chat.target_offset==4);
        on_pad(kLeft,0,0,b);assert(picker_wait&&!std::strcmp(sent,"targets 0"));
        on_chat("H\t-\t\t\t\t\t0\t\nP\t0\t0\t5\n",b);
        assert(!picker_wait&&shows("No chats available"));
        on_pad(kCircle,0,0,b);assert(!picker&&open);
        Chat bounded{};std::string wire="H\t-\t\t\t\t\t0\t\nP\t0\t99\t1\n";
        for(int i=0;i<9;i++)wire+="T\t11\t#general\tServer\t0\n";
        assert(parse_chat(wire.c_str(),bounded)&&bounded.ntargets==4);
        assert(parse_chat("H\t-\t\t\t\t\t0\t\nT\tbad/id\tNo\tNo\t0\n",bounded)&&bounded.ntargets==0);
        assert(parse_chat("H\t-\t\t\t\t\t0\t\nT\t123456789012345678901234\tNo\tNo\t0\n",bounded)&&bounded.ntargets==0);
        assert(parse_chat("H\t-\t\t\t\t\t0\t\nP\t99999999999999999999\t4\t1\n",bounded)&&!bounded.targets_loaded);

    }
    // R20-18: highlight moves before viewport scroll; R2 restores newest and tracks live updates.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        std::string body;for(int i=1;i<=8;i++)body+="M\t"+std::to_string(i)+"\t\tName\tNow\t0\tMessage\n";
        const std::string head="H\tc\t555\t#chat\tServer\t\t0\t\n";
        on_chat((head+body).c_str(),b);for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        assert(msg_sel==7&&scroll==0&&w(men_focus)->visible&&shows("5-8 / 8  Latest"));
        on_pad(kUp,0,0,b);assert(msg_sel==6&&scroll==0&&w(men_focus)->r.y==kChatY+2*kChatStep);
        for(int i=0;i<3;i++)on_pad(kUp,0,0,b);
        assert(msg_sel==3&&scroll==1&&shows("4-7 / 8  Older  R2 latest"));
        on_chat((head+body+"M\t9\t\tName\tNow\t0\tNew\n").c_str(),b);
        assert(msg_sel==3&&scroll==2);
        on_pad(kR2,0,0,b);assert(msg_sel==8&&scroll==0&&shows("6-9 / 9  Latest"));
        on_chat((head+body+"M\t9\t\tName\tNow\t0\tNew\nM\t10\t\tName\tNow\t0\tNewest\n").c_str(),b);
        assert(msg_sel==9&&scroll==0);
        for(int i=0;i<20;i++)on_pad(kUp,0,0,b);
        assert(msg_sel==0&&shows("1-4 / 10  Oldest  R2 latest"));
        on_chat((std::string("H\tc\t555\t#chat\tServer\t\t0\t\t1\t\t777\n")+body).c_str(),b);
        const int loading_selection=msg_sel,loading_scroll=scroll;
        on_pad(kDown|kR2,0,0,b);assert(loading()&&msg_sel==loading_selection&&scroll==loading_scroll);
    }

    // Review P0: five real single-line labels (PUI MaxLineCount stays 1).
    // Review P1: retire reader on every exit; a chat command must not be overwritten.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);
        const std::string head="H\tc\t555\t#chat\tServer\t\t0\t\t1\n";
        std::string full;for(int i=0;i<80;i++)full+="Bring fire resistance and wait by the gate. ";
        const std::string mention="N\t901\t555\tServer #chat\t\tName\t1m\tSnippet\n";
        const std::string body=mention+"B\t901\t"+full+"\n";
        auto expand=[&]{
            on_chat((head+body).c_str(),b);set_page(2,b);
            for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
            on_pad(kCross,0,0,b);assert(men_reader);
        };
        expand();
        for(int i=0;i<5;i++){
            assert(w(reader_line[i])->visible&&w(reader_line[i])->text[0]);
            assert(!std::strchr(w(reader_line[i])->text,'\n'));
            assert(w(reader_line[i])->r.y==w(reader_line[0])->r.y+i*30);
            assert(w(reader_line[i])->r.w==kReaderWidth&&w(reader_line[i])->r.h==30);
        }
        sent[0]=0;on_pad(kR1,0,0,b);assert(!men_reader&&!std::strcmp(sent,"read 0"));
        expand();sent[0]=0;on_pad(kOptionsButton,0,0,b);assert(settings&&!men_reader&&!std::strcmp(sent,"read 0"));
        on_pad(kCircle,0,0,b);expand();sent[0]=0;
        on_gesture(oui::Gesture::Chord,b);assert(!men_reader&&!open&&!std::strcmp(sent,"read 0"));
        on_gesture(oui::Gesture::Chord,b);expand();sent[0]=0;
        on_pad(kTriangle,0,0,b);assert(!men_reader&&page==1&&!std::strcmp(sent,"chat 555 901"));
        expand();sent[0]=0;on_chat(head.c_str(),b);assert(!men_reader&&!std::strcmp(sent,"read 0"));
        // A missing optional B has a bounded retry and an explicit unavailable state.
        on_chat((head+mention).c_str(),b);set_page(2,b);on_pad(kCross,0,0,b);
        sent[0]=0;on_tick(reader_retry_at,b);assert(!std::strcmp(sent,"read 901"));
        on_tick(reader_deadline,b);assert(reader_failed&&shows("Text unavailable  Triangle chat"));
        on_pad(kCircle,0,0,b);assert(!men_reader&&!reader_failed);
    }
    // Review P3: mandatory reader/position allocation failure refuses the UI cleanly.
    {
        reset();used=0;assert(build(b));
        const int required[]={int(w(reader_line[0])-widgets),int(w(reader_line[4])-widgets),
                              int(w(reader_hint)-widgets),int(w(chat_position)-widgets)};
        for(int index:required){reset();used=0;fail_widget_at=index;assert(!build(b));}
        fail_widget_at=-1;
    }
    // Review P1: strict extension records; no truncation, orphan targets or unaligned pages.
    {
        Chat result{};const std::string head="H\t-\t\t\t\t\t0\t\n";
        const char* invalid[]={"B\t\tWrong\n", "B\tbad/id\tWrong\n",
            "B\t123456789012345678901234\tWrong\n", "P\t1\t9\t1\n", "P\t0\t9\n",
            "P\t0\t9\t0\n", "P\t4\t4\t1\n", "P\t0\t9\t1\textra\n"};
        for(const char* wire:invalid){assert(parse_chat((head+wire).c_str(),result));assert(!result.reader_id[0]&&!result.targets_loaded);}
        assert(parse_chat((head+"B\t901\tFirst\nB\t902\tSecond\n").c_str(),result));
        assert(!std::strcmp(result.reader_id,"901")&&!std::strcmp(result.reader_text,"First"));
        assert(parse_chat((head+"B\t901\t"+std::string(8192,'x')+"\n").c_str(),result)&&!result.reader_id[0]);
        assert(parse_chat((head+"T\t11\t#chat\tServer\t0\n").c_str(),result)&&!result.ntargets);
        const std::string page=head+"P\t0\t4\t1\n";
        assert(parse_chat((page+"T\t11\t"+std::string(72,'x')+"\tServer\t0\n").c_str(),result)&&!result.ntargets);
        assert(parse_chat((page+"T\t11\t#chat\tServer\t00\n").c_str(),result)&&!result.ntargets);
        assert(parse_chat((page+"T\t11\t#chat\tServer\n").c_str(),result)&&!result.ntargets);
        sent[0]=0;request_targets(-1,b);request_targets(1,b);assert(!sent[0]);
    }
    // Review P1/P2: Automatic remains reachable during loading/failure; fetch target gates compose.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        on_chat("H\tc\t555\t#pinned\tServer\t\t0\t901\t1\nA\t1\n",b);
        on_pad(kSquare,0,0,b);assert(picker_wait&&shows("Auto"));
        on_pad(kTriangle,0,0,b);assert(!picker&&pend_auto&&loading()&&!std::strcmp(sent,"chat back"));
        on_chat("H\tc\t555\t#pinned\tServer\t\t0\t901\t1\nA\t1\n",b);assert(loading());
        on_chat("H\tc\t555\t#pinned\tServer\t\t0\t\t2\t\t700\nA\t1\n",b);
        assert(!pend_auto&&loading()&&!chat_ready()); // latest call history not fetched yet
        on_chat("H\tc\t700\tVoice chat\tServer\t\t0\t\t2\t\t700\nA\t1\n",b);
        assert(!loading()&&chat_ready());
        on_pad(kSquare,0,0,b);sent[0]=0;on_tick(picker_retry_at,b);
        assert(picker_wait&&!std::strcmp(sent,"targets 0"));
        on_tick(picker_deadline,b);assert(picker_failed&&!picker_wait&&shows("Chats unavailable")&&shows("Retry"));
        on_pad(kCross,0,0,b);assert(picker_wait&&!picker_failed);
        // Core may clamp to a different valid page even when total has grown again.
        on_chat("H\tc\t700\tVoice chat\tServer\t\t0\t\t2\nA\t1\nP\t4\t10\t7\nT\t20\tTheo\tDM\t0\n",b);
        assert(!picker_wait&&chat.target_offset==4);
        target_sel=3;settings=true;
        on_chat("H\tc\t700\tVoice chat\tServer\t\t0\t\t2\nA\t1\nP\t4\t10\t8\nT\t20\tTheo\tDM\t0\n",b);
        assert(target_sel==0);settings=false;
        // A reset feed closes both waiting and already-loaded pickers.
        on_chat("H\t-\t\t\t\t\t0\t\nA\t2\n",b);assert(!picker&&!picker_wait);
        on_pad(kSquare,0,0,b);assert(picker_wait);
        on_chat("H\t-\t\t\t\t\t0\t\nA\t3\n",b);assert(!picker&&!picker_wait);
        picker=picker_wait=men_reader=true;open=false;
        go_inert(b);assert(!picker&&!picker_wait&&!men_reader);
    }

    // Automatic's single-slot command is also retried and never leaves an endless wait.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);on_chat("H\tc\t555\t#chat\tServer\t\t0\t\t1\n",b);
        on_pad(kSquare,0,0,b);on_pad(kTriangle,0,0,b);sent[0]=0;
        on_tick(picker_retry_at,b);assert(pend_auto&&!std::strcmp(sent,"chat back"));
        on_tick(picker_deadline,b);assert(!pend_auto&&shows("Auto not confirmed. Open Chats."));
    }

    // R2 review P1: pending names never outlive the request or cross an account boundary.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        const std::string current="H\tc\t555\t#general\tServer\t\t0\t\t1\nA\t1\n";
        on_chat(current.c_str(),b);on_pad(kSquare,0,0,b);
        on_chat((current+"P\t0\t1\t1\nT\t20\tAlice\tDirect message\t0\n").c_str(),b);
        on_pad(kCross,0,0,b);
        assert(loading()&&!std::strcmp(w(head_title)->text,"Alice"));
        on_chat(current.c_str(),b);assert(!std::strcmp(w(head_title)->text,"Alice"));
        // Successful arrival retires metadata while preserving the actual chat title.
        on_chat("H\td\t20\tAlice\tDirect message\t\t0\t\t2\nA\t1\n",b);
        assert(!pend_chan[0]&&!pend_title[0]&&!pend_sub[0]&&!loading());
        // Automatic transitions and fetch backoff have no local request title.
        on_chat("H\td\t20\tAlice\tDirect message\t\t0\t\t2\t\t700\nA\t1\n",b);
        assert(loading()&&!std::strcmp(w(head_title)->text,"Loading chat"));
        assert(!std::strcmp(w(head_sub)->text,"Switching destination"));
        // A new pending request from A cannot label B's first destination fetch.
        on_pad(kSquare,0,0,b);
        on_chat((current+"P\t0\t1\t2\nT\t20\tAlice\tDirect message\t0\n").c_str(),b);
        on_pad(kCross,0,0,b);assert(pend_title[0]);
        on_chat("H\t-\t\t\t\t\t0\t\t3\t\t800\nA\t2\n",b);
        assert(loading()&&!pend_chan[0]&&!pend_title[0]&&!pend_sub[0]);
        assert(!std::strcmp(w(head_title)->text,"Loading chat")&&!shows("Alice"));
        // Inert/reset paths clear names even if no later chat feed arrives.
        std::snprintf(pend_title,sizeof pend_title,"Old account");
        std::snprintf(pend_sub,sizeof pend_sub,"Old server");go_inert(b);
        assert(!pend_title[0]&&!pend_sub[0]);
        std::snprintf(pend_title,sizeof pend_title,"Old account");
        std::snprintf(pend_sub,sizeof pend_sub,"Old server");reset();
        assert(!pend_title[0]&&!pend_sub[0]);
    }
    // R2 review P2: unrelated chat/mention updates must preserve first-load retry UI.
    {
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        const std::string head="H\tc\t555\t#general\tServer\t\t0\t\t1\nA\t1\n";
        on_chat(head.c_str(),b);on_pad(kSquare,0,0,b);on_tick(picker_deadline,b);
        assert(picker&&picker_failed&&shows("Cross to retry"));
        on_chat((head+"M\t1\t\tName\tNow\t0\tNew message\n").c_str(),b);
        assert(picker&&picker_failed&&!picker_wait&&shows("Chats unavailable")&&shows("Cross to retry"));
        on_chat((head+"N\t901\t555\tServer\t\tName\t1m\tMention\n").c_str(),b);
        assert(picker&&picker_failed&&shows("Cross to retry"));
        on_pad(kCross,0,0,b);assert(picker_wait&&!picker_failed&&!std::strcmp(sent,"targets 0"));
        on_chat((head+"P\t0\t1\t1\nT\t555\t#general\tServer\t0\n").c_str(),b);
        assert(picker&&!picker_wait&&!picker_failed);
        on_pad(kCircle,0,0,b);on_text("3|c|o|1||0|Call||||||",b);
        on_pad(kSquare,0,0,b);on_tick(picker_deadline,b);
        assert(picker_failed);
        on_chat("H\t-\t\t\t\t\t0\t\nA\t2\n",b);assert(!picker&&!picker_failed);
    }
    // R2 review P2: Auto/re-pick retain latest intent across stale focus and same-channel refetch.
    for(int automatic=0;automatic<2;automatic++){
        reset();used=0;assert(build(b));on_text("3|c|o|1||0|Call||||||",b);
        on_gesture(oui::Gesture::Chord,b);set_page(1,b);
        for(int i=0;i<kSlide;i++)on_tick(frame_now+1,b);
        std::string old_messages,new_messages;
        for(int i=1;i<=20;i++){
            old_messages+="M\t"+std::to_string(i)+"\t\tName\tNow\t0\tOld\n";
            new_messages+="M\t"+std::to_string(100+i)+"\t\tName\tNow\t0\tLatest\n";
        }
        const std::string old_head="H\tc\t555\t#general\tServer\t\t0\t10\t1\n";
        on_chat((old_head+old_messages).c_str(),b);assert(msg_sel==9&&scroll==9);
        on_pad(kSquare,0,0,b);
        on_chat((old_head+old_messages+"P\t0\t1\t1\nT\t555\t#general\tServer\t0\n").c_str(),b);
        on_pad(automatic?kTriangle:kCross,0,0,b);
        assert(scroll==0&&latest_pending&&(msg_sel<0||msg_sel==19));
        on_chat((old_head+old_messages).c_str(),b);
        assert(scroll==0&&msg_sel==19&&latest_pending);
        // Command acknowledged, but core still holds the old around-message history.
        on_chat((std::string("H\tc\t555\t#general\tServer\t\t0\t10\t2\n")+old_messages).c_str(),b);
        assert(scroll==0&&msg_sel==19&&latest_pending);
        on_chat((std::string("H\tc\t555\t#general\tServer\t\t0\t\t2\n")+new_messages).c_str(),b);
        assert(scroll==0&&msg_sel==19&&!latest_pending&&w(men_focus)->visible);
        assert(w(men_focus)->r.y==kChatY+3*kChatStep&&!std::strcmp(chat.msgs[msg_sel].id,"120"));
        // Explicit mention navigation still focuses the requested older message.
        on_chat((std::string("H\tc\t555\t#general\tServer\t\t0\t\t2\n")+new_messages+
            "N\t110\t555\tServer #general\t\tName\t1m\tMention\n").c_str(),b);
        set_page(2,b);on_pad(kCross,0,0,b);on_pad(kTriangle,0,0,b);
        assert(!latest_pending);
        on_chat((std::string("H\tc\t555\t#general\tServer\t\t0\t110\t3\n")+new_messages).c_str(),b);
        assert(msg_sel==9&&scroll==9);
    }

    // R9-11: settings from text.bin are clamped; mentions shrink clamps men_top cleanly.
    {
        State clamped;
        assert(parse("3|c|o|0||0|Call||720p|-5.99.-1.-2.42.-9.-1.99.-1.99.-4.-3.99.-1.99.-10|0~~|",clamped));
        for(int i=0;i<kSettingCount;i++){
            assert(clamped.set[i]>=kSettings[i].min&&clamped.set[i]<=kSettings[i].max);
        }
        reset();used=0;assert(build(b));
        on_text("3|c|o|0||0|Call||720p|-5.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        assert(st.set[0]==0);
        on_gesture(oui::Gesture::Chord,b);
        on_pad(kOptionsButton,0,0,b);on_pad(kR1,0,0,b); // Go Live tab, quality row
        on_pad(kCross,0,0,b);assert(expanded&&option==0);
        // Mentions shrink: 8 mentions scrolled to bottom (men_top=4, men_sel=6), then shrink to 5 keeping id "m5" at index 4.
        on_pad(kCircle,0,0,b);on_pad(kCircle,0,0,b);assert(!settings);
        on_pad(kL1,0,0,b);assert(page==2); // Mentions tab
        on_chat("H\t-\t\t\t\t\t0\t\t1\n"
                "N\tm1\t10\tS\t\tA\t1m\tt1\nN\tm2\t10\tS\t\tA\t2m\tt2\n"
                "N\tm3\t10\tS\t\tA\t3m\tt3\nN\tm4\t10\tS\t\tA\t4m\tt4\n"
                "N\tm5\t10\tS\t\tA\t5m\tt5\nN\tm6\t10\tS\t\tA\t6m\tt6\n"
                "N\tm7\t10\tS\t\tA\t7m\tt7\nN\tm8\t10\tS\t\tA\t8m\tt8\n",b);
        for(int i=0;i<7;i++)on_pad(kDown,0,0,b);
        assert(men_sel==7&&men_top==4);
        on_pad(kUp,0,0,b);assert(men_sel==6&&men_top==4); // men_id == "m7"
        // Now feed shrinks to 5 mentions with "m7" at index 4: men_top must clamp to 5-4=1 (not stay 4).
        on_chat("H\t-\t\t\t\t\t0\t\t2\n"
                "N\tm1\t10\tS\t\tA\t1m\tt1\nN\tm2\t10\tS\t\tA\t2m\tt2\n"
                "N\tm3\t10\tS\t\tA\t3m\tt3\nN\tm4\t10\tS\t\tA\t4m\tt4\n"
                "N\tm7\t10\tS\t\tA\t7m\tt7\n",b);
        assert(chat.nmen==5&&men_sel==4&&men_top==1);
        assert(!std::strcmp(w(mrow[3].text)->text,"t7"));
    }
    // R9-18: quality dropdown closes when stream goes live and refuses apply if locked.
    {
        reset();used=0;assert(build(b));
        on_text("3|c|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        on_gesture(oui::Gesture::Chord,b);
        on_pad(kOptionsButton,0,0,b);on_pad(kR1,0,0,b); // Go Live tab
        on_pad(kCross,0,0,b);assert(expanded);
        on_pad(kDown,0,0,b);assert(option==1);
        // Stream becomes live: on_text must close the newly locked quality dropdown.
        sent[0]=0;
        on_text("3|c|o|0|0:05|1|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        assert(!expanded);
        // Even if expanded were still set when Cross arrives while live, settings_pad must refuse apply.
        expanded=true;option=2;sent[0]=0;
        on_pad(kCross,0,0,b);
        assert(!expanded&&sent[0]==0&&st.set[0]==0);
    }
    // R9-17 & R9-31: pending USB pick cancels when device disappears, and retries final route on send failure.
    {
        reset();used=0;assert(build(b));
        on_text("3|c|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~||0.0.0.0;in:0:0.0.0~Automatic,4.4660.22136~USB Mic;out:0:0.0.0~Automatic",b);
        on_gesture(oui::Gesture::Chord,b);
        on_pad(kOptionsButton,0,0,b);assert(settings&&tab==0);
        row=3; // Input row
        on_pad(kCross,0,0,b);assert(expanded);
        on_pad(kDown,0,0,b);assert(option==1);
        sent[0]=0;
        on_pad(kCross,0,0,b); // picks USB Mic (4.4660.22136) -> starts audio_pick, sends usb_in_vid
        assert(audio_pick.active&&!std::strcmp(sent,"set usb_in_vid 4660"));
        // R9-17: device disappears from latest directional options -> pending pick cancelled, no further writes.
        sent[0]=0;
        on_text("3|c|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~||4660.0.4660.0;in:0:0.0.0~Automatic;out:0:0.0.0~Automatic",b);
        assert(!audio_pick.active);
        on_tick(frame_now+40,b);assert(sent[0]==0);
        // R9-31: final route write keeps audio_pick.active when b.send fails, then succeeds on retry.
        on_text("3|c|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~||0.0.4660.22136;in:0:0.0.0~Automatic,4.4660.22136~USB Mic;out:0:0.0.0~Automatic",b);
        row=3;on_pad(kCross,0,0,b);on_pad(kDown,0,0,b);
        fail_send=true;sent[0]=0;
        on_pad(kCross,0,0,b); // vid/pid already match -> attempts final "set microphone 4" and fails
        assert(audio_pick.active&&sent[0]==0);
        fail_send=false;
        on_tick(frame_now+30,b);
        assert(!audio_pick.active&&!std::strcmp(sent,"set microphone 4"));
    }

    // ---- Wave 4 regressions: R9-13, R9-16 ----
    // R9-13: beat-only early return still expires pending settings after kPendingFrames.
    {
        reset();used=0;assert(build(b));
        on_tick(100,b);
        on_text("3|c1|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        on_gesture(oui::Gesture::Chord,b);
        on_pad(kOptionsButton,0,0,b); // Voice tab, row 0 = mic_gain (5)
        on_pad(kRight,0,0,b);assert(st.set[1]==6&&pending[1].until==100+kPendingFrames);
        // Before expiry, beat-only line keeps optimistic value 6.
        on_tick(150,b);
        on_text("3|c2|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        assert(st.set[1]==6);
        // After expiry, beat-only line reconciles back to core value 5.
        on_tick(100+kPendingFrames,b);
        on_text("3|c3|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        assert(st.set[1]==5&&pending[1].until==0);
    }
    // R9-13: "seen" is not sent while Settings covers Mentions, and sends once Settings closes.
    {
        reset();used=0;assert(build(b));
        on_tick(100,b);
        on_text("3|c|o|0||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|0~~|",b);
        on_gesture(oui::Gesture::Chord,b);
        on_pad(kL1,0,0,b);assert(page==2); // Mentions tab
        on_pad(kOptionsButton,0,0,b);assert(settings&&page==2);
        sent[0]=0;
        on_chat("H\tc\t555\t#raid-night\tNight Shift\t\t2\t\n"
                "N\t901\t555\tNight Shift \xc2\xb7 #raid-night\t\tKenji\t1m\thi\n",b);
        assert(sent[0]==0&&chat.unseen==2);
        // Closing Settings back to Mentions marks mentions seen.
        on_pad(kCircle,0,0,b);
        assert(!settings&&page==2&&!std::strcmp(sent,"seen")&&chat.unseen==0);
    }
    // R9-13 (no-follow raster) & R9-16 (transient failure retries with bounded backoff).
    {
        char sym_dir[160],real_dir[160],victim[180];
        std::snprintf(real_dir,sizeof real_dir,"%s/real_pill",temp_dir);
        std::snprintf(sym_dir,sizeof sym_dir,"%s/sym_pill",temp_dir);
        std::snprintf(victim,sizeof victim,"%s/victim.txt",temp_dir);
        assert(mkdir(real_dir,0700)==0);
        assert(symlink(real_dir,sym_dir)==0);
        touch("victim.txt");
        // Symlinked cache directory must be rejected.
        std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s",sym_dir);
        reset();used=0;assert(build(b));
        on_tick(100,b);
        on_text("3|c|o|0|12:34|5|Call|||0.5.5.0.0.3.1.1.1.0.0.1.1|0~~|",b);
        assert(pump_io());on_tick(101,b);
        on_tick(102,b);on_tick(103,b); // finish 3-frame font-probe measurement
        while(pump_io())poll_live_io(b);
        assert(!live_background_ready&&!w(live_background)->visible&&live_probe_wait==0);
        assert(unlink(sym_dir)==0);
        // Symlinked temp file inside real directory must be rejected without clobbering victim.
        std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s",real_dir);
        const auto layout=pill::layout(1,0,0,live_time_w,live_count_w);
        char temp_sym[256];
        std::snprintf(temp_sym,sizeof temp_sym,"%s/%016llx_%d_%d.png.tmp",
            real_dir,(unsigned long long)OVERLAY_BUILD,layout.corner,int(layout.background.w*2));
        assert(symlink(victim,temp_sym)==0);
        // R9-16: same layout key retries after bounded backoff once obstacle is removed.
        const std::uint64_t retry1=live_retry_at;
        assert(retry1==103+kLiveRetryMin);
        on_tick(retry1-1,b);
        assert(!pump_io()); // still inside backoff window
        on_tick(retry1,b);
        assert(pump_io()); // retry attempted, hits temp symlink and fails cleanly
        on_tick(retry1+1,b);
        assert(!live_background_ready);
        // Verify victim file untouched.
        FILE* vf=std::fopen(victim,"rb");assert(vf);
        char vbuf[16]{};assert(std::fread(vbuf,1,sizeof vbuf-1,vf)==8&&!std::strcmp(vbuf,"sentinel"));
        std::fclose(vf);
        assert(unlink(temp_sym)==0);
        // Second failure doubled backoff to 2*kLiveRetryMin; FIFO at temp must fail without blocking.
        const std::uint64_t retry2=live_retry_at;
        assert(retry2==retry1+1+kLiveRetryMin*2);
        assert(mkfifo(temp_sym,0600)==0);
        on_tick(retry2-1,b);
        assert(!pump_io());
        on_tick(retry2,b);
        assert(pump_io()); // hits FIFO at temp and rejects without blocking
        on_tick(retry2+1,b);
        assert(!live_background_ready);
        assert(unlink(temp_sym)==0);
        // Stale regular temp file is removed before exclusive fopen("wbx") creation.
        FILE* stale=std::fopen(temp_sym,"wb");assert(stale);
        assert(std::fwrite("stale",1,5,stale)==5&&std::fclose(stale)==0);
        const std::uint64_t retry3=live_retry_at;
        assert(retry3==retry2+1+kLiveRetryMin*4);
        on_tick(retry3-1,b);
        assert(!pump_io());
        on_tick(retry3,b);
        assert(pump_io());
        on_tick(retry3+1,b);
        assert(live_background_ready&&w(live_background)->visible&&live_image_path[0]);
        struct stat st_tmp{};
        assert(stat(temp_sym,&st_tmp)!=0);
        assert(unlink(live_image_path)==0&&rmdir(real_dir)==0);
    }

    // Compose destination stays visible with text and stays bound across feed/call changes.
    {
        reset();used=0;assert(build(b));
        on_text(kCall,b);on_gesture(oui::Gesture::Chord,b);page=1;
        on_chat("H\tc\t111\t#general\tGuild\t\t0\t\t1\n",b);
        oui::app::open_kb(chat.chan,chat.title,b);render(b);
        assert(!w(kb_destination)->visible); // empty: the placeholder names the destination
        kb_type("hello");render(b);
        assert(w(kb_destination)->visible && !std::strcmp(w(kb_destination)->text,"To #general"));
        assert(!std::strcmp(w(kb_input)->text,"hello"));
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
        assert(kb&&!std::strcmp(w(kb_destination)->text,"To #general"));
        on_chat("H\tc\t222\tGeneral (voice)\tGuild\t\t0\t\t2\n",b);
        assert(!std::strcmp(w(kb_destination)->text,"To #general"));
        sent_texts=0;kb_send(b);
        assert(sent_texts==1&&!std::strcmp(sent_channel,"111"));
        oui::app::open_kb(chat.chan,chat.title,b);kb_type("voice chat");render(b);
        assert(!std::strcmp(w(kb_destination)->text,"To General (voice)"));
        kb_send(b);assert(sent_texts==2&&!std::strcmp(sent_channel,"222"));
        on_chat("H\tc\t222\tGeneral (voice)\tGuild\t\t0\t\t3\tSend failed: HTTP 403 (channel 111)\n",b);
        assert(shows("Send failed: HTTP 403 (channel 111)"));
        oui::app::open_kb(chat.chan,chat.title,b);kb_type("retry");render(b);
        assert(shows("Send failed: HTTP 403 (channel 111)"));
        assert(shows("To General (voice)"));
        // Legacy headers still parse; the appended error does not stick to a later empty field.
        on_chat("H\tc\t222\tGeneral\tGuild\t\t0\t\n",b);
        assert(!chat.send_error[0]);
    }

    // Bounded removal of this test's own flat temporary cache .
    DIR* dir=opendir(temp_dir);assert(dir);
    for(unsigned i=0;i<256;i++){
        const auto* entry=readdir(dir);if(!entry)break;
        if(entry->d_name[0]=='.')continue;
        char path[300];const int n=std::snprintf(path,sizeof path,"%s/%s",temp_dir,entry->d_name);
        assert(n>0&&std::size_t(n)<sizeof path);assert(unlink(path)==0);
    }
    closedir(dir);assert(rmdir(temp_dir)==0);
    std::puts("discord app: ok");
    return 0;
}
