#pragma once
#include "popup.hpp"
// The system's file and folder dialogs, and the install folder field that Packages and Networks share.
#include "module_impl.hpp"
#include <chrono>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#endif

namespace crane::module {
// Empty when cancelled. Blocks the calling thread, so windows call it through FolderPick or std::async.
inline std::vector<fs::path> pickPaths(bool folder,const char* title,bool many=true){
    std::vector<fs::path> out;
#ifdef _WIN32
    bool com=SUCCEEDED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE));
    IFileOpenDialog* d=nullptr;
    if(SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&d)))){
        FILEOPENDIALOGOPTIONS o=0;d->GetOptions(&o);
        d->SetOptions(o|FOS_FORCEFILESYSTEM|FOS_FILEMUSTEXIST|(folder?FOS_PICKFOLDERS:many?FOS_ALLOWMULTISELECT:0));
        d->SetTitle(std::wstring(title,title+std::strlen(title)).c_str());
        IShellItemArray* items=nullptr;
        if(SUCCEEDED(d->Show(nullptr))&&SUCCEEDED(d->GetResults(&items))){
            DWORD n=0;items->GetCount(&n);
            for(DWORD i=0;i<n;++i){
                IShellItem* it=nullptr;PWSTR name=nullptr;
                if(SUCCEEDED(items->GetItemAt(i,&it))&&SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH,&name))){out.emplace_back(name);CoTaskMemFree(name);}
                if(it)it->Release();
            }
            items->Release();
        }
        d->Release();
    }
    if(com)CoUninitialize();
#else
    (void)folder;(void)title;(void)many;
#endif
    return out;
}
inline bool canPick(){
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}
inline std::string pathText(const fs::path& p){auto u=p.u8string();return {(const char*)u.data(),u.size()};}

