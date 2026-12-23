#pragma once
// Helpers shared by the launcher and the feature modules. Header only: every binary compiles its own copy, because
// modules and the launcher do not share a C runtime (modules/module.h).
#include "author.hpp"
#include "https.hpp"
#include "reader.hpp"
#include "codec.hpp"
#include "store.hpp"
#include "json.hpp"
#include <sodium.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
namespace console {
using json=nlohmann::json;
namespace fs=std::filesystem;
namespace release=crane::release;
namespace tuf=crane::tuf;
using Args=std::vector<std::string>;
static void check(bool ok,const std::string& why){if(!ok)throw std::runtime_error(why);}
static std::string utf8(const fs::path& p){auto u=p.u8string();return {(const char*)u.data(),u.size()};}
static std::string read(const fs::path& p,size_t limit=512000){
    std::ifstream in(p,std::ios::binary);std::error_code e;
    // Being replaced at this very moment (see save)?
    for(int tries=0;!in&&tries<25&&fs::is_regular_file(p,e);++tries){
        std::this_thread::sleep_for(std::chrono::milliseconds(20));in.clear();in.open(p,std::ios::binary);
    }
    check(bool(in),"Cannot open "+p.string());
    auto size=fs::file_size(p,e);
    std::string out(size_t(std::min<uintmax_t>(e?limit:size,limit))+1,'\0');
    in.read(out.data(),out.size());
    check(!in.bad()&&size_t(in.gcount())<out.size(),"File unreadable or too large");
    out.resize(in.gcount());return out;
}
static void save(const fs::path& p,const json& j){
    fs::create_directories(p.parent_path());
    auto tmp=p;tmp+="."+std::to_string(randombytes_random())+".tmp";
    release::createPrivate(tmp,j.dump(2));
    // Windows refuses to replace a file while something reads it. That passes in moments.
    std::error_code e;
    for(int tries=0;;++tries){
        fs::rename(tmp,p,e);if(!e)return;
        if(tries>=100)break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::error_code gone;fs::remove(tmp,gone);
    throw fs::filesystem_error("Cannot save",p,e);
}
static bool token(const std::string& s){
    return !s.empty()&&s.size()<=96&&s.front()!='.'&&s.find("..")==s.npos&&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")==s.npos;
}
// Positional arguments with the checks every command applies.
struct Params {
    const Args& a;
    std::string arg(size_t i) const {check(i<a.size()&&!a[i].empty(),"Missing argument "+std::to_string(i));return a[i];}
    fs::path file(size_t i) const {return fs::absolute(fs::u8path(arg(i)));}
    std::string id(size_t i) const {auto s=arg(i);check(token(s),"Invalid identifier");return s;}
};
// Holds a capability lease for the length of one command, so the launcher, the desktop and the CLI never run
// conflicting work on the same profile at once.
struct Lease {
    std::unique_ptr<tuf::Store> lock;
    Lease(const fs::path& home,const std::string& capability):lock(std::make_unique<tuf::Store>(home/"leases"/capability)){
        try{lock->lock();}catch(const tuf::Error&){throw std::runtime_error(capability+" is busy or unavailable. Retry after the current operation finishes.");}
    }
};
// Opens "crane:<package code>" locations. Set by the Packages module, the only one that can.
inline std::unique_ptr<release::Remote> (*openCode)(const std::string& code)=nullptr;
static bool isCode(const std::string& where){return where.starts_with("crane:");}
static bool isRemote(const std::string& where){
    return where.starts_with("https://")||where.starts_with("github:")||where.starts_with("http://127.0.0.1:")||isCode(where);
}
static std::unique_ptr<release::Remote> openRemote(const std::string& where){
    if(!isCode(where))return std::make_unique<release::Https>(where);
    check(openCode,"Package codes need the Packages module");
    return openCode(where.substr(6));
}
// A signed repository named on the command line: a local folder, an https:// or github: location, or a package code, pinned to a
// root the user provisioned out of band. Members are declared in the order they are built.
struct Opened {
    std::string location;
    tuf::Anchor anchor;
    std::string root;
    bool online;
    fs::path directory;
    release::DirSource local;
    release::DirTargets blobs;
    std::unique_ptr<release::Remote> remote;
    tuf::Source& metadata;
    release::TargetSource& targets;
    std::unique_ptr<tuf::Repository> repo;
    tuf::Session session;
    release::ReleaseReader reader;
    Opened(const std::string& where,const fs::path& anchorFile,const fs::path& trust)
        :Opened(where,tuf::Anchor{read(anchorFile)},trust){}
    Opened(const std::string& where,tuf::Anchor trusted,const fs::path& trust)
        :location(where),anchor(std::move(trusted)),root(tuf::identityOf(anchor)),
         online(isRemote(where)),
         directory(online?fs::path{}:fs::absolute(fs::u8path(where))),
         local(directory/"metadata"),blobs(directory/"targets"),
         remote(online?openRemote(where):nullptr),
         metadata(remote?static_cast<tuf::Source&>(*remote):local),
         targets(remote?static_cast<release::TargetSource&>(*remote):blobs),
         repo(release::openRepository({release::Domain::Test,trust,anchor,{}},metadata)),
         session(repo->refresh()),reader(*repo,targets,release::detectHost()){}
};
}
