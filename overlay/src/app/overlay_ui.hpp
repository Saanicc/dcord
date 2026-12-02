// SPDX-License-Identifier: AGPL-3.0-or-later
// The overlay UI API. This header and src/app/overlay_app.cpp are the only
// files UI work should touch: everything here is plain UI code (rectangles,
// colours, labels, gestures). All console, threading and runtime plumbing
// lives behind it in src/core (do not edit that from UI tasks).
#pragma once
#include <cstdint>

namespace oui {

struct Color { float r=1,g=1,b=1,a=1; };
struct Rect { float x=0,y=0,w=0,h=0; };

// The configured hold gesture toggles the panel; forced closure never opens it.
enum class Gesture : std::uint8_t { Chord, ForcedClose };

// Handle to a widget created through the Builder. Opaque; only valid inside
// app callbacks. nullptr where documented means "the whole overlay".
class Builder {
public:
    // Adds a filled panel as a child of the overlay scene.
    void* add_panel(const Rect& r,const Color& c){
        return vt&&vt->add_panel_fn?vt->add_panel_fn(ctx,&r,&c):nullptr;}
    // Adds a text label. Parent may be a panel or nullptr for the scene root.
    void* add_label(void* parent,const Rect& r,const char* text){
        return vt&&vt->add_label_fn?vt->add_label_fn(ctx,parent,&r,text):nullptr;}
    // Replaces a label's text.
    bool set_text(void* label,const char* text){
        return vt&&vt->set_text_fn&&vt->set_text_fn(ctx,label,text);}
    // Shows or hides one widget, or the whole overlay when widget is nullptr.
    bool set_visible(void* widget,bool show){
        return vt&&vt->set_visible_fn&&vt->set_visible_fn(ctx,widget,show);}
    // Refills a panel's background colour.
    bool set_color(void* panel,const Color& c){
        return vt&&vt->set_color_fn&&vt->set_color_fn(ctx,panel,&c);}
    // While on, the engine passes the pad to app::on_pad every frame (the panel is
    // open). Capture holds game input until the panel closes.
    bool set_capture(bool on){return vt&&vt->set_capture_fn&&vt->set_capture_fn(ctx,on);}
    // Hands a short action word to the console side (cmd.bin; the newest one wins).
    bool send(const char* command){return vt&&vt->send_fn&&vt->send_fn(ctx,command);}
    // A picture from a PNG file (a path as ShellUI sees it, /user/data/...), stretched to r,
    // on the overlay's root. nullptr when pictures are unavailable.
    void* add_image(const Rect& r,const char* path){
        return vt&&vt->add_image_fn?vt->add_image_fn(ctx,&r,path):nullptr;}
    // Another file for a picture ("" clears it); the same path again does nothing.
    bool set_image(void* image,const char* path){
        return vt&&vt->set_image_fn&&vt->set_image_fn(ctx,image,path);}
    // Multiplies a picture by c: white art takes any colour.
    bool set_tint(void* image,const Color& c){return vt&&vt->set_tint_fn&&vt->set_tint_fn(ctx,image,&c);}
    // A label's font size (px at 1080p), weight (0 normal, 1 bold, 2 light, 3 medium), colour and
    // alignment (0 left, 1 centre, 2 right). Long text ends in an ellipsis.
    bool set_text_style(void* label,float size,int weight,const Color& c,int align=0){
        return vt&&vt->set_text_style_fn&&vt->set_text_style_fn(ctx,label,size,weight,&c,align);}
    // Moves and resizes a widget.
    bool set_rect(void* widget,const Rect& r){return vt&&vt->set_rect_fn&&vt->set_rect_fn(ctx,widget,&r);}
    // How long the opening buttons are held to open the panel (ms; the engine keeps 300-1500).
    bool set_hold(int ms){return vt&&vt->set_hold_fn&&vt->set_hold_fn(ctx,ms);}
    // Hands a typed message (UTF-8, up to 2000 characters) to the console side (send.bin); the
    // core posts it to the text chat channel (an id; "" is the call's own chat).
    bool send_text(const char* utf8,const char* channel=""){
        return vt&&vt->send_text_fn&&vt->send_text_fn(ctx,utf8,channel);}
    // A label's laid-out text width in px; -1 when the engine cannot measure it.
    float text_width(void* label){return vt&&vt->text_width_fn?vt->text_width_fn(ctx,label):-1.f;}
    // Where a label's text sits in its box: 0 top (PUI's default), 1 bottom, 2 centre. Two
    // labels with the same box bottom and 1 share a baseline (less their fonts' descent).
    bool set_text_valign(void* label,int v){return vt&&vt->set_text_valign_fn&&vt->set_text_valign_fn(ctx,label,v);}
    float screen_width() const{return vt&&vt->screen_w_fn?vt->screen_w_fn(ctx):1920.f;}
    float screen_height() const{return vt&&vt->screen_h_fn?vt->screen_h_fn(ctx):1080.f;}