// One dialog at a time, off the window's thread. take() returns the chosen path once.
struct FolderPick {
    std::future<std::vector<fs::path>> pending;
    bool busy() const {return pending.valid();}
    void open(bool folder,std::string title){if(!busy())pending=std::async(std::launch::async,[folder,title]{return pickPaths(folder,title.c_str(),false);});}
    fs::path take(){
        if(!busy()||pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return {};
        try{auto r=pending.get();return r.empty()?fs::path():r.front();}catch(const std::exception&){return {};}
    }
};

inline std::string pageTitle(const json& page){return page.is_object()&&page.contains("title")&&page["title"].is_string()?page["title"].get<std::string>():std::string();}

// Where to install. Prefilled from the review's suggestion. An update says where the application already is instead.
inline void installFolderField(const json& review,char* buf,size_t size,FolderPick& pick){
    if(review.value("installed",false)){
        auto at=review.value("current_folder",std::string());
        note(at.empty()?"This updates the copy you already have.":"This updates the copy in "+at);
        return;
    }
    if(auto p=pick.take();!p.empty()){
        // Picking D:/Games means "in there", so the application gets its own folder inside it.
        auto name=review.value("folder_name",std::string());
        std::error_code e;
        if(!name.empty()&&!fs::is_empty(p,e)&&p.filename()!=fs::u8path(name))p/=fs::u8path(name);
        snprintf(buf,size,"%s",pathText(p).c_str());
    }
    ui::TextDisabled("Install folder");
    float browse=canPick()?ui::CalcTextSize("Browse...").x+ui::GetStyle().FramePadding.x*2+ui::GetStyle().ItemSpacing.x:0;
    ui::SetNextItemWidth(std::max(ui::GetFontSize()*20,ui::GetContentRegionAvail().x)-browse);
    ui::InputTextWithHint("##installfolder","Leave empty to let Crane keep it",buf,size);
    if(canPick()){ui::SameLine();ui::BeginDisabled(pick.busy());if(ui::Button("Browse..."))pick.open(true,"Choose where to install");ui::EndDisabled();}
}

constexpr const char* MenuName=
#ifdef _WIN32
    "Start menu";
#else
    "App menu";
#endif
// The review holds the ticks, so they start as the publisher suggests, or as they are for an update.
inline bool wantsShortcut(const json& review,const char* which){
    auto list=review.value("shortcuts",json::array());return std::find(list.begin(),list.end(),json(which))!=list.end();
}
inline void shortcutBoxes(json& review){
    if(!review.value("can_shortcut",false))return;
    ui::TextDisabled("Shortcuts");
    bool first=true;
    for(auto [which,label]:{std::pair{"desktop","Desktop"},{"applications",MenuName}}){
        bool on=wantsShortcut(review,which);
        if(!first)ui::SameLine();first=false;
        if(ui::Checkbox(label,&on)){
            json next=json::array();
            for(auto* w:{"desktop","applications"})if(std::string(w)==which?on:wantsShortcut(review,w))next.push_back(w);
            review["shortcuts"]=next;
        }
    }
}
inline std::string shortcutChoice(const json& review){
    std::string out;for(auto* w:{"desktop","applications"})if(wantsShortcut(review,w))out+=(out.empty()?"":",")+std::string(w);
    return out.empty()?"none":out;
}
inline std::string installedText(const json& result){
    auto problem=result.value("shortcut_problem",std::string());
    return result.value("status",std::string("Installed"))+(problem.empty()?".":". The shortcut couldn't be made: "+problem);
}
inline std::string bytesText(double b){
    const char* units[]={"bytes","KB","MB","GB","TB"};int u=0;while(b>=1000&&u<4){b/=1000;++u;}
    char t[32];snprintf(t,sizeof t,u?"%.1f %s":"%.0f %s",b,units[u]);return t;
}
inline json entryOf(const json& facts){return facts.value("entry",json(""));}
// What somebody is about to install, in plain words: what it is, who signed it, what it runs, and how much it takes.
inline void packageSummary(const json& review){
    auto str=[](const json& j,const char* k){return j.is_object()&&j.contains(k)&&j[k].is_string()?j[k].get<std::string>():std::string();};
    json page=review.value("page",json::object()),facts=review.value("facts",json::object());
    auto title=pageTitle(page);bool program=str(review,"kind")=="portable",have=review.value("installed",false);
    ui::Text("%s",(title.empty()?str(review,"package"):title).c_str());
    if(auto s=str(page,"summary");!s.empty()&&s!=title)line(s);
    ui::Spacing();
    float em=ui::GetFontSize();
    if(ui::BeginTable("facts",2,ImGuiTableFlags_SizingFixedFit|ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH)){
        ui::TableSetupColumn("what",ImGuiTableColumnFlags_WidthFixed,9*em);ui::TableSetupColumn("value",ImGuiTableColumnFlags_WidthStretch);
        auto row=[&](const char* what,const std::string& value){
            if(value.empty())return;
            ui::TableNextRow();ui::TableNextColumn();ui::TextDisabled("%s",what);ui::TableNextColumn();line(value);
        };
        row("Version",str(review,"version")+(have?"  (you have "+str(review,"installed_version")+")":""));
        row("Publisher",str(review,"publisher")+"  (name chosen by the publisher)");
        row("Signed with key",str(facts,"key").substr(0,16)+"...  (the same for everything from this publisher)");
        row("Type",program?"Program":"Files only. Crane won't run anything");
        auto entry=str(facts,"entry");
        if(program)row("Runs",entry);
        std::string launch;
        for(auto& p:facts.value("launch",json::array())){
            std::string args;for(auto& a:p.value("args",json::array()))args+=" "+(a.get<std::string>().find(' ')==std::string::npos?a.get<std::string>():"\""+a.get<std::string>()+"\"");
            if(!args.empty()||facts["launch"].size()>1)launch+=(launch.empty()?"":"\n")+str(p,"label")+(p.value("default",false)&&facts["launch"].size()>1?" (default)":"")+(args.empty()?"":":"+args);
        }
        row("Launch options",launch);
        if(auto s=facts.value("system",json::object());s.is_object()){
            auto os=str(s,"os"),arch=str(s,"arch");
            row("Made for",(os=="windows"?"Windows":os=="macos"?"macOS":os=="linux"?"Linux":os)+(arch=="x64"?" 64-bit":arch=="arm64"?" ARM64":arch.empty()?"":" "+arch)+(str(s,"min_os").empty()?"":", version "+str(s,"min_os")+" or newer"));
        }
        if(facts.contains("installed_bytes"))
            row("Size",bytesText(facts.value("download_bytes",0.0))+" download, "+bytesText(facts.value("installed_bytes",0.0))+" installed, "+
                std::to_string(facts.value("file_count",0))+(facts.value("file_count",0)==1?" file":" files"));
        row("License",str(facts,"license").empty()?"Not stated":str(facts,"license"));
        if(auto b=str(review,"branch");b!="stable")row("Branch",b);
        if(auto n=str(facts,"notes");!n.empty()&&n!="Version "+str(review,"version"))row("What's new",n);
        std::string data;
        for(auto& x:review.value("permissions",json::array()))if(x.is_string()&&x.get<std::string>().starts_with("data:"))data+=(data.empty()?"":", ")+x.get<std::string>().substr(5);
        row("Keeps data in",data);
        ui::EndTable();
    }
    ui::Spacing();
    json programs=facts.value("programs",json::array()),others=json::array();
    for(auto& p:programs)if(p!=entryOf(facts))others.push_back(p);
    if(program){
        ui::PushStyleColor(ImGuiCol_Text,ImVec4(1,.78f,.35f,1));
        line("This is a program. Once you start it, it can do anything you can do on this computer, including reading your files and using the internet. "
             "The signature shows it hasn't been changed since it was published, not that it's safe. Install it only if you trust the publisher.");
        ui::PopStyleColor();
    }else if(!programs.empty()){
        ui::PushStyleColor(ImGuiCol_Text,ImVec4(1,.78f,.35f,1));
        line("It's published as files only, but some of them are programs. Crane won't start them.");ui::PopStyleColor();
    }
    if(!others.empty()&&ui::TreeNode("programs","%d %sprogram%s inside",int(others.size()),program?"other ":"",others.size()==1?"":"s")){
        for(auto& p:others)ui::BulletText("%s",p.get<std::string>().c_str());
        ui::TreePop();
    }
    if(ui::TreeNode("About this package")){json rest=page;rest.erase("title");rest.erase("summary");rest["summary"]=str(page,"summary");crane::module::page(rest);ui::TreePop();}
    auto files=facts.value("files",json::array());
    if(!files.empty()&&ui::TreeNode("allfiles","All files (%d)",facts.value("file_count",0))){
        ui::BeginChild("list",{0,std::min(14.f,files.size()+1.f)*ui::GetTextLineHeightWithSpacing()},ImGuiChildFlags_Borders);
        ImGuiListClipper clip;clip.Begin(int(files.size()));
        while(clip.Step())for(int i=clip.DisplayStart;i<clip.DisplayEnd;++i)ui::Text("%s   %s",files[i][0].get<std::string>().c_str(),bytesText(files[i][1].get<double>()).c_str());
        ui::EndChild();
        if(facts.value("file_count",size_t(0))>files.size())note("Only the first "+std::to_string(files.size())+" are listed.");
        ui::TreePop();
    }
}
}
