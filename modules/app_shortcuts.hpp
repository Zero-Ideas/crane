#pragma once
// Desktop and app menu shortcuts for installed packages. Each package's slot has a shortcuts.json with what was asked for
// and the files made, so an update can point them at the new version and removal deletes only shortcuts Crane made.
#include "shared.hpp"
#include "package_store.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#endif

namespace console::shortcuts {
namespace packages=crane::packages;
struct Target {fs::path program,folder;std::vector<std::string> args;std::string name;};

inline bool supported(){
#ifdef __APPLE__
    return false;
#else
    return true;
#endif
}
// Tests point this at a folder of their own.
inline fs::path place(const std::string& which){
    if(const char* v=std::getenv("CRANE_SHORTCUT_DIR");v&&*v)return fs::u8path(v)/(which=="desktop"?"Desktop":"Start Menu");
#ifdef _WIN32
    PWSTR dir=nullptr;
    check(SUCCEEDED(SHGetKnownFolderPath(which=="desktop"?FOLDERID_Desktop:FOLDERID_Programs,KF_FLAG_CREATE,nullptr,&dir)),"Cannot find the shortcut folder");
    fs::path p(dir);CoTaskMemFree(dir);return p;
#else
    const char* h=std::getenv("HOME");check(h&&*h,"Cannot find the home folder");
    return which=="desktop"?fs::path(h)/"Desktop":fs::path(h)/".local"/"share"/"applications";
#endif
}
#ifdef _WIN32
constexpr const char* Extension=".lnk";
struct Com {HRESULT h=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);~Com(){if(SUCCEEDED(h))CoUninitialize();}};
template<class T> struct Ref {T* p=nullptr;~Ref(){if(p)p->Release();}T* operator->(){return p;}};
inline std::wstring quoted(const std::string& a){   // the rules CommandLineToArgvW undoes
    std::wstring out=L"\"";size_t slashes=0;
    for(wchar_t c:fs::u8path(a).wstring()){
        if(c==L'\\'){++slashes;continue;}
        out.append(c==L'"'?slashes*2+1:slashes,L'\\');out+=c;slashes=0;
    }
    return out.append(slashes*2,L'\\')+L"\"";
}
inline void write(const fs::path& link,const Target& t){
    Com com;Ref<IShellLinkW> shell;Ref<IPersistFile> file;
    check(SUCCEEDED(CoCreateInstance(CLSID_ShellLink,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&shell.p))),"Cannot create a shortcut");
    std::wstring args;for(auto& a:t.args)args+=(args.empty()?L"":L" ")+quoted(a);
    shell->SetPath(t.program.c_str());shell->SetWorkingDirectory(t.folder.c_str());
    shell->SetArguments(args.c_str());shell->SetIconLocation(t.program.c_str(),0);
    check(SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&file.p)))&&SUCCEEDED(file->Save(link.c_str(),TRUE)),"Cannot save the shortcut "+utf8(link));
}
inline fs::path programOf(const fs::path& link){
    Com com;Ref<IShellLinkW> shell;Ref<IPersistFile> file;wchar_t to[2048]{};
    if(FAILED(CoCreateInstance(CLSID_ShellLink,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&shell.p)))||
       FAILED(shell->QueryInterface(IID_PPV_ARGS(&file.p)))||FAILED(file->Load(link.c_str(),STGM_READ))||FAILED(shell->GetPath(to,2048,nullptr,SLGP_RAWPATH)))return {};
    return to;
}
#else
constexpr const char* Extension=".desktop";
inline std::string quoted(const std::string& a){
    std::string out="\"";
    for(char c:a){if(c=='"'||c=='`'||c=='$'||c=='\\')out+="\\\\";if(c=='%')out+='%';out+=c;}
    return out+"\"";
}
inline void write(const fs::path& link,const Target& t){
    std::string line=quoted(utf8(t.program));for(auto& a:t.args)line+=" "+quoted(a);
    std::ofstream out(link,std::ios::binary|std::ios::trunc);
    out<<"[Desktop Entry]\nType=Application\nName="<<t.name<<"\nExec="<<line<<"\nPath="<<utf8(t.folder)<<"\nTerminal=false\nX-Crane-Program="<<utf8(t.program)<<"\n";
    out.close();check(out.good(),"Cannot save the shortcut "+utf8(link));
    fs::permissions(link,fs::perms::owner_exec,fs::perm_options::add);
}
inline fs::path programOf(const fs::path& link){
    std::ifstream in(link);const std::string key="X-Crane-Program=";
    for(std::string l;std::getline(in,l);)if(l.starts_with(key))return fs::u8path(l.substr(key.size()));
    return {};
}
#endif
inline json load(const fs::path& slot){
    std::error_code e;
    if(fs::exists(slot/"shortcuts.json",e))try{auto j=json::parse(read(slot/"shortcuts.json",65536));if(j.is_object()&&j.value("files",json()).is_object())return j;}catch(const std::exception&){}
    return {{"files",json::object()}};
}
// Deletes one recorded shortcut, unless somebody has since made it start something else.
inline void drop(const fs::path& versions,const std::string& file){
    auto link=fs::u8path(file);std::error_code e;
    if(!fs::exists(link,e))return;
    auto inside=programOf(link).lexically_normal().lexically_relative(versions.lexically_normal());
    if(!inside.empty()&&*inside.begin()!="..")fs::remove(link,e);
}
inline std::string fileName(std::string name,const std::string& fallback){
    for(auto& c:name)if((unsigned char)c<32||std::strchr("\\/:*?\"<>|",c))c=' ';
    while(!name.empty()&&(name.back()==' '||name.back()=='.'))name.pop_back();
    while(!name.empty()&&(name.front()==' '||name.front()=='.'))name.erase(0,1);
    return packages::folderName(name)?name:fallback;
}
// Makes exactly the wanted shortcuts ("desktop", "applications") and removes the others.
inline json apply(const packages::PackageStore& apps,const packages::PackageId& id,const Target& t,const std::set<std::string>& want){
    auto slot=apps.slotPath(id);auto versions=apps.versionDir(id,"0").parent_path();
    auto state=load(slot);auto files=state["files"];json made=json::object();
    auto label=fileName(t.name,id.package);
    for(auto& [which,file]:files.items())if(!want.contains(which)&&file.is_string())drop(versions,file);
    for(auto& which:want){
        fs::path link;std::error_code e;
        if(files.contains(which)){   // ours already, wherever it was renamed from. A deleted one is made again only when asked for
            link=fs::u8path(files[which].get<std::string>());
            if(fs::exists(link,e)){auto in=programOf(link).lexically_normal().lexically_relative(versions.lexically_normal());if(in.empty()||*in.begin()=="..")link.clear();}
        }
        if(link.empty()){
            auto dir=place(which);fs::create_directories(dir);
            link=dir/fs::u8path(label+Extension);
            for(int n=2;fs::exists(link,e)&&n<100;++n)link=dir/fs::u8path(label+" ("+std::to_string(n)+")"+Extension);
        }
        write(link,t);made[which]=utf8(link);
    }
    state={{"files",made}};
    std::error_code e;fs::remove(slot/"shortcuts.json",e);
    if(!made.empty())save(slot/"shortcuts.json",state);
    return made;
}
// Which kinds the person still has: one they deleted from the desktop stays deleted after an update.
inline std::set<std::string> kept(const fs::path& slot){
    std::set<std::string> out;std::error_code e;
    auto files=load(slot)["files"];
    for(auto& [which,file]:files.items())if(file.is_string()&&fs::exists(fs::u8path(file.get<std::string>()),e))out.insert(which);
    return out;
}
inline void clear(const packages::PackageStore& apps,const packages::PackageId& id){
    auto slot=apps.slotPath(id);auto versions=apps.versionDir(id,"0").parent_path();
    auto files=load(slot)["files"];
    for(auto& [which,file]:files.items())if(file.is_string())drop(versions,file);
    std::error_code e;fs::remove(slot/"shortcuts.json",e);
}
inline std::string text(const std::set<std::string>& want){
    std::string out;for(auto& w:want)out+=(out.empty()?"":",")+w;
    return out.empty()?"none":out;
}
inline std::set<std::string> parse(const std::string& text){
    std::set<std::string> out;std::stringstream in(text);
    for(std::string s;std::getline(in,s,',');)if(!s.empty()&&s!="none"){check(s=="desktop"||s=="applications","Shortcuts are desktop, applications or none");out.insert(s);}
    return out;
}
}
