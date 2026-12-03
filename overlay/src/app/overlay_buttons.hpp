// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace oui {
// ShellUI/PSM GamePadButtons, not scePad's different bit layout.
inline void combo_text(std::uint32_t mask,char* out,std::size_t cap){
    struct ButtonName { std::uint32_t bit; const char* name; };
    constexpr ButtonName buttons[]={{0x1u,"D-pad Left"},{0x2u,"D-pad Up"},{0x4u,"D-pad Right"},{0x8u,"D-pad Down"},
        {0x10u,"Square"},{0x20u,"Triangle"},{0x40u,"Circle"},{0x80u,"Cross"},{0x100u,"Options"},
        {0x40000u,"Touchpad"},{0x400u,"L1"},{0x800u,"R1"},{0x1000u,"L2"},{0x2000u,"R2"},{0x4000u,"L3"},{0x8000u,"R3"}};
    if(!cap)return;
    out[0]=0;
    auto append=[&](const char* name){
        const std::size_t used=std::strlen(out);
        if(used>=cap-1)return;
        std::size_t pos=used;
        if(pos){
            const std::size_t sep=std::size_t(3)<cap-1-pos?std::size_t(3):cap-1-pos;
            std::memcpy(out+pos," + ",sep);pos+=sep;
        }
        const std::size_t len=std::strlen(name);
        const std::size_t copy=len<cap-1-pos?len:cap-1-pos;
        std::memcpy(out+pos,name,copy);
        out[pos+copy]=0;
    };
    for(const auto& button:buttons)if(mask&button.bit){append(button.name);mask&=~button.bit;}
    for(int i=0;i<32;i++)if(mask&(1u<<i)){char unknown[32];std::snprintf(unknown,sizeof unknown,"button 0x%02X",1u<<i);append(unknown);}
    if(!out[0])std::snprintf(out,cap,"Not set");
}

constexpr std::uint32_t open_buttons(int mode,std::uint32_t combo){
    combo&=0xfffffu;
    return mode==1&&combo&&(combo&(combo-1))?combo:0x100u;
}

// All recorded bits must remain down together for two full seconds. Adding a
// button expands the union and restarts the timer; releasing one restarts it.
// Selection presses are ignored until every button has first been released.
struct ButtonRecorder {
    bool armed=false,timing=false;
    std::uint32_t combo=0;
    std::uint64_t since=0;
    // 0 waiting, -1 Circle-alone cancellation, positive recorded mask.
    int poll(std::uint32_t held,std::uint64_t now){
        // The persisted preference is deliberately limited to 20 bits (Touchpad is 0x40000). Never
        // silently drop Touchpad or other high bits and save a different combo.
        if(held&~0xfffffu){combo=held;timing=false;return 0;}
        if(!armed){if(!held){armed=true;combo=0;}return 0;}
        if(!held){combo=0;timing=false;return 0;}
        const bool eligible=(held&(held-1))||held==0x40;
        if(!eligible){combo=held;timing=false;return 0;}
        if(!timing||held!=combo){combo=held;since=now;timing=true;return 0;}
        if(now-since<2000)return 0;
        return held==0x40?-1:int(combo);
    }
};
}
