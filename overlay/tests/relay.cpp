// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/core/relay_audio.hpp"
#include "../src/core/hook_diagnostics.hpp"
#include "../../src/voice_relay.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <string>
#include <thread>
#include <chrono>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <fcntl.h>
#include <pthread.h>
#include "../src/core/protocol.hpp"
namespace relay_test {
using namespace overlay;
static Request request;
template<class T>T fn(Function which){return reinterpret_cast<T>(request.functions[which]);}
static std::vector<std::string> logs;
static void note(const char* format,...){
    char text[4096];va_list args;va_start(args,format);
    std::vsnprintf(text,sizeof text,format,args);va_end(args);logs.emplace_back(text);
}
static bool fake_control_key;
static unsigned control_key_reads;
static bool read_regular(const char* path,void* out,std::size_t cap,std::size_t& got,bool exact){
    if(!fake_control_key)return overlay::read_regular(path,out,cap,got,exact);
    assert(cap==64);std::memset(out,'0',cap);got=cap;++control_key_reads;return true;
}
#include "../src/core/relay_worker.inc"
static void hook_diagnostics(){
    using namespace overlay::hook_diag;
    for(auto& c:counters){c.in=0;c.out=0;c.stage=0;}
    last_upd_ms=0;logs.clear();
    {
        Scope update(upd);stage(upd,13);
        {Scope text(set_text);stage(set_text,3);
            report(note);
            assert(logs.size()==2);
            assert(logs[0]=="HOOKS upd_in=1 upd_out=0 upd_stage=13 h2_in=0 h2_out=0 h2_stage=0 share_in=0 share_out=0 share_stage=0 last_upd_ms=0");
            assert(logs[1].find("set_text=1/0/3")!=std::string::npos);
            assert(counters[upd].out==0&&counters[set_text].out==0);
        }
        assert(counters[set_text].in==1&&counters[set_text].out==1&&counters[set_text].stage==0);
    }
    auto early_return=[](){Scope pad_read(pad);stage(pad,2);return;};
    early_return();
    assert(counters[upd].in==1&&counters[upd].out==1&&counters[upd].stage==0);
    assert(counters[pad].in==1&&counters[pad].out==1&&counters[pad].stage==0);
    for(auto& c:counters){c.in=UINT64_MAX;c.out=UINT64_MAX;c.stage=~0u;}
    last_upd_ms=UINT64_MAX;logs.clear();report(note);
    assert(logs.size()==2);
    assert(logs[0].find("last_upd_ms=18446744073709551615")!=std::string::npos);
    for(unsigned i=add_panel;i<Count;i++)
        assert(logs[1].find(std::string(names[i])+"=18446744073709551615/18446744073709551615/4294967295")!=std::string::npos);
    for(auto& c:counters){c.in=0;c.out=0;c.stage=0;}
    last_upd_ms=0;logs.clear();
}
static unsigned personal_opens,main_opens,closes, mic_opens;
static int mic_close_failures, mic_open_result = 23, expected_mic_user = 7;
static std::vector<std::uint8_t> sent;
static int user_rc,foreground_user,personal_rc,main_rc;
static int init(){return 0;}
static int foreground(int* user){*user=foreground_user;return user_rc;}
static int open(int user,int type,int index,unsigned grain,unsigned rate,unsigned format){
    assert(index==0&&grain==256&&rate==48000&&format==1);
    if(type==3){assert(user==foreground_user);++personal_opens;return personal_rc;}
    assert(type==0&&user==0xff);++main_opens;return main_rc;
}
static int close(int handle){assert(handle==17||handle==18);++closes;return 0;}
static ssize_t send(int,const void* bytes,size_t n,int){
    auto* frame=static_cast<const std::uint8_t*>(bytes);
    assert((n==4&&frame[0]=='S'&&frame[1]==relay_worker.status()) || (n==8&&frame[0]=='A'));
    sent.insert(sent.end(),frame,frame+n);return ssize_t(n);
}
static void ports(){
    static_assert(optional(UserGetForegroundUser)&&optional(AudioOutOpen));
    request.functions[AudioOutInit]=reinterpret_cast<std::uintptr_t>(init);
    request.functions[AudioOutOpen]=reinterpret_cast<std::uintptr_t>(open);
    request.functions[AudioOutClose]=reinterpret_cast<std::uintptr_t>(close);
    request.functions[UserGetForegroundUser]=reinterpret_cast<std::uintptr_t>(foreground);
    request.functions[RelaySend]=reinterpret_cast<std::uintptr_t>(send);
    auto& r=relay_worker;r.fd=42;r.wanted=1;
    // Even a working PERSONAL port and foreground user must not enable it:
    // without a verified jack detector, either jack state must stay on MAIN.
    for(unsigned test=0;test<5;test++){
        personal_opens=main_opens=closes=0;logs.clear();
        foreground_user=test==3?-1:7;user_rc=test==2?-1:0;
        personal_rc=17;main_rc=test==4?-1:18;
        assert(r.update_audio()==(test!=4));
        assert(personal_opens==0&&main_opens==1);
        assert(r.out==(test==4?-1:18));
        if(test!=4){
            assert(logs.back().find("MAIN")!=std::string::npos);
            assert(r.update_audio()); // An open port is retained.
            assert(personal_opens==0&&main_opens==1);
            r.close_audio();assert(r.out==-1&&closes==1);
        }
    }
    // Failed MAIN never falls back to PERSONAL; retry and reopen remain on MAIN.
    main_rc=18;assert(r.update_audio()&&r.out==18&&personal_opens==0);
    r.wanted=0;assert(r.update_audio()&&r.out==-1);
    r.wanted=1;assert(r.update_audio()&&r.out==18&&personal_opens==0);
    r.close_audio();r.fd=-1;
}
static int mic_open(int user,int type,int index,unsigned grain,unsigned rate,unsigned format){
    assert(user==expected_mic_user&&type==0&&index==0&&grain==256&&rate==48000&&format==1);
    ++mic_opens;return mic_open_result;
}
static int mic_close(int handle){
    assert(handle==23);++closes;
    if(mic_close_failures<0)return -1;
    if(mic_close_failures){--mic_close_failures;return -1;}
    return 0;
}
static int socket_error,connect_rc,connect_error,option_error,poll_calls;
static int socket_flags,setfl_arg,setfl_calls;
static bool cancel_connect;
static int error_value;
static int* get_error(){return &error_value;}
static int control(int fd,int command,...){
    assert(fd==42);
    if(command==F_GETFL)return socket_flags;
    assert(command==F_SETFL);
    va_list args;va_start(args,command);
    setfl_arg=va_arg(args,int);
    va_end(args);
    ++setfl_calls;
    return option_error;
}
static int connect(int,const sockaddr*,socklen_t){error_value=connect_error;return connect_rc;}
static int poll(pollfd* p,nfds_t,int){++poll_calls;if(cancel_connect)relay_worker.stop=true;p->revents=POLLOUT;return 1;}
static int get_option(int,int,int,void* value,socklen_t*){*static_cast<int*>(value)=socket_error;return 0;}
static void bounded_connect(){
    request.functions[RelayFcntl]=reinterpret_cast<std::uintptr_t>(control);
    request.functions[RelayConnect]=reinterpret_cast<std::uintptr_t>(connect);
    request.functions[RelayPoll]=reinterpret_cast<std::uintptr_t>(poll);
    request.functions[RelayGetSockOpt]=reinterpret_cast<std::uintptr_t>(get_option);
    request.functions[RelayError]=reinterpret_cast<std::uintptr_t>(get_error);
    auto& r=relay_worker;r.fd=42;r.stop=false;
    socket_flags=O_RDWR|O_APPEND;setfl_arg=-1;setfl_calls=0;poll_calls=0;
    connect_rc=-1;connect_error=EINPROGRESS;socket_error=0;
    assert(r.connect_socket(nullptr,0,now_ms()+2000)&&poll_calls==1);
    assert(setfl_calls==1&&(setfl_arg&O_NONBLOCK)&&(setfl_arg&socket_flags)==socket_flags);
    socket_error=ECONNREFUSED;assert(!r.connect_socket(nullptr,0,now_ms()+2000));
    socket_error=0;cancel_connect=true;assert(!r.connect_socket(nullptr,0,now_ms()+2000));
    cancel_connect=false;r.stop=false;
    assert(!r.connect_socket(nullptr,0,now_ms()));
    option_error=-1;assert(r.connect_socket(nullptr,0,now_ms()+2000));option_error=0;
    const int before_getfl=setfl_calls; // fcntl is best effort (O_NONBLOCK does not take on the PS5)
    socket_flags=-1;assert(r.connect_socket(nullptr,0,now_ms()+2000)&&setfl_calls==before_getfl);
    socket_flags=O_RDWR|O_APPEND;
    r.fd=-1;
}
static bool handshake_close;
static int handshake_socket(int,int,int){return 42;}
static int handshake_option(int,int,int,const void*,socklen_t){return 0;}
static ssize_t handshake_send(int,const void* bytes,size_t n,int){
    const auto* hello=static_cast<const std::uint8_t*>(bytes);
    assert(n==66&&hello[0]=='@'&&hello[1]==VOICE_RELAY_VERSION&&hello[1]!=2);
    return ssize_t(n);
}
static ssize_t handshake_recv(int,void* bytes,size_t n,int){
    if(handshake_close)return 0;
    assert(n==2);std::memcpy(bytes,"NO",2);return 2;
}
static void protocol_skew(){
    const auto saved=request;
    fake_control_key=true;connect_rc=0;connect_error=0;
    request.functions[RelaySocket]=reinterpret_cast<std::uintptr_t>(handshake_socket);
    request.functions[RelaySetSockOpt]=reinterpret_cast<std::uintptr_t>(handshake_option);
    request.functions[RelaySend]=reinterpret_cast<std::uintptr_t>(handshake_send);
    request.functions[RelayRecv]=reinterpret_cast<std::uintptr_t>(handshake_recv);
    for(unsigned scenario=0;scenario<2;++scenario){
        RelayWorker worker;handshake_close=scenario==0;
        const auto before=control_key_reads;
        assert(!worker.connect_core()&&worker.protocol_refused==!handshake_close);
        assert(control_key_reads==before+1&&worker.in<0&&worker.out<0&&!worker.wanted);
        worker.fd=-1; // Synthetic socket, never owned by the host OS.
        worker.reset_link();assert(worker.protocol_refused==!handshake_close);
        if(handshake_close)continue; // EOF stays retryable; explicit NO remains terminal.
        std::thread runner([&]{worker.run();});
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        worker.stop=true;runner.join();
        assert(worker.done&&control_key_reads==before+1&&worker.in<0&&worker.out<0);
    }
    fake_control_key=false;request=saved;
}
static void mic_ownership(){
    auto& r=relay_worker;r.fd=42;r.wanted=0;r.in=-1;r.out=-1;r.tx_len=0;
    request.functions[AudioInOpen]=reinterpret_cast<std::uintptr_t>(mic_open);
    request.functions[AudioInClose]=reinterpret_cast<std::uintptr_t>(mic_close);
    foreground_user=7;user_rc=0;mic_opens=closes=0;mic_close_failures=0;sent.clear();
    assert(r.update_audio()&&mic_opens==0); // Default-closed before any core grant.
    std::uint8_t generation[]={9,0,0,0,7,0,0,0,1,0,0,0};
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in==23&&mic_opens==1);
    // Physical foreground changes alone cannot disturb effective-owner capture.
    foreground_user=99;
    assert(r.update_audio()&&r.in==23&&mic_opens==1);
    assert(RelayWorker::frame(&r,'C',0,generation,12));
    mic_close_failures=1;sent.clear();
    assert(r.update_audio()&&r.in==-1&&closes==2);
    assert(sent.size()==12&&sent[0]=='S'&&!(sent[1]&2));
    assert(sent[4]=='A'&&sent[8]==9); // ACK follows successful close, carries generation.
    sent.clear();assert(r.update_audio()&&sent.empty()&&mic_opens==1);
    assert(!RelayWorker::frame(&r,'C',2,nullptr,0)); // Legacy control cannot grant capture.
    assert(!RelayWorker::frame(&r,'C',2,generation,4));
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in==23&&mic_opens==2);
    assert(r.close_audio()&&r.in==-1);
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in==23);
    mic_close_failures=-1;sent.clear();logs.clear();
    unsigned before=closes;
    assert(RelayWorker::frame(&r,'C',0,generation,12));
    assert(r.update_audio()&&r.in==-1&&closes==before+3);
    assert(sent.size()==12&&sent[4]=='A'&&sent[8]==9);
    assert(logs.back().find("treating as closed")!=std::string::npos);
    // Disconnect/teardown releases output too, even when all mic closes fail.
    r.in=23;r.out=18;before=closes;
    assert(r.close_audio()&&r.in==-1&&r.out==-1&&closes==before+4);
    mic_close_failures=0;
    // R14-3: failed availability is reannounced on the same socket after backoff.
    r.unavailable=true;r.mic_retry_at=UINT64_MAX;sent.clear();
    assert(r.update_audio()&&r.unavailable&&sent.empty());
    r.mic_retry_at=0;assert(r.update_audio()&&!r.unavailable&&!sent.empty());
    r.mic_ack_pending=true;r.mic_generation=123;
    r.reset_link();sent.clear();
    assert(!r.mic_ack_pending&&!r.mic_generation&&r.update_audio()&&sent.empty());
    // Real failed open reports unavailable; retry announces recovery on same link.
    mic_open_result=-1;assert(RelayWorker::frame(&r,'C',2,generation,12));sent.clear();
    assert(r.update_audio()&&r.unavailable&&r.in<0);
    const unsigned failed_opens=mic_opens;
    assert(!(r.wanted&2));
    mic_open_result=23;r.mic_retry_at=0;
    assert(r.update_audio()&&!r.unavailable&&r.in<0&&mic_opens==failed_opens);
    assert(r.update_audio()&&r.in<0&&mic_opens==failed_opens);
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in==23&&mic_opens==failed_opens+1);
    // New core identity closes old AudioIn before opening the next owner.
    expected_mic_user=8;generation[4]=8;generation[8]=2;
    unsigned old_closes=closes;const unsigned old_opens=mic_opens;
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in==23&&closes==old_closes+1&&mic_opens==old_opens+1);
    // Even a reused uid with a new generation reopens, dropping stale identity.
    ++generation[8];old_closes=closes;
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&closes==old_closes+1);
    for(unsigned i=4;i<8;i++)generation[i]=255;
    old_closes=closes;
    assert(RelayWorker::frame(&r,'C',2,generation,12));
    assert(r.update_audio()&&r.in<0&&closes==old_closes+1);
    r.wanted=0;assert(r.update_audio()&&r.in<0);
    r.fd=-1;
}
static int join_calls,join_result,create_calls;
static int create(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*){++create_calls;return 0;}
static int join(pthread_t,void**){++join_calls;return join_result;}
static void teardown_result(){
    RelayWorker worker;worker.started=true;worker.done=false;
    worker.fd=42;worker.in=23;worker.out=18;
    request.functions[RelayThreadJoin]=reinterpret_cast<std::uintptr_t>(join);
    assert(!worker.finish()&&worker.stop.load()&&!join_calls);
    assert(worker.started&&worker.fd==42&&worker.in==23&&worker.out==18);
    const auto saved=request;
    for(unsigned i=AudioOutInit;i<FunctionCount;i++)request.functions[i]=1;
    request.functions[RelayThreadCreate]=reinterpret_cast<std::uintptr_t>(create);
    worker.start();assert(!create_calls&&worker.started&&!worker.done.load());
    RelayWorker no_raw_user;request.functions[UserGetForegroundUser]=0;
    no_raw_user.start();assert(create_calls==1&&no_raw_user.started);
    request=saved;
    worker.done=true;join_result=-1;
    assert(!worker.finish()&&join_calls==1&&worker.started);
    join_result=0;assert(worker.finish()&&join_calls==2&&!worker.started);
    // done means run() exited, including bounded retirement of a revoked handle.
    RelayWorker exited;exited.stop=true;exited.in=23;
    mic_close_failures=-1;const unsigned before=closes;
    exited.run();
    assert(exited.done.load()&&exited.in==-1&&closes==before+3);
    mic_close_failures=0;
}

}
static unsigned frames,play_bytes;
static int frame(void*,std::uint8_t type,std::uint8_t flags,const std::uint8_t*,unsigned n){
    ++frames;
    if(type=='C')assert(flags==3&&n==0);
    if(type=='P'){assert(n%4==0);play_bytes+=n;}
    return 1;
}
static void framing(){
    // Fragment every boundary; unknown frames must not desynchronize subsequent PCM.
    const std::uint8_t wire[]={'C',3,0,0,'?',0,3,0,1,2,3,'P',0,4,0,1,0,2,0};
    for(unsigned split=0;split<=sizeof wire;split++){
        voice_relay_parser parser{};frames=play_bytes=0;
        assert(voice_relay_feed(&parser,wire,split,frame,nullptr));
        assert(voice_relay_feed(&parser,wire+split,sizeof wire-split,frame,nullptr));
        assert(frames==3&&play_bytes==4&&parser.used==0);
    }
    voice_relay_parser parser{};frames=0;
    for(auto byte:wire)assert(voice_relay_feed(&parser,&byte,1,frame,nullptr));
    assert(frames==3);
    const std::uint8_t oversized[]={'P',0,1,16};
    assert(!voice_relay_feed(&parser,oversized,sizeof oversized,frame,nullptr));
    // A caller that keeps feeding after the error must not write past the payload buffer.
    assert(parser.used==0&&parser.length==0);
    std::vector<std::uint8_t> more(VOICE_RELAY_MAX+16,0);
    voice_relay_feed(&parser,more.data(),more.size(),frame,nullptr);
    assert(parser.used<=4+VOICE_RELAY_MAX);
}
static std::vector<std::uint8_t> ramp(unsigned n){
    std::vector<std::uint8_t> bytes(n*4);
    for(unsigned i=0;i<n;i++)for(unsigned c=0;c<2;c++){
        const auto v=std::uint16_t(c?-(int)i:(int)i);
        bytes[4*i+2*c]=v&255;bytes[4*i+2*c+1]=v>>8;
    }
    return bytes;
}
static void drift(){
    overlay::RelayAudio audio;
    auto bytes=ramp(12000);std::int16_t out[512];
    audio.push(bytes.data(),2560*4);
    assert(audio.render(out)&&audio.ratio()==65536&&audio.count==2304);
    for(unsigned i=0;i<256;i++){assert(out[2*i]==int(i));assert(out[2*i+1]==-int(i));}
    audio.clear();audio.push(bytes.data(),6000*4);
    std::int16_t previous=-1;bool fractional=false;
    for(unsigned grain=0;grain<10;grain++){
        const unsigned head=audio.head,phase=audio.phase;
        assert(audio.render(out));
        // First sample retains the previous grain's fractional source position.
        assert(out[0]==int(head+(phase>>16)));
        assert(out[0]>previous&&out[0]<=previous+2);
        for(unsigned i=1;i<256;i++){
            assert(out[2*i]>=out[2*i-2]&&out[2*i]<=out[2*i-2]+2);
            assert(out[2*i+1]==-out[2*i]||out[2*i+1]==-out[2*i]-1);
        }
        previous=out[510];fractional|=audio.phase!=0;
    }
    assert(fractional&&audio.count<6000-2560&&audio.ratio()<65536);
    // Returning below target switches to 1:1, preserving fractional phase.
    while(audio.count>overlay::RelayAudio::target)audio.render(out);
    unsigned phase=audio.phase;audio.render(out);
    assert(audio.ratio()==65536&&audio.phase==phase);
    audio.clear();audio.push(bytes.data(),unsigned(bytes.size()));
    assert(audio.count==audio.capacity);
    audio.render(out);assert(out[0]==2400); // Oldest 50 ms discarded at cap.
    audio.clear();assert(audio.render(out)&&!audio.primed);
    for(auto sample:out)assert(sample==0);
}
static void priming(){
    overlay::RelayAudio audio;auto bytes=ramp(3000);std::int16_t out[512]; // ramp covers the 2560-frame prime
    audio.push(bytes.data(),2559*4);
    assert(audio.render(out)&&!audio.primed&&audio.count==2559);
    for(auto sample:out)assert(sample==0);
    audio.push(bytes.data(),4);
    assert(audio.render(out)&&audio.primed&&audio.count==2304);
    assert(out[2]==1);
    for(unsigned i=0;i<9;i++)assert(audio.render(out));
    assert(!audio.count&&!audio.primed); // Exact grain boundary: no dropout.
    audio.push(bytes.data(),960*4);
    assert(audio.render(out)&&!audio.primed&&audio.count==960);
    for(auto sample:out)assert(sample==0);
    audio.push(bytes.data(),1700*4);
    for(unsigned i=0;i<10;i++)assert(audio.render(out));
    assert(!audio.render(out)&&!audio.primed&&!audio.count); // One mid-grain dropout.
    assert(audio.render(out)); // Idle silence does not count again.
    audio.push(bytes.data(),2560*4);assert(audio.render(out)&&audio.primed);
    audio.clear();assert(!audio.primed);
    // Fractional drift phase must not strand the last frame and prevent re-priming.
    audio.push(bytes.data(),2560*4);audio.phase=32768;
    for(unsigned i=0;i<11;i++)assert(audio.render(out));
    assert(!audio.count&&!audio.primed);
}
static void jitter(){
    overlay::RelayAudio audio;auto bytes=ramp(960);std::int16_t out[512];
    // Fixed 20 ms source cadence; arrival offsets span -10..+10 ms.
    const int offsets[]={0,480,0,-480,0};
    unsigned burst=0,played=0,primes=0;
    for(int at=0;at<48000*10;at+=256){
        while(int(burst*960)+offsets[burst%5]<=at){
            audio.push(bytes.data(),unsigned(bytes.size()));++burst;
        }
        const bool primed=audio.primed;
        assert(audio.render(out));
        if(!primed&&audio.primed)++primes;
        if(audio.primed)++played;
    }
    assert(played>1800&&primes==1);
}
// R12-3: overlay::read_file and overlay::read_regular must reject FIFOs without blocking.
static void protocol_fifo_nonblocking(){
    char dir[]="/tmp/overlay-proto-fifo-XXXXXX";
    assert(mkdtemp(dir));
    char fifo[256];
    assert(overlay::path(fifo,sizeof fifo,dir,"status.bin"));
    assert(mkfifo(fifo,0600)==0);
    overlay::Status st{};
    char raw[64];
    std::size_t got=0;
    alarm(2);
    assert(!overlay::read_file(dir,"status.bin",st));
    assert(!overlay::read_regular(fifo,raw,sizeof raw,got,false));
    alarm(0);
    assert(unlink(fifo)==0&&rmdir(dir)==0);
}
int main(){relay_test::hook_diagnostics();relay_test::ports();relay_test::mic_ownership();relay_test::bounded_connect();relay_test::protocol_skew();relay_test::teardown_result();framing();drift();priming();jitter();protocol_fifo_nonblocking();puts("PASS: relay MAIN-only safety, failure and reopen, fragmented/unknown/oversize frames, Q16 drift, phase continuity, queue cap, priming, jitter, dropout-only underruns");}
