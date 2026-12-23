#include "commands.hpp"
#include <atomic>
#include <csignal>
#include <cstring>
#include <iostream>
#include <thread>
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "chrome.hpp"
#include "progress_ui.hpp"
#include "popup.hpp"
#include <future>
#include <fstream>
#include <sstream>
#ifdef _WIN32
#include <shlobj.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

static std::atomic<bool> stopRequested{false};
static void stopSignal(int){stopRequested=true;}

namespace console {
namespace ui=ImGui;
static fs::path profile(){
#ifdef _WIN32
    PWSTR dir=nullptr;
    check(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&dir)),"Cannot locate profile");
    auto p=fs::path(dir)/"Crane";CoTaskMemFree(dir);return p;
#else
    auto dir=SDL_GetPrefPath("","Crane");check(dir,"Cannot locate profile");
    auto p=fs::u8path(dir);SDL_free(dir);return p;
#endif
}
// This executable's absolute path, so Crane's Settings > Features opens this same launcher.
static fs::path selfPath(){
#ifdef _WIN32
    std::wstring buf(32768,L'\0');
    buf.resize(GetModuleFileNameW(nullptr,buf.data(),(DWORD)buf.size()));
    return fs::path(buf);
#else
    auto base=SDL_GetBasePath();
    return base?fs::u8path(base)/"CraneLauncher":fs::path{};
#endif
}
#ifdef _WIN32
static const char* CraneFile="Crane.exe";
#else
static const char* CraneFile="Crane";
#endif
// Crane starts from the active release set (releases/<os>/<cpu>/ or a verified download), else from beside the
// launcher. A downloaded copy is checked against its release.json first.
static fs::path craneExe(const fs::path& launcherHome,std::string* why=nullptr){
    try{
        if(auto s=activeSet(launcherHome);s&&s->has(CraneFile)){
            auto exe=s->file(CraneFile);
            if(!s->downloaded||(fs::exists(exe)&&modules::sha256File(exe)==s->files.at(CraneFile).sha256))return exe;
            if(why)*why="The downloaded Crane "+s->version+" changed on disk. Check for updates again.";
            return {};
        }
    }catch(const std::exception& e){if(why)*why=e.what();return {};}
    auto base=SDL_GetBasePath();
    return base?fs::u8path(base)/CraneFile:fs::path{};
}
// After the launcher screen has been seen once, starting the launcher just starts Crane.
static fs::path seenMarker(const fs::path& root){return root/"launcher-seen";}
static void markSeen(const fs::path& root){
    std::error_code ec;fs::create_directories(root,ec);
    std::ofstream(seenMarker(root))<<"1";
}
// Starts Crane with this profile and this launcher. Returns an empty string on success, else the reason.
static std::string startCrane(const fs::path& launcherHome,const fs::path& root,bool customProfile){
    std::string why;
    auto exe=craneExe(launcherHome,&why);
    if(!why.empty())return why;
    if(exe.empty()||!fs::exists(exe))return "Crane was not found. Expected releases/"+platformPath()+"/ or "+CraneFile+" beside the launcher.";
    auto e=utf8(exe),self=utf8(selfPath()),prof=utf8(root);
    std::vector<const char*> args{e.c_str(),"--managed-launcher",self.c_str()};
    if(customProfile){args.push_back("--profile");args.push_back(prof.c_str());}
    args.push_back(nullptr);
    auto* proc=SDL_CreateProcess(args.data(),false);
    if(!proc)return std::string("Could not start Crane: ")+SDL_GetError();
    SDL_DestroyProcess(proc);   // forgets the handle; Crane keeps running
    return {};
}
#include "install.inl"
#include "uninstall.inl"
#include "panel.inl"
}

