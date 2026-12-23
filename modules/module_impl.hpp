#pragma once
// The module side of module.h. Each module's .cpp includes this once, derives from Feature and defines makeFeature().
// Everything here lives in the module's own image: its own C runtime heap, its own libsodium and its own copy of
// Dear ImGui, which borrows the host's context and allocator while attached.
#include "module.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "json.hpp"
#include "progress.hpp"
#include <sodium.h>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace crane::module {
namespace fs=std::filesystem;
using json=nlohmann::json;
using Args=std::vector<std::string>;
namespace ui=ImGui;

struct Feature {
    virtual ~Feature()=default;
    virtual json run(const Args& args)=0;   // one launcher command. Throws with a sentence for the user
    virtual void menu(){}
    virtual void draw(){}   // every frame: background work, and the floating window for hosts without tabs
    virtual void page(){}   // the tab's contents, inside the host's window
};
std::unique_ptr<Feature> makeFeature();     // defined by each module

inline const CraneHost* host=nullptr;
inline std::string attachError;
inline std::unique_ptr<Feature> feature;
inline fs::path featureHome,engineHome;
inline fs::path u8(const char* s){return fs::path(std::u8string((const char8_t*)s,std::strlen(s)));}
inline bool active(const char* id){return host&&host->featureActive&&host->featureActive(host->user,id)==1;}
inline bool hasUi(){return host&&host->imguiContext;}

// Runs another feature's command (Packages for Networks, say) through the host.
inline json callFeature(const Args& a){
    if(!host||!host->run)throw std::runtime_error("This Crane cannot run other modules' commands");
    const char* out=nullptr;
    int rc=host->run(host->user,json(a).dump().c_str(),&out);
    auto reply=json::parse(out?out:"",nullptr,false);
    if(!reply.is_object())throw std::runtime_error("Invalid reply from another module");
    if(rc!=0||!reply.value("ok",false))throw std::runtime_error(reply.value("error",std::string("Command failed")));
    return reply.contains("result")?reply["result"]:json();
}