    // Effective opening mask; fewer than two custom bits fall back to Options.
    bool set_open(int mode,std::uint32_t combo){return vt&&vt->set_open_fn&&vt->set_open_fn(ctx,mode,combo);}
    // Recording suppresses the opening gesture without releasing game capture.
    bool set_recording(bool on){return vt&&vt->set_recording_fn&&vt->set_recording_fn(ctx,on);}
    std::uint32_t held_buttons(){return vt&&vt->held_buttons_fn?vt->held_buttons_fn(ctx):0;}
    std::uint64_t now_ms(){return vt&&vt->now_ms_fn?vt->now_ms_fn(ctx):0;}

    // Engine wiring. Application code never reads these.
    struct Vt {
        void*(*add_panel_fn)(void*,const Rect*,const Color*);
        void*(*add_label_fn)(void*,void*,const Rect*,const char*);
        bool(*set_text_fn)(void*,void*,const char*);
        bool(*set_visible_fn)(void*,void*,bool);
        bool(*set_color_fn)(void*,void*,const Color*);
        float(*screen_w_fn)(void*);
        float(*screen_h_fn)(void*);
        bool(*set_capture_fn)(void*,bool);
        bool(*send_fn)(void*,const char*);
        void*(*add_image_fn)(void*,const Rect*,const char*);
        bool(*set_image_fn)(void*,void*,const char*);
        bool(*set_tint_fn)(void*,void*,const Color*);
        bool(*set_text_style_fn)(void*,void*,float,int,const Color*,int);
        bool(*set_rect_fn)(void*,void*,const Rect*);
        bool(*set_hold_fn)(void*,int);
        bool(*send_text_fn)(void*,const char*,const char*);
        float(*text_width_fn)(void*,void*);
        bool(*set_text_valign_fn)(void*,void*,int);
        bool(*set_open_fn)(void*,int,std::uint32_t);
        bool(*set_recording_fn)(void*,bool);
        std::uint32_t(*held_buttons_fn)(void*);
        std::uint64_t(*now_ms_fn)(void*);
    };
    const Vt* vt=nullptr;
    void* ctx=nullptr;
};

namespace app {

// Build the initial UI. Called once on the UI thread when the overlay scene
// is ready. Return false to abort (the overlay is not shown).
bool build(Builder& b);
// A gesture edge was recognised (UI thread). Show/hide, switch layouts...
void on_gesture(Gesture g,Builder& b);
// A new content line arrived (text.bin today; the core API later).
void on_text(const char* line,Builder& b);
// A new chat feed arrived (chat.bin: the chat's messages and the mentions; deduped, up to 16 KB).
void on_chat(const char* feed,Builder& b);
// While capture is on: the buttons newly pressed since the last call (GamePadButtons
// bits, L3/R3 excluded from navigation) and the left stick (-1..1), every frame.
void on_pad(std::uint32_t down,float lx,float ly,Builder& b);
// In on_pad's down: set when a press in it is the engine's repeat of a held button (D-pad,
// Square, L1, R1: after 350 ms, every 60 ms), not a new press.
constexpr std::uint32_t kPadRepeat=0x80000000u;
// Every rendered frame after build (UI thread). Keep it cheap.
void on_tick(std::uint64_t frame,Builder& b);
// Bounded background I/O step (worker thread only, never Mono UI thread).
// Returns true if work was performed.
bool pump_io();
// Reset internal state; used by the host test harness.
void reset();

}}  // namespace oui::app
