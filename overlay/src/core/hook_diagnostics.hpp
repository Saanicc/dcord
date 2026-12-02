// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
namespace overlay::hook_diag {
// Diagnostics only: relaxed, lock-free counters; no clock, logger or OS calls
// in Scope/stage(). Snapshots are independent loads, not coherent transactions.
// A persistent in > out identifies an unfinished call. Stage 0 = returned,
// 1 = entered; other stages are documented at their call sites.
// An escaped managed exception can leave in>out permanently; a hang freezes both in/out, so compare deltas between 5 s lines.
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<unsigned>::is_always_lock_free);
enum Id : unsigned { upd, pad, share, add_panel, add_label, set_text, set_visible, set_color, screen_w, screen_h, set_capture, send, add_image, set_image, set_tint, set_text_style, set_rect, set_hold, send_text, text_width, set_text_valign, set_open, set_recording, held_buttons, now_ms, build, text_feed, chat_feed, tick, gesture, app_pad, Count };
inline constexpr const char* names[Count]={"upd","pad","share","add_panel","add_label","set_text","set_visible","set_color","screen_w","screen_h","set_capture","send","add_image","set_image","set_tint","set_text_style","set_rect","set_hold","send_text","text_width","set_text_valign","set_open","set_recording","held_buttons","now_ms","build","text_feed","chat_feed","tick","gesture","app_pad"};
struct Counters {
    std::atomic<std::uint64_t> in{0},out{0};
    std::atomic<unsigned> stage{0};
};
inline constinit Counters counters[Count];
// Only set from an existing Update clock read, so zero/stale is valid.
inline constinit std::atomic<std::uint64_t> last_upd_ms{0};
inline void stage(Id id,unsigned value){counters[id].stage.store(value,std::memory_order_relaxed);}
struct Scope {
    Id id;
    explicit Scope(Id value):id(value){
        counters[id].in.fetch_add(1,std::memory_order_relaxed);stage(id,1);
    }
    ~Scope(){stage(id,0);counters[id].out.fetch_add(1,std::memory_order_relaxed);}
    Scope(const Scope&)=delete;
    Scope& operator=(const Scope&)=delete;
};
// Called only by the relay's existing five-second logging block.
// Callback fields use name=in/out/stage to keep this to two log lines.
template<class Log> void report(Log log){
    const auto load=[](const auto& value){return value.load(std::memory_order_relaxed);};
    log("HOOKS upd_in=%llu upd_out=%llu upd_stage=%u h2_in=%llu h2_out=%llu h2_stage=%u share_in=%llu share_out=%llu share_stage=%u last_upd_ms=%llu",
        (unsigned long long)load(counters[upd].in),(unsigned long long)load(counters[upd].out),load(counters[upd].stage),
        (unsigned long long)load(counters[pad].in),(unsigned long long)load(counters[pad].out),load(counters[pad].stage),
        (unsigned long long)load(counters[share].in),(unsigned long long)load(counters[share].out),load(counters[share].stage),
        (unsigned long long)load(last_upd_ms));
    // Each field fits 96 bytes even at UINT64_MAX/UINT_MAX.
    char line[Count*96]{};unsigned used=0;
    for(unsigned i=add_panel;i<Count;i++){
        int n=std::snprintf(line+used,sizeof line-used,"%s%s=%llu/%llu/%u",i==add_panel?"":" ",names[i],
            (unsigned long long)load(counters[i].in),(unsigned long long)load(counters[i].out),load(counters[i].stage));
        if(n<0||unsigned(n)>=sizeof line-used)break;
        used+=unsigned(n);
    }
    log("HOOKCB in/out/stage %s",line);
}
}
