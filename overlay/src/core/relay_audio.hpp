// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstring>
namespace overlay {
// 200 ms cap, stereo frames. Q16 source phase survives grain boundaries.
struct RelayAudio {
    // 53 ms before playing: remote voices reach the core unevenly; 32 ms ran dry mid-speech.
    static constexpr unsigned capacity=9600,target=3584,prime=2560;
    std::int16_t pcm[capacity*2]{};
    unsigned head=0,count=0,phase=0,step=65536;
    bool primed=false;
    void clear(){head=count=phase=0;step=65536;primed=false;}
    void push(const std::uint8_t* bytes,unsigned n){
        for(unsigned i=0;i+3<n;i+=4){
            if(count==capacity){head=(head+1)%capacity;--count;}
            const unsigned at=(head+count)%capacity;
            for(unsigned c=0;c<2;c++)pcm[2*at+c]=std::int16_t(bytes[i+2*c]|unsigned(bytes[i+2*c+1])<<8);
            ++count;
        }
    }
    unsigned ratio()const{return unsigned((std::uint64_t(65536)*65536)/step);}
    // False only for a primed stream running dry mid-grain, not idle priming silence.
    bool render(std::int16_t* out){
        if(!primed){
            if(count<prime){std::memset(out,0,512*sizeof *out);return true;}
            primed=true;
        }
        unsigned wanted=65536;
        if(count>target){
            const unsigned extra=count-target;
            wanted=65865+(extra>4096?4096:extra)*535/4096; // 1.005..1.013 input/output
        }
        if(count<=target)step=65536;
        else step=unsigned(int(step)+(int(wanted)-int(step))/16);
        bool full=true;
        for(unsigned i=0;i<256;i++){
            if(!count){out[2*i]=out[2*i+1]=0;full=false;continue;}
            const unsigned next=(head+1)%capacity;
            for(unsigned c=0;c<2;c++){
                const int a=pcm[2*head+c],b=count>1?pcm[2*next+c]:a;
                out[2*i+c]=std::int16_t(a+((std::int64_t(b-a)*phase)>>16));
            }
            phase+=step;unsigned take=phase>>16;phase&=65535;
            if(take>count)take=count;
            head=(head+take)%capacity;count-=take;
            if(!count){phase=0;primed=false;}
        }
        return full;
    }
};
}
