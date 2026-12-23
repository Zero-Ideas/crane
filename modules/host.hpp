#pragma once
// The host side of the module ABI (module.h), shared by the desktop, the launcher CLI and the tests so all three
// load modules the same way. The launcher installs modules into <feature root>/modules/<id>/<sha256>/<file> and
// writes <feature root>/modules/<id>/active.json when a feature becomes active; features.json's revision changes
// with every committed apply, so a host only rereads the records when that number moves.
// Include imgui.h before this header to get useImGui().
#include "module.h"
#include "json.hpp"
#include <sodium.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace crane::modules {
namespace fs=std::filesystem;
using json=nlohmann::json;

// The release set this build ships. admin has no library of its own: it switches on owner tools in networks.
struct Bundled { const char *id,*library,*requires_,*grant,*title; };
inline constexpr Bundled catalog[]={
    {"packages","crane_module_packages","","Manage per-user applications","Packages"},
    {"studio","crane_module_studio","packages","Build and sign releases","Studio"},
    {"networks","crane_module_networks","","Keep network replicas","Networks"},
    {"admin","crane_module_networks","networks","Manage owned networks","Administration"},
};
inline const Bundled* bundled(const std::string& id){
    for(auto& b:catalog)if(id==b.id)return &b;
    return nullptr;
}
inline bool providesLibrary(const Bundled& b){return std::string(b.id)==std::string(b.library).substr(13);}   // "crane_module_<id>"
inline std::string fileName(const Bundled& b){
#ifdef _WIN32
    return std::string(b.library)+".dll";
#elif defined(__APPLE__)
    return std::string(b.library)+".dylib";
#else
    return std::string(b.library)+".so";
#endif
}
// Which feature serves a launcher command. Empty: the launcher handles it itself.
inline std::string ownerOf(const std::string& cmd){
    if(cmd.starts_with("network-"))return "networks";
    for(auto s:{"github-export","publish-native","validate","build","publish","test","preview","init","promote","withdraw","studio-projects","studio-save","studio-remove","studio-publish"})
        if(cmd==s)return "studio";
    for(auto s:{"refresh-subscriptions","unsubscribe","list","launch","verify","uninstall","activate","review","subscribe","install","updates","published","shortcuts","share","unshare","newest","follow","repair","reshare","unreshare","shares","share-serve","review-code"})
        if(cmd==s)return "packages";
    return {};
}

inline std::string toHex(const unsigned char* d,size_t n){
    std::string out(n*2+1,'\0');sodium_bin2hex(out.data(),out.size(),d,n);out.pop_back();return out;
}
inline bool isDigest(const std::string& s){return s.size()==64&&s.find_first_not_of("0123456789abcdef")==s.npos;}
// Hashes an open stream. Callers keep the file open (and on Windows locked against writers) until it is loaded.
inline std::string sha256(std::istream& in){
    crypto_hash_sha256_state st;crypto_hash_sha256_init(&st);
    std::vector<char> buf(1<<16);
    while(in){in.read(buf.data(),buf.size());crypto_hash_sha256_update(&st,(const unsigned char*)buf.data(),size_t(in.gcount()));}
    unsigned char d[32];crypto_hash_sha256_final(&st,d);return toHex(d,32);
}
inline std::string sha256File(const fs::path& p){
    std::ifstream in(p,std::ios::binary);
    if(!in)throw std::runtime_error("Cannot read "+p.filename().string());
    return sha256(in);
}

struct Record { std::string id,file,sha256,version; fs::path library; };
inline fs::path recordFile(const fs::path& root,const std::string& id){return root/"modules"/id/"active.json";}
// The active record of a library-backed feature, or nothing. Never trusts names it did not expect.
inline std::optional<Record> activeRecord(const fs::path& root,const std::string& id){
    auto b=bundled(id);
    if(!b||!providesLibrary(*b))return std::nullopt;
    std::ifstream in(recordFile(root,id),std::ios::binary);
    if(!in)return std::nullopt;
    auto doc=json::parse(in,nullptr,false);
    if(!doc.is_object()||doc.value("file","")!=fileName(*b)||!isDigest(doc.value("sha256","")))
        throw std::runtime_error("The "+std::string(b->title)+" record is damaged. Apply the feature again in the launcher.");
    Record r{id,doc["file"],doc["sha256"],doc.value("version","")};
    r.library=root/"modules"/id/r.sha256/r.file;
    return r;
}