int main(int argc,char** argv)try{
    using namespace console;
    check(sodium_init()>=0,"Initialization failed");
    Args args(argv+1,argv+argc);
#ifdef _WIN32
    // The launcher is a windowed program, so a double-click opens no terminal. Run as a command from a terminal,
    // it borrows that terminal for its output. Redirected output (scripts, tests, the bootstrap) already works.
    if(!args.empty()&&!GetStdHandle(STD_OUTPUT_HANDLE)&&AttachConsole(ATTACH_PARENT_PROCESS)){
        FILE* f=nullptr;
        freopen_s(&f,"CONOUT$","w",stdout);freopen_s(&f,"CONOUT$","w",stderr);freopen_s(&f,"CONIN$","r",stdin);
        std::ios::sync_with_stdio();
    }
#endif
    if(!args.empty()&&args[0]=="--finish-uninstall")return finishUninstall(args);
    // The desktop mirrors this: the default feature root is <profile>/Launcher; --profile P puts both in P.
    fs::path engineHome=profile(),root=engineHome/"Launcher";
    bool customProfile=false;
    if(args.size()>=2&&args[0]=="--profile"){
        customProfile=true;
        root=fs::absolute(fs::u8path(args[1]));args.erase(args.begin(),args.begin()+2);
        engineHome=root;
    }
    if(!args.empty()&&args[0]=="--login"){
        check(args.size()==1,"--login takes no other arguments");
        std::signal(SIGINT,stopSignal);std::signal(SIGTERM,stopSignal);
        rtcInitLogger(RTC_LOG_ERROR,nullptr);rtcPreload();
        fs::create_directories(engineHome);
        Engine engine(engineHome,[](const std::string& line){std::cerr<<line<<std::endl;});   // lines are already redacted
        ipc::Server server(engine,engineHome);
        std::cout<<json{{"serving",true},{"profile",ipc::profileId(engineHome)}}.dump()<<std::endl;
        while(!stopRequested)std::this_thread::sleep_for(100ms);
        return 0;
    }
    if(!args.empty()&&args[0]=="--smoke-test"){
        auto trial=fs::temp_directory_path()/("Crane-Launcher-Trial-"+std::to_string(randombytes_random()));
        check(fs::create_directory(trial),"Cannot create trial profile");
        struct Scratch{fs::path dir;~Scratch(){std::error_code ec;fs::remove_all(dir,ec);}} scratch{trial};
        Console test(trial,trial);
        return gui(test,true,{});
    }
    Console c(root,engineHome);
    // Installs, updates and module changes from the command line are logged like the window's: <launcher home>/logs.
    auto logged=[&](const std::string& what,auto&& work)->json{
        release::Progress p;p.begin(what,root/"logs"/"install.log");
        release::Reporting reporting(&p);
        try{json j=work();p.end("Finished");return j;}
        catch(const std::exception& e){p.end(std::string("Failed: ")+e.what());throw;}
    };
    if(args.empty()&&fs::exists(seenMarker(root))){
        try{c.sync();}catch(const std::exception&){}   // modules follow the active release set; Crane reports problems
        auto why=startCrane(root,customProfile?root:engineHome,customProfile);
        if(why.empty())return 0;
        return gui(c,false,{false,customProfile,why});   // Crane could not start: show the screen with the reason
    }
    if(args.empty())return gui(c,false,{false,customProfile,{}});
    if(args[0]=="uninstall"&&(args.size()==1||args[1].starts_with("--"))){   // "uninstall ROOT PUBLISHER ..." removes a package instead. uninstall [--data] [--received] [--keep-program] [--log FILE] --confirm
        Removal r;bool confirmed=false;fs::path log;
        for(size_t i=1;i<args.size();++i){
            if(args[i]=="--data")r.data=true;
            else if(args[i]=="--received")r.received=true;
            else if(args[i]=="--keep-program")r.program=false;
            else if(args[i]=="--confirm")confirmed=true;
            else if(args[i]=="--log"&&i+1<args.size())log=fs::absolute(fs::u8path(args[++i]));
            else throw std::runtime_error("Unknown uninstall option "+args[i]);
        }
        check(confirmed,"Add --confirm to remove Crane");
        auto why=scheduleUninstall(root,engineHome,customProfile,r,false,log);
        check(why.empty(),why);
        std::cout<<json{{"scheduled",true},{"program",r.program},{"data",r.data},{"received",r.received}}.dump(2)<<std::endl;
        return 0;
    }
    if(args[0]=="install-crane"){   // install-crane [--desktop-shortcut] [--modules a,b]   ("install" is a Packages command)
        bool desktop=false;std::set<std::string> chosen;
        for(size_t i=1;i<args.size();++i){
            if(args[i]=="--desktop-shortcut")desktop=true;
            else if(args[i]=="--modules"&&i+1<args.size()){
                std::stringstream list(args[++i]);
                for(std::string id;std::getline(list,id,',');)if(!id.empty())chosen.insert(id);
            }else throw std::runtime_error("install-crane takes --desktop-shortcut and --modules a,b");
        }
        std::cout<<logged("Installing Crane",[&]{return installCrane(c,desktop,chosen);}).dump(2)<<std::endl;
        return 0;
    }
    if(args[0]=="--uninstall"){   // Settings > Apps > Uninstall
        check(args.size()==1,"--uninstall takes no other arguments");
        Mode m;m.customProfile=customProfile;m.uninstall=true;
        return gui(c,false,m);
    }
    if(args[0]=="--features"){
        check(args.size()==1||(args.size()==2&&args[1]=="--from-crane"),"--features takes only --from-crane");
        return gui(c,false,{args.size()==2,customProfile,{}});
    }
    if(args[0]=="apply"||args[0]=="release-download"||args[0]=="sync")
        std::cout<<logged(args[0]=="apply"?"Applying module changes":args[0]=="sync"?"Matching modules to this release":"Updating Crane",
                          [&]{return c.run(args);}).dump(2)<<std::endl;
    else std::cout<<c.run(args).dump(2)<<std::endl;
    return 0;
}catch(std::exception const& e){
    std::cerr<<nlohmann::json{{"error",e.what()}}.dump()<<std::endl;return 1;
}