// Runs one command at a time off the UI thread and hands the reply back on it. Shared by the module windows.
struct Runner {
    std::future<json> pending;
    Args sent;
    std::string status;
    crane::release::Progress* progress=nullptr;   // when set, commands report bytes and log lines to it
    bool busy() const {return pending.valid();}
    void send(Args args){
        if(pending.valid())return;
        sent=args;status="Working...";
        pending=std::async(std::launch::async,[args,p=progress]{crane::release::Reporting r(p);return feature->run(args);});
    }
    // True once, with the finished command in `sent` and its reply in `out`. Failures land in status.
    bool poll(json& out){
        if(!pending.valid()||pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return false;
        try{out=pending.get();status="Ready";return true;}
        catch(const std::exception& e){status=e.what();return false;}
    }
    ~Runner(){if(pending.valid())pending.wait();}   // detach joins: the library is unloaded right after
};

// The two-column section the desktop uses for its own panels: bordered, resizable, one column when narrow.
inline bool beginSection(const char* id,int columns=2){
    ui::PushStyleVar(ImGuiStyleVar_CellPadding,{10,8});
    bool narrow=ui::GetContentRegionAvail().x<47*ui::GetFontSize();
    if(ui::BeginTable(id,narrow?1:columns,ImGuiTableFlags_Borders|ImGuiTableFlags_Resizable|ImGuiTableFlags_SizingStretchSame))return true;
    ui::PopStyleVar();return false;
}
inline void endSection(){ui::EndTable();ui::PopStyleVar();}
inline void line(const std::string& text){ui::TextWrapped("%s",text.c_str());}
// Secondary text that wraps, in the stock disabled colour.
inline void note(const std::string& text){
    ui::PushStyleColor(ImGuiCol_Text,ui::GetStyleColorVec4(ImGuiCol_TextDisabled));ui::TextWrapped("%s",text.c_str());ui::PopStyleColor();
}
// A labelled full-width input, the way the desktop labels its join code box.
inline bool field(const char* label,char* buf,size_t size,const char* hint=""){
    ui::TextDisabled("%s",label);ui::SetNextItemWidth(-1);
    ui::PushID(label);bool edited=ui::InputTextWithHint("##field",hint,buf,size);ui::PopID();
    return edited;
}
// A publisher page from a signed release. Malformed pages are refused rather than half drawn.
inline bool page(const json& doc){
    if(!doc.is_object()||!doc.contains("summary")||!doc.at("summary").is_string()||
       (doc.contains("components")&&!doc.at("components").is_array())){
        ui::TextDisabled("Page unavailable. See the release details above.");return false;
    }
    auto text=[](const json& obj,const char* key){return obj.contains(key)&&obj[key].is_string()?obj[key].get<std::string>():std::string();};
    if(auto t=text(doc,"title");!t.empty())ui::TextUnformatted(t.c_str());
    line(text(doc,"summary"));
    if(doc.contains("components"))for(auto& block:doc["components"]){
        if(!block.is_object()||!block.contains("value"))continue;
        ui::TextDisabled("%s",text(block,"title").c_str());
        if(block["value"].is_string())line(text(block,"value"));
        else if(block["value"].is_array())for(auto& v:block["value"])if(v.is_string())line(v.get<std::string>());
    }
    return true;
}

// The exported entry points.
inline int attach(const CraneHost* h){
    try{
        if(!h||h->abi!=CRANE_MODULE_ABI||h->size<sizeof(CraneHost))throw std::runtime_error("Unsupported host");
        if(sodium_init()<0)throw std::runtime_error("Cannot initialize libsodium");
        if(h->imguiContext){
            uint32_t layout[6]={sizeof(ImGuiIO),sizeof(ImGuiStyle),sizeof(ImVec2),sizeof(ImVec4),sizeof(ImDrawVert),sizeof(ImDrawIdx)};
            if(!h->imguiVersion||std::strcmp(h->imguiVersion,IMGUI_VERSION)!=0||std::memcmp(layout,h->imguiLayout,sizeof layout)!=0||
               !h->imguiAlloc||!h->imguiFree)
                throw std::runtime_error("Built for a different Dear ImGui. Update the module and Crane together");
            // Every allocation made through the shared context must come from the host heap, never this module's.
            ui::SetAllocatorFunctions(h->imguiAlloc,h->imguiFree,h->imguiAllocUser);
            ui::SetCurrentContext(static_cast<ImGuiContext*>(h->imguiContext));
            IMGUI_CHECKVERSION();
            ImTextInitClassifiers();   // this copy never creates a context, which is what sets up its word wrapping tables
        }
        host=h;featureHome=u8(h->featureHome);engineHome=u8(h->engineHome);
        feature=makeFeature();
        return 0;
    }catch(const std::exception& e){attachError=e.what();host=nullptr;return 1;}
}
inline const char* lastError(){return attachError.c_str();}
// A throw in the middle of a window would leave ImGui's stacks unbalanced in the host. Unwind them here.
template<class F> void guarded(F&& f){
    if(!hasUi()||!feature)return;
    ui::SetCurrentContext(static_cast<ImGuiContext*>(host->imguiContext));
    ImGuiErrorRecoveryState state;ui::ErrorRecoveryStoreState(&state);
    try{f();}catch(const std::exception&){ui::ErrorRecoveryTryToRecoverState(&state);}
}
inline void menu(){guarded([]{feature->menu();});}
inline void draw(){guarded([]{feature->draw();});}
inline void page(){guarded([]{feature->page();});}
inline int command(const char* args,const char** result){
    thread_local std::string reply;
    try{
        if(!feature)throw std::runtime_error("Module is not attached");
        auto a=json::parse(args?args:"");
        reply=json{{"ok",true},{"result",feature->run(a.get<Args>())}}.dump();
        *result=reply.c_str();return 0;
    }catch(const std::exception& e){
        reply=json{{"ok",false},{"error",e.what()}}.dump();*result=reply.c_str();return 1;
    }
}
inline void detach(){
    feature.reset();host=nullptr;
    ui::SetCurrentContext(nullptr);
}
}

#define CRANE_DEFINE_MODULE(ID,TITLE) \
    extern "C" CRANE_MODULE_EXPORT const CraneModule* crane_module(uint32_t abi){ \
        static const CraneModule m={CRANE_MODULE_ABI,sizeof(CraneModule),ID,TITLE,crane::module::attach, \
            crane::module::lastError,crane::module::menu,crane::module::draw,crane::module::command,crane::module::detach, \
            crane::module::page}; \
        return abi==CRANE_MODULE_ABI?&m:nullptr; \
    }
