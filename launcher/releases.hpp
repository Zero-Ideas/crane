#pragma once
// Release sets. One set is every file of one Crane version for one OS and CPU, in one folder with a release.json:
//   releases/<os>/<cpu>/release.json   {"schema":1,"version":"0.1.0","os":"windows","arch":"x64","files":{name:{sha256,length}}}
// The launcher looks in releases/<os>/<cpu>/ beside itself and in the current folder, and in the sets it downloaded
// from the update channel into <launcher home>/releases/<os>/<cpu>/<version>/. The newest complete set is active:
// Crane starts from it and modules install from it.
#include "shared.hpp"
#include "crane_trust.hpp"
#include <SDL3/SDL.h>
#include <optional>
#include <map>
namespace console {

struct ReleaseFile { std::string sha256; uint64_t length=0; };
struct ReleaseSet {
    fs::path dir;
    std::string version;
    std::map<std::string,ReleaseFile> files;
    bool downloaded=false;
    bool has(const std::string& name) const {return files.count(name)>0;}
    fs::path file(const std::string& name) const {return dir/fs::u8path(name);}
};
static std::string platformPath(){auto h=release::detectHost();return h.os+"/"+h.arch;}
static fs::path platformDir(){auto h=release::detectHost();return fs::path(h.os)/h.arch;}
static fs::path executableDir(){auto base=SDL_GetBasePath();return base?fs::u8path(base):fs::path{};}
static bool plainFileName(const std::string& s){
    return token(s)&&s.find('/')==s.npos;
}
static bool isSha256(const std::string& s){return s.size()==64&&s.find_first_not_of("0123456789abcdef")==s.npos;}
// Parses and checks a release.json. Never trusts a name it would have to escape.
static ReleaseSet parseSet(const std::string& text,const fs::path& dir){
    auto doc=json::parse(text,nullptr,false);
    check(doc.is_object()&&doc.value("schema",0)==1,"Unreadable release.json");
    auto h=release::detectHost();
    check(doc.value("os","")==h.os&&doc.value("arch","")==h.arch,"release.json is for another platform");
    ReleaseSet s;s.dir=dir;s.version=doc.value("version","");
    check(token(s.version),"Invalid release version");
    (void)release::compareVersions(s.version,"0");
    auto files=doc.value("files",json::object());
    check(files.is_object()&&!files.empty(),"release.json lists no files");
    for(auto& [name,meta]:files.items()){
        check(plainFileName(name)&&meta.is_object()&&isSha256(meta.value("sha256","")),"Invalid file entry in release.json");
        s.files[name]={meta.value("sha256",""),meta.value("length",uint64_t(0))};
    }
    return s;
}
static std::optional<ReleaseSet> readSet(const fs::path& dir){
    std::error_code ec;
    if(!fs::is_regular_file(dir/"release.json",ec))return std::nullopt;
    try{return parseSet(read(dir/"release.json",256*1024),dir);}catch(const std::exception&){return std::nullopt;}
}
static fs::path downloadRoot(const fs::path& home){return home/"releases"/platformDir();}
static std::vector<ReleaseSet> releaseSets(const fs::path& home){
    std::vector<ReleaseSet> out;
    // The set beside the launcher, the launcher's own folder when it is started from inside a set, and the
    // releases folder of the folder it was started from.
    std::vector<fs::path> local{executableDir()/"releases"/platformDir(),executableDir()};
    std::error_code ec;
    auto cwd=fs::current_path(ec);
    if(!ec)local.push_back(cwd/"releases"/platformDir());
    std::vector<fs::path> seen;
    for(auto& d:local){
        if(std::any_of(seen.begin(),seen.end(),[&](auto& s){std::error_code e;return fs::equivalent(s,d,e);}))continue;
        if(auto s=readSet(d)){out.push_back(*s);seen.push_back(d);}
    }
    for(auto& e:fs::directory_iterator(downloadRoot(home),ec)){
        if(!e.is_directory()||!fs::exists(e.path()/"complete"))continue;
        if(auto s=readSet(e.path())){s->downloaded=true;out.push_back(*s);}
    }
    return out;
}
// The newest set. At the same version a local folder wins over a download.
static std::optional<ReleaseSet> activeSet(const fs::path& home){
    std::optional<ReleaseSet> best;
    for(auto& s:releaseSets(home)){
        if(!best){best=s;continue;}
        int c=release::compareVersions(s.version,best->version);
        if(c>0||(c==0&&best->downloaded&&!s.downloaded))best=s;
    }
    return best;
}

// Where updates come from: built in (releases/source.txt and releases/root.json at build time), or for tests and
// private channels CRANE_UPDATE_SOURCE (a folder, https:// or github:OWNER/REPO/TAG, or "off") with CRANE_UPDATE_ANCHOR.
struct UpdateSource { std::string location; tuf::Anchor anchor; };
static std::optional<UpdateSource> updateSource(){
    const char* env=std::getenv("CRANE_UPDATE_SOURCE");
    if(env&&std::string(env)=="off")return std::nullopt;
    if(env&&*env){
        const char* anchor=std::getenv("CRANE_UPDATE_ANCHOR");
        check(anchor&&*anchor,"CRANE_UPDATE_SOURCE needs CRANE_UPDATE_ANCHOR, the trusted root file");
        return UpdateSource{env,{read(fs::u8path(anchor))}};
    }
    if(!*crane_trust::source||!*crane_trust::root)return std::nullopt;
    return UpdateSource{crane_trust::source,{crane_trust::root}};
}
}