// One attached module. Detaches and unloads on destruction, so destroy it only between frames.
class Library {
#ifdef _WIN32
    HMODULE handle=nullptr;
#else
    void* handle=nullptr;
#endif
    const CraneModule* api_=nullptr;
    bool attached=false;
public:
    std::string id,sha256;
    const CraneModule& api() const {return *api_;}
    // Modules built with page draw into a tab of the desktop; older ones keep their menu and windows.
    bool hasPage() const {return api_->size>=offsetof(CraneModule,page)+sizeof(api_->page)&&api_->page;}
    // Verifies the bytes against the record while holding the file against writers, then loads and attaches it.
    Library(const Record& r,const CraneHost& host):id(r.id),sha256(r.sha256){
        auto name=r.library.filename().string();
#ifdef _WIN32
        // No write sharing: the file cannot change between the hash and LoadLibrary.
        HANDLE pin=CreateFileW(r.library.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
        if(pin==INVALID_HANDLE_VALUE)throw std::runtime_error("Module file missing: "+name+". Apply the feature again in the launcher.");
        struct Close{HANDLE h;~Close(){CloseHandle(h);}} closer{pin};
#endif
        if(sha256File(r.library)!=r.sha256)throw std::runtime_error("Module file changed on disk: "+name+". Apply the feature again in the launcher.");
#ifdef _WIN32
        handle=LoadLibraryExW(r.library.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!handle)throw std::runtime_error("Cannot load "+name+" (error "+std::to_string(GetLastError())+")");
        auto entry=reinterpret_cast<CraneModuleEntry>(GetProcAddress(handle,"crane_module"));
#else
        handle=dlopen(r.library.c_str(),RTLD_NOW|RTLD_LOCAL);
        if(!handle)throw std::runtime_error("Cannot load "+name);
        auto entry=reinterpret_cast<CraneModuleEntry>(dlsym(handle,"crane_module"));
#endif
        try{
            if(!entry)throw std::runtime_error(name+" is not a Crane module");
            api_=entry(CRANE_MODULE_ABI);
            if(!api_||api_->abi!=CRANE_MODULE_ABI||api_->size<offsetof(CraneModule,page)||!api_->id||r.id!=api_->id)
                throw std::runtime_error(name+" needs a different Crane version");
            if(api_->attach(&host)!=0)throw std::runtime_error(std::string(api_->title)+": "+api_->lastError());
            attached=true;
        }catch(...){unload();throw;}
    }
    Library(const Library&)=delete;
    Library& operator=(const Library&)=delete;
    ~Library(){if(attached)api_->detach();unload();}
    void unload(){
#ifdef _WIN32
        if(handle)FreeLibrary(handle);
#else
        if(handle)dlclose(handle);
#endif
        handle=nullptr;
    }
    // Runs a launcher command in the module. Throws with the module's message on failure.
    json command(const std::vector<std::string>& args){
        const char* out=nullptr;
        int rc=api_->command(json(args).dump().c_str(),&out);
        auto reply=json::parse(out?out:"",nullptr,false);
        if(!reply.is_object())throw std::runtime_error(std::string(api_->title)+" returned an invalid reply");
        if(rc!=0||!reply.value("ok",false))throw std::runtime_error(reply.value("error",std::string("Command failed")));
        return reply.contains("result")?reply["result"]:json();
    }
};

// Keeps the attached set in step with the feature profile.
class Host {
    std::string featureHome,engineHome;
    CraneHost host{};
    int64_t revision=-1;
    static int active(void* self,const char* id){
        auto* h=static_cast<Host*>(self);return id&&h->enabled.count(id)?1:0;
    }
    static int call(void* self,const char* args,const char** result){
        thread_local std::string reply;
        try{
            auto a=json::parse(args?args:"").get<std::vector<std::string>>();
            if(a.empty())throw std::runtime_error("Choose a command");
            auto owner=ownerOf(a.front());
            auto* lib=static_cast<Host*>(self)->find(owner);
            auto* b=bundled(owner);
            if(!lib)throw std::runtime_error(std::string(b?b->title:"That module")+" is not installed. Add it under Settings > Add or remove modules.");
            reply=json{{"ok",true},{"result",lib->command(a)}}.dump();
            *result=reply.c_str();return 0;
        }catch(const std::exception& e){
            reply=json{{"ok",false},{"error",e.what()}}.dump();*result=reply.c_str();return 1;
        }
    }
public:
    fs::path root;
    std::set<std::string> enabled;                 // installed and not disabled, as of the last scan
    std::vector<std::unique_ptr<Library>> loaded;  // in catalog order
    std::vector<std::string> problems;             // short sentences for the UI. Never fatal
    Host(fs::path featureRoot,const fs::path& engine):root(std::move(featureRoot)){
        auto u=root.u8string(),e=engine.u8string();
        featureHome.assign(u.begin(),u.end());engineHome.assign(e.begin(),e.end());
        host.abi=CRANE_MODULE_ABI;host.size=sizeof host;
        host.featureHome=featureHome.c_str();host.engineHome=engineHome.c_str();
        host.user=this;host.featureActive=active;host.run=call;
    }
    Host(const Host&)=delete;
    Host& operator=(const Host&)=delete;
    ~Host(){while(!loaded.empty())loaded.pop_back();}   // detach in reverse order
    CraneHost& abi(){return host;}
    Library* find(const std::string& id){
        for(auto& l:loaded)if(l->id==id)return l.get();
        return nullptr;
    }
    // Rereads features.json and, when its revision moved (or `force`), detaches what was switched off and attaches
    // what was switched on. Returns true when the attached set may have changed. Call it only between frames.
    bool rescan(bool force=false){
        json doc;
        try{
            std::ifstream in(root/"features.json",std::ios::binary);
            doc=in?json::parse(in,nullptr,false):json::object();
            if(!doc.is_object())throw std::runtime_error("Feature settings are unreadable. Open the launcher to repair them.");
        }catch(const std::exception& e){problems={e.what()};return false;}
        auto now=doc.value("revision",int64_t(0));
        if(now==revision&&!force)return false;
        revision=now;problems.clear();
        std::set<std::string> on,off;
        auto installed=doc.value("installed",json::object());   // a named copy: items() must not outlive it
        if(installed.is_object())for(auto& [id,v]:installed.items())on.insert(id);
        for(auto& v:doc.value("disabled",json::array()))if(v.is_string())off.insert(v.get<std::string>());
        enabled.clear();
        for(auto& id:on)if(!off.count(id))enabled.insert(id);
        std::vector<std::unique_ptr<Library>> keep;
        for(auto& b:catalog){
            if(!providesLibrary(b))continue;
            std::optional<Record> record;
            if(enabled.count(b.id)){
                try{
                    record=activeRecord(root,b.id);
                    if(!record)problems.push_back(std::string(b.title)+" is enabled but not installed. Apply it again in the launcher.");
                }catch(const std::exception& e){problems.push_back(e.what());}
            }
            std::unique_ptr<Library> current;
            for(auto& l:loaded)if(l&&l->id==b.id)current=std::move(l);
            if(current&&record&&record->sha256==current->sha256){keep.push_back(std::move(current));continue;}
            current.reset();   // switched off or replaced by a different build: detach before the new one attaches
            if(record){
                try{keep.push_back(std::make_unique<Library>(*record,host));}
                catch(const std::exception& e){problems.push_back(e.what());}
            }
        }
        loaded=std::move(keep);
        return true;
    }
};

#ifdef IMGUI_VERSION
// Lends this binary's ImGui context and allocator to modules. Call after ImGui::CreateContext.
inline void useImGui(CraneHost& h){
    ImGuiMemAllocFunc alloc;ImGuiMemFreeFunc release;void* user;
    ImGui::GetAllocatorFunctions(&alloc,&release,&user);
    h.imguiContext=ImGui::GetCurrentContext();h.imguiAlloc=alloc;h.imguiFree=release;h.imguiAllocUser=user;
    h.imguiVersion=IMGUI_VERSION;
    uint32_t layout[6]={sizeof(ImGuiIO),sizeof(ImGuiStyle),sizeof(ImVec2),sizeof(ImVec4),sizeof(ImDrawVert),sizeof(ImDrawIdx)};
    std::copy(layout,layout+6,h.imguiLayout);
}
#endif
}
