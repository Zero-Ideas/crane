// Attaches the modules a launcher installed, through the same host code the desktop uses (modules/host.hpp), with
// a real Dear ImGui context, draws one frame with every module's menu and windows, and runs one command in each.
// usage: crane_module_check <feature root>    prints {"loaded":[...],"problems":[...],"results":{...}}
#include "imgui.h"
#include "host.hpp"
#include <iostream>

int main(int argc,char** argv)try{
    if(argc!=2){std::cerr<<"usage: crane_module_check <feature root>\n";return 2;}
    if(sodium_init()<0)return 1;
    IMGUI_CHECKVERSION();ImGui::CreateContext();
    auto& io=ImGui::GetIO();
    io.IniFilename=nullptr;io.DisplaySize={1280,800};io.DeltaTime=1.f/60;
    io.BackendFlags|=ImGuiBackendFlags_RendererHasTextures;   // no renderer: textures are requested, never uploaded
    nlohmann::json out={{"loaded",nlohmann::json::array()},{"results",nlohmann::json::object()}};
    {
        auto root=std::filesystem::absolute(argv[1]);
        crane::modules::Host host(root,root);
        crane::modules::useImGui(host.abi());
        host.rescan();
        out["problems"]=host.problems;
        // Commands first: a module window may start its own command, which would hold the same lease.
        for(auto& l:host.loaded){
            out["loaded"].push_back(l->id);
            std::vector<std::string> args=l->id=="packages"?std::vector<std::string>{"list"}:
                                         l->id=="networks"?std::vector<std::string>{"network-list"}:std::vector<std::string>{"validate",""};
            try{out["results"][l->id]=l->command(args);}
            catch(const std::exception& e){out["results"][l->id]={{"error",e.what()}};}
        }
        for(int frame=0;frame<2;++frame){
            ImGui::NewFrame();
            ImGui::Begin("Crane",nullptr,ImGuiWindowFlags_MenuBar);
            if(ImGui::BeginMenuBar()){
                for(auto& l:host.loaded)if(ImGui::BeginMenu(l->api().title)){l->api().menu();ImGui::EndMenu();}
                ImGui::EndMenuBar();
            }
            for(auto& l:host.loaded)l->api().menu();   // outside a menu the items still lay out, so they run here
            for(auto& l:host.loaded)l->api().draw();
            ImGui::End();
            ImGui::Render();
        }
    }   // modules detach and unload here, before the context they borrowed goes away
    ImGui::DestroyContext();
    std::cout<<out.dump()<<std::endl;
    return 0;
}catch(const std::exception& e){
    std::cerr<<e.what()<<std::endl;return 1;
}
