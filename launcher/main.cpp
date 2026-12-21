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
#include <future>
#ifdef _WIN32
#include <shlobj.h>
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
#include "panel.inl"
}

int main(int argc,char** argv)try{
    using namespace console;
    check(sodium_init()>=0,"Initialization failed");
    Args args(argv+1,argv+argc);
    // The desktop mirrors this: the default feature root is <profile>/Launcher; --profile P puts both in P.
    fs::path engineHome=profile(),root=engineHome/"Launcher";
    if(args.size()>=2&&args[0]=="--profile"){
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
        return gui(test,true);
    }
    Console c(root,engineHome);
    if(args.empty()||args[0]=="--features")return gui(c,false);
    std::cout<<c.run(args).dump(2)<<std::endl;
    return 0;
}catch(std::exception const& e){
    std::cerr<<nlohmann::json{{"error",e.what()}}.dump()<<std::endl;return 1;
}
