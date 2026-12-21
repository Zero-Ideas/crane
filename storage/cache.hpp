#pragma once
#include "crane.hpp"
#include <ctime>
#ifdef _WIN32
#include <windows.h>
#endif

namespace crane {
inline std::string localDate(std::time_t time){
    std::tm t{};
#ifdef _WIN32
    if(localtime_s(&t,&time))return "-";
#else
    if(!localtime_r(&time,&t))return "-";
#endif
    char buf[32];
    return std::strftime(buf,sizeof buf,"%Y-%m-%d %H:%M",&t)?buf:"-";
}

inline bool linked(const fs::path& p){
#ifdef _WIN32
    return (GetFileAttributesW(p.c_str())&FILE_ATTRIBUTE_REPARSE_POINT)!=0;
#else
    return fs::is_symlink(fs::symlink_status(p));
#endif
}

template<class Visit>
bool listDirectory(const fs::path& dir,Visit visit){
    try{
        if(linked(dir))return false;
        for(const auto& item:fs::directory_iterator(dir)){
            if(linked(item.path()))continue;
            bool folder=item.is_directory();
            if(!folder&&!item.is_regular_file())continue;
            auto stamp=item.last_write_time();
            auto time=std::chrono::system_clock::now()+(stamp-fs::file_time_type::clock::now());
            visit(item.path().filename(),folder,folder?0:item.file_size(),
                  std::chrono::system_clock::to_time_t(std::chrono::time_point_cast<std::chrono::system_clock::duration>(time)));
        }
        return true;
    }catch(const fs::filesystem_error&){return false;}
}

struct Delivery {
    struct Entry {
        std::string name,type,modified;
        uint64_t bytes;
        bool folder;
    };
    fs::path dir;
    std::time_t time;
    std::vector<Entry> entries;
    uint64_t bytes=0;
    size_t files=0;
    bool loaded=false,complete=true;

    void load(){
        if(loaded)return;
        loaded=true;
        Paths pending{fs::path{}};
        while(!pending.empty()){
            auto parent=std::move(pending.back());pending.pop_back();
            if(!listDirectory(parent.empty()?dir:dir/parent,[&](const fs::path& name,bool folder,uint64_t size,std::time_t modified){
                auto rel=parent/name;
                if(folder)pending.push_back(rel);
                else {++files;bytes+=size;}
                auto type=folder?"Folder":rel.has_extension()?utf8(rel.extension()):"File";
                entries.push_back({utf8(rel),type,localDate(modified),size,folder});
            }))complete=false;
        }
        std::sort(entries.begin(),entries.end(),[](auto& a,auto& b){return a.name<b.name;});
    }
};

inline bool readCache(const fs::path& root,std::vector<Delivery>& history){
    history.clear();
    bool ok=listDirectory(root,[&](const fs::path& name,bool folder,uint64_t,std::time_t modified){
        if(folder&&utf8(name).starts_with("Crane-"))
            history.push_back({root/name,modified});
    });
    std::sort(history.begin(),history.end(),[](auto& a,auto& b){
        return a.time>b.time;
    });
    return ok;
}
}
