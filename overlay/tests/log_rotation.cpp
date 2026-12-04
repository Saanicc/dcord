// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../src/core/log_rotation.hpp"
#include <cassert>
#include <cstdlib>
#include <string>

using namespace overlay;
static off_t size_of(const std::string& name){
    struct stat info{};assert(!stat(name.c_str(),&info));return info.st_size;
}
static std::string contents(const std::string& name){
    FILE* file=std::fopen(name.c_str(),"r");assert(file);
    char text[32]{};const auto length=std::fread(text,1,sizeof text,file);
    assert(!std::ferror(file));assert(!std::fclose(file));return {text,length};
}
int main(){
    char directory[]="/tmp/overlay-log-test-XXXXXX";assert(mkdtemp(directory));
    const char* names[]={"overlay-worker","overlay-loader","dcord-overlay-resolve","dcord-overlay-observe",
        "dcord-overlay-widget","dcord-overlay-input","dcord-overlay-restart",
        "dcord-overlay-service","dcord-overlay-audioprobe"};
    assert(!rotate_log(nullptr,"/missing/optional.log"));
    for(const auto* name:names){
        const std::string base=std::string(directory)+"/"+name;
        const auto active=base+".log",previous=base+".prev.log";
        FILE* file=std::fopen(active.c_str(),"a");assert(file);
        // At and below the limit, append without rotation. Crossing it rotates
        // before the next line, matching both persistent and per-line streams.
        assert(!ftruncate(fileno(file),log_limit-1));
        assert(rotate_log(file,active.c_str())==file);
        assert(access(previous.c_str(),F_OK));
        assert(std::fputc('x',file)!=EOF);assert(!std::fflush(file));
        assert(size_of(active)==log_limit);
        assert(rotate_log(file,active.c_str())==file);
        assert(access(previous.c_str(),F_OK));
        assert(std::fputc('y',file)!=EOF);assert(!std::fflush(file));
        FILE* inherited=std::fopen(active.c_str(),"a");assert(inherited);
        file=rotate_log(file,active.c_str());assert(file);
        assert(size_of(previous)==log_limit+1);assert(size_of(active)==0);
        assert(std::fputs("fresh\n",file)>=0);assert(!std::fflush(file));
        assert(contents(active)=="fresh\n");
        // A stale loader fd must rejoin the active log, keeping the backup.
        inherited=rotate_log(inherited,active.c_str());assert(inherited);
        assert(std::fputs("peer\n",inherited)>=0);assert(!std::fclose(inherited));
        assert(contents(active)=="fresh\npeer\n");assert(size_of(previous)==log_limit+1);
        // Replace the existing backup and continue writing through the new fd.
        assert(!ftruncate(fileno(file),log_limit+2));
        file=rotate_log(file,active.c_str());assert(file);
        assert(size_of(previous)==log_limit+2);assert(size_of(active)==0);
        assert(std::fputs("next\n",file)>=0);assert(!std::fclose(file));
        file=std::fopen(active.c_str(),"a");assert(file);
        file=rotate_log(file,active.c_str());assert(file);
        assert(std::fputs("again\n",file)>=0);assert(!std::fclose(file));
        assert(contents(active)=="next\nagain\n");
        assert(!std::remove(previous.c_str()));
        // A failed rename keeps the existing stream usable.
        assert(!mkdir(previous.c_str(),0700));
        file=std::fopen(active.c_str(),"a");assert(file);
        assert(!ftruncate(fileno(file),log_limit+1));
        assert(rotate_log(file,active.c_str())==file);
        assert(std::fputc('z',file)!=EOF);assert(!std::fclose(file));
        assert(size_of(active)==log_limit+2);
        assert(!rmdir(previous.c_str()));assert(!std::remove(active.c_str()));
    }
    // R9-32: when reopening the active path fails (EISDIR obstacle works even as root),
    // rotate_log keeps the old stream usable and reopens the active path once cleared.
    {
        const std::string active=std::string(directory)+"/retry.log";
        const std::string previous=std::string(directory)+"/retry.prev.log";
        FILE* file=std::fopen(active.c_str(),"a");assert(file);
        assert(!ftruncate(fileno(file),log_limit+1));
        assert(!std::rename(active.c_str(),previous.c_str()));
        assert(!mkdir(active.c_str(),0700));
        assert(rotate_log(file,active.c_str())==file);
        assert(std::fputs("kept\n",file)>=0&&!std::fflush(file));
        assert(!rmdir(active.c_str()));
        // Active path is now missing after failed reopen: rotate_log must reopen it.
        FILE* reopened=rotate_log(file,active.c_str());assert(reopened);
        assert(std::fputs("fresh\n",reopened)>=0&&!std::fclose(reopened));
        assert(contents(active)=="fresh\n");
        assert(size_of(previous)==log_limit+6);
        assert(!std::remove(previous.c_str()));assert(!std::remove(active.c_str()));
    }
    assert(!rmdir(directory));
}
