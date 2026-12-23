#include "cache.hpp"
#include "ipc.hpp"
#include "chrome.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "host.hpp"
#include "launcher_update.hpp"
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <cstring>
#include <cstdlib>
#ifdef _WIN32
#include <shlobj.h>
#endif
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <fstream>

using namespace crane;
namespace ui=ImGui;

namespace {
// The title bar, window edges and fullscreen live in chrome.hpp so the launcher shows the same frame.
chrome::Frame frame;
SDL_Window* window=nullptr;
fs::path managedProfile,managedLauncher;
bool restartRequested=false;               // the launcher applied a module change: start again after a clean exit
bool uninstallRequested=false;             // the launcher is removing Crane: close so its helper can finish
std::vector<std::string> launchArgs;       // this process's own command line, to restart with
bool &exiting=frame.closeRequested,&fullscreen=frame.fullscreen,&customFrame=frame.custom;
int &dragLeft=frame.dragLeft,&dragRight=frame.dragRight,&barHeight=frame.barHeight;
void toggleFullscreen(){frame.toggleFullscreen();}
void maximize(){frame.maximize();}
void titleBar(){frame.draw();}
Paths picks;
void enqueuePath(const fs::path& input){
    auto p=input.lexically_normal();
    if(std::find(picks.begin(),picks.end(),p)==picks.end())picks.push_back(std::move(p));
}
fs::path home,cache;


void explore(const fs::path& dir){
    std::string url="file://";
#ifdef _WIN32
    url+='/';
#endif
    auto absolute=fs::absolute(dir).generic_u8string();
    for(unsigned char c:absolute){
        if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||strchr("/:-._~",c))url+=char(c);
        else {char hex[4];snprintf(hex,sizeof hex,"%%%02X",c);url+=hex;}
    }
    if(!SDL_OpenURL(url.c_str()))SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Crane",SDL_GetError(),window);
}
bool confirm(const char* message){
    SDL_MessageBoxButtonData buttons[]={{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,0,"No"},
                                        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT,1,"Yes"}};
    SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING,window,"Crane",message,2,buttons,nullptr};
    int choice=0;
    return SDL_ShowMessageBox(&box,&choice)&&choice==1;
}

// SDL may complete a native picker on another thread. Consume results on the UI thread.
struct Selection {
    std::mutex mutex;
    Paths paths;
    std::string error;
    bool done=false;
};
void SDLCALL selected(void* context,const char* const* files,int){
    auto& result=*static_cast<Selection*>(context);
    std::lock_guard lock(result.mutex);
    if(!files)result.error=SDL_GetError();
    else for(;*files;++files)result.paths.push_back(path(*files));
    result.done=true;
}
std::string sizeText(uint64_t bytes){
    const char* units[]={"B","KiB","MiB","GiB","TiB"};
    double x=(double)bytes;int i=0;
    while(x>=1024&&i<4){x/=1024;++i;}
    char buf[48];snprintf(buf,sizeof buf,i?"%.2f %s":"%.0f %s",x,units[i]);return buf;
}

struct Desktop {
    Engine engine{home};
    Worker& worker=engine.worker();
    std::unique_ptr<ipc::Server> server;   // lets cranectl attach to this running desktop
    char name[65]="Guest",invite[1024]={},broker[384]={},ice[512]={},ip[64]={};
    std::vector<Delivery> history;
    bool cacheReadable=true;
    std::string uiError;
    bool settings=false,about=false,credits=false;
    std::unique_ptr<SDL_Process,decltype(&SDL_DestroyProcess)> featureWindow{nullptr,SDL_DestroyProcess};
    // Modules the launcher installed (modules/host.hpp). The feature root follows the launcher's rule: <home>/Launcher,
    // or the profile itself when the launcher started Crane with --profile. A missing or broken module never stops
    // Crane; it only leaves a short message.
    crane::modules::Host features{managedProfile.empty()?home/"Launcher":managedProfile,home};
    Uint64 nextScan=0;
    void scanModules(){   // between frames only: a module that was switched off is unloaded here
        if(SDL_GetTicks()<nextScan)return;
        nextScan=SDL_GetTicks()+2000;
        features.rescan();
    }
    // Checked every frame, not only while a menu is open: when the Features launcher closes, rescan at once, and
    // restart if it applied a module change.
    void watchLauncher(){
        int code=0;
        if(!featureWindow||!SDL_WaitProcess(featureWindow.get(),false,&code))return;
        featureWindow.reset();nextScan=0;
        if(code==chrome::RestartCrane){restartRequested=true;exiting=true;}
        if(code==chrome::UninstallCrane){uninstallRequested=true;exiting=true;}
    }
    void drawModules(){for(auto& m:features.loaded)m->api().draw();}
    void moduleProblems(){
        if(!features.problems.empty()){
            ui::TextDisabled("%s",features.problems.front().c_str());
            if(features.problems.size()>1&&ui::IsItemHovered()){
                std::string all;for(auto& p:features.problems)all+=p+"\n";
                ui::SetTooltip("%s",all.c_str());
            }
        }
    }
#include "group.inl"
    Desktop(){
        std::memcpy(ice,DefaultIce,sizeof DefaultIce);   // the default ICE server. Settings can replace or clear it
        try{server=std::make_unique<ipc::Server>(engine,home);}catch(const std::exception&){}   // another engine already serves this profile
        std::ifstream preference(home/"always-on-top.txt");
        topmost=preference.get()!='0';
        applyTopmost();
        std::ifstream f(home/"profile.txt");
        if(f){f.getline(name,sizeof name);f.getline(broker,sizeof broker);}
        refresh();
        crane::modules::useImGui(features.abi());   // modules draw into this context with this heap
        scanModules();
    }
    void refresh(){cacheReadable=readCache(cache,history);}
    // Store manual heights in font units so the dividers follow DPI changes.
    float queueHeight=0,cacheHeight=0,inHeight=0,outHeight=0;
    float panelHeight(float setting,float automatic){
        return setting>0?setting*ui::GetFontSize():automatic;
    }
    void divider(const char* id,float& setting,float height){
        float em=ui::GetFontSize();
        auto p=ui::GetCursorScreenPos();
        float w=std::max(1.f,ui::GetContentRegionAvail().x);
        float h=std::max(6.f,em*.5f);
        ui::InvisibleButton(id,{w,h});
        bool hover=ui::IsItemHovered(),active=ui::IsItemActive();
        if(hover||active)ui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        if(hover&&ui::IsMouseDoubleClicked(0))setting=0;
        else if(active&&ui::IsMouseDragging(0,0)){
            setting=std::clamp((height+ui::GetIO().MouseDelta.y)/em,4.f,
                               std::max(4.f,ui::GetMainViewport()->WorkSize.y/em));
        }
        if(hover)ui::SetItemTooltip("Drag to resize. Double-click to reset.");
        auto color=ui::GetColorU32(active?ImGuiCol_SeparatorActive:hover?ImGuiCol_SeparatorHovered:ImGuiCol_Separator);
        auto* draw=ui::GetWindowDrawList();
        float y=p.y+h*.5f;
        draw->AddLine({p.x,y},{p.x+w,y},color);
        draw->AddLine({p.x+w*.43f,y},{p.x+w*.57f,y},ui::GetColorU32(ImGuiCol_TextDisabled),3);
    }
    void cacheTable(){
        float em=ui::GetFontSize();
        float height=panelHeight(cacheHeight,std::max(7*em,ui::GetContentRegionAvail().y-em*1.3f));
        if(!ui::BeginTable("Cache",5,ImGuiTableFlags_ScrollY|ImGuiTableFlags_Borders|
            ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable,{0,height})){
            divider("##cacheHeight",cacheHeight,height);
            return;
        }
        ui::TableSetupScrollFreeze(0,1);
        ui::TableSetupColumn("Delivery / path",ImGuiTableColumnFlags_WidthStretch);
        ui::TableSetupColumn("Type",ImGuiTableColumnFlags_WidthFixed,7*em);
        ui::TableSetupColumn("Size",ImGuiTableColumnFlags_WidthFixed,7*em);
        ui::TableSetupColumn("Modified",ImGuiTableColumnFlags_WidthFixed,10*em);
        ui::TableSetupColumn("Folder",ImGuiTableColumnFlags_WidthFixed,4*em);
        ui::TableHeadersRow();
        if(!cacheReadable||history.empty()){
            ui::TableNextColumn();
            ui::TextDisabled("%s",cacheReadable?"No cached deliveries yet":"Cannot read cache. Try Refresh.");
        }
        for(auto& d:history){
            auto name=utf8(d.dir.filename());
            ui::PushID(name.c_str());
            ui::TableNextRow();ui::TableNextColumn();
            bool open=ui::TreeNodeEx("delivery",ImGuiTreeNodeFlags_NoTreePushOnOpen|
                ImGuiTreeNodeFlags_SpanAvailWidth,"%s",name.c_str());
            if(open)d.load();
            ui::TableNextColumn();
            if(d.loaded&&d.complete)ui::Text("%zu file%s",d.files,d.files==1?"":"s");
            else ui::TextUnformatted("Delivery");
            ui::TableNextColumn();
            if(d.loaded&&d.complete)ui::TextUnformatted(sizeText(d.bytes).c_str());
            ui::TableNextColumn();ui::TextUnformatted(localDate(d.time).c_str());
            ui::TableNextColumn();
            if(ui::SmallButton("Open"))explore(d.dir);
            ui::PopID();
            if(!open)continue;
            if(!d.complete||d.entries.empty()){
                ui::TableNextRow();ui::TableNextColumn();
                ui::TextDisabled("%s",d.complete?"Empty folder":"Incomplete listing. Try Refresh.");
            }
            ImGuiListClipper rows;
            rows.Begin((int)d.entries.size());
            while(rows.Step())for(int i=rows.DisplayStart;i<rows.DisplayEnd;++i){
                const auto& entry=d.entries[i];
                ui::TableNextRow();ui::TableNextColumn();
                ui::Indent();ui::TextUnformatted(entry.name.c_str());ui::Unindent();
                if(ui::IsItemHovered())ui::SetTooltip("%s",entry.name.c_str());
                ui::TableNextColumn();ui::TextDisabled("%s",entry.type.c_str());
                ui::TableNextColumn();
                if(!entry.folder)ui::TextUnformatted(sizeText(entry.bytes).c_str());
                ui::TableNextColumn();ui::TextUnformatted(entry.modified.c_str());
            }
        }
        ui::EndTable();
        divider("##cacheHeight",cacheHeight,height);
    }
    void connect(bool join){
        if(join&&!invite[0]){uiError="Paste a code first.";return;}
        Config cfg{name,broker,ice,ip};joining=join;
        std::ofstream(home/"profile.txt")<<name<<'\n'<<broker<<'\n';
        worker.start(cfg,join?std::string(invite):std::string());
        sodium_memzero(invite,sizeof invite);uiError.clear();
    }
    Selection selection;
    bool choosing=false;
    std::shared_ptr<std::vector<View::Job::Item>> destinationFor;
    void add(bool folders,const View::Job* offer=nullptr){
        if(choosing)return;
        choosing=true;
        destinationFor=offer?offer->items:nullptr;
        if(folders)SDL_ShowOpenFolderDialog(selected,&selection,window,nullptr,!offer);
        else SDL_ShowOpenFileDialog(selected,&selection,window,nullptr,0,nullptr,true);
    }
    void finishSelection(){
        if(!choosing)return;
        std::lock_guard lock(selection.mutex);
        if(!selection.done)return;
        choosing=false;
        if(!selection.error.empty())uiError=selection.error;
        if(destinationFor){
            if(!selection.paths.empty())worker.accept(destinationFor,selection.paths.front());
            destinationFor.reset();
        }else for(auto& p:selection.paths)enqueuePath(p);
        selection.paths.clear();selection.error.clear();selection.done=false;
    }
    void disconnect(const View& v){
        if((v.in||v.out)&& !confirm("Close the tunnel? Resumable transfers will pause."))return;
        worker.close();
    }
    // Opens the launcher's module list. Apply there restarts Crane with the new tabs.
    void openModules(){
        if(featureWindow)return;
        auto base=SDL_GetBasePath();
        fs::path launch=base?crane::path(base):fs::path{};
#ifdef _WIN32
        launch/="CraneLauncher.exe";
#elif defined(__APPLE__)
        if(launch.filename().empty())launch=launch.parent_path();
        if(launch.filename()=="Resources"||launch.filename()=="MacOS")
            launch=launch.parent_path().parent_path().parent_path();
        launch/="CraneLauncher";
#else
        launch/="CraneLauncher";
#endif
        if(!managedLauncher.empty())launch=managedLauncher;
        auto u=utf8(launch),profile=utf8(managedProfile);
        // --from-crane tells the launcher that Crane is already running, so Apply asks Crane to restart.
        const char* args[]={u.c_str(),"--features","--from-crane",nullptr,nullptr,nullptr};
        if(!profile.empty()){args[1]="--profile";args[2]=profile.c_str();args[3]="--features";args[4]="--from-crane";}
        if(launch.is_absolute())featureWindow.reset(SDL_CreateProcess(args,false));
        if(!featureWindow)uiError="Install CraneLauncher from the desktop archive alongside Crane to manage modules.";
    }
    // The pages: Home, then one tab per attached module, in catalog order. Ctrl+1..9 switch between them.
    std::string tab="home",wantTab;
    std::vector<std::pair<std::string,std::string>> pages(){   // id, title
        std::vector<std::pair<std::string,std::string>> out{{"home","Home"}};
        for(auto& m:features.loaded)if(m->hasPage())out.push_back({m->id,m->api().title});
        return out;
    }
    void pageKeys(){
        auto list=pages();
        for(int i=0;i<(int)list.size()&&i<9;++i)
            if(ui::IsKeyChordPressed(ImGuiMod_Ctrl|ImGuiKey(ImGuiKey_1+i)))wantTab=list[i].first;
    }
    void menu(const View& v){
        if(!ui::BeginMenuBar())return;
        if(ui::BeginMenu("File")){
            if(ui::MenuItem("Add files to send..."))add(false);
            if(ui::MenuItem("Add a folder to send..."))add(true);
            ui::Separator();
            if(ui::MenuItem("Open received files"))explore(cache);
            ui::Separator();
            if(ui::MenuItem("Exit"))exiting=true;
            ui::EndMenu();
        }
        if(ui::BeginMenu("Connection")){
            if(ui::MenuItem("Invite someone",nullptr,false,v.phase==View::Idle)){wantTab="home";joining=false;connect(false);}
            if(ui::MenuItem("Copy invite code",nullptr,false,v.phase==View::Waiting))copyCode(v);
            ui::MenuItem("Send to several people...",nullptr,&showGroup);
            ui::Separator();
            if(ui::MenuItem("Disconnect",nullptr,false,v.phase!=View::Idle))disconnect(v);
            ui::EndMenu();
        }
        // Modules built before tabs keep their own menu.
        for(auto& m:features.loaded)if(!m->hasPage()&&ui::BeginMenu(m->api().title)){m->api().menu();ui::EndMenu();}
        if(ui::BeginMenu("View")){
            auto list=pages();
            for(int i=0;i<(int)list.size();++i){
                char keys[16];snprintf(keys,sizeof keys,"Ctrl+%d",i+1);
                if(ui::MenuItem(list[i].second.c_str(),i<9?keys:nullptr,tab==list[i].first))wantTab=list[i].first;
            }
            ui::Separator();
            if(ui::MenuItem("Always on top",nullptr,&topmost)){applyTopmost();std::ofstream(home/"always-on-top.txt")<<(topmost?1:0);}
            if(ui::MenuItem("Fullscreen","F11",fullscreen))toggleFullscreen();
            ui::EndMenu();
        }
        if(ui::BeginMenu("Settings")){
            if(ui::MenuItem("Preferences..."))settings=true;
            if(ui::MenuItem("Add or remove modules...",nullptr,false,!featureWindow))openModules();
            if(ui::MenuItem("Credits..."))credits=true;
            ui::EndMenu();
        }
        if(ui::BeginMenu("Help")){
            if(ui::MenuItem("About Crane " CRANE_VERSION))about=true;
            ui::EndMenu();
        }
        ui::EndMenuBar();
    }
    bool topmost=true;
    Clock::time_point copied{};
    void applyTopmost(){
        if(!SDL_SetWindowAlwaysOnTop(window,topmost))uiError=SDL_GetError();
    }
    void copyCode(const View& v){
        ui::SetClipboardText(v.code.c_str());
        copied=Clock::now();
    }
    // A code shown for copying. ImGui needs a writable buffer even when the field is read-only.
    static void codeField(const char* id,const std::string& text){
        std::vector<char> buf(text.begin(),text.end());buf.push_back(0);
        ui::SetNextItemWidth(-1);
        ui::InputText(id,buf.data(),buf.size(),ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
    }
    bool pasteInto(char* buf,size_t size,const char* what){
        const char* clip=ui::GetClipboardText();
        if(!clip)return false;
        if(strlen(clip)>=size){uiError=std::string("Clipboard text is too long for ")+what+".";return false;}
        snprintf(buf,size,"%s",clip);return true;
    }
    void sendReply(){
        if(!replyIn[0]){uiError="Paste the reply code first.";return;}
        auto result=worker.answer(replyIn);
        sodium_memzero(replyIn,sizeof replyIn);uiError.clear();
        try{if(result.wait_for(5s)==std::future_status::ready&&!result.get())uiError="This tunnel is no longer waiting for a reply.";}
        catch(const std::exception& e){uiError=e.what();}
    }
    char replyIn[1024]={};
    Clock::time_point replyCopied{};
    bool showAddress=false;   // the public IP stays hidden until asked for
    void identity(const View& v){
        float f=ui::GetFontSize();
        ui::AlignTextToFramePadding();
        ui::TextUnformatted("Display name");ui::SameLine();
        ui::SetNextItemWidth(std::min(14*f,ui::GetContentRegionAvail().x*.42f));
        ui::BeginDisabled(v.phase!=View::Idle);
        ui::InputText("##name",name,sizeof name);
        ui::EndDisabled();
        if(ui::GetContentRegionAvail().x>34*f)ui::SameLine();
        ui::TextDisabled(*broker?"Your own broker":*ice?"Internet and local network, no server needed":"Local network only (no STUN server)");
    }
    // Where this side can be reached, as far as the invitation knows.
    void reach(const View& v){
        if(v.via!="direct")return;
        if(!v.publicAddress.empty()){
            // Hidden unless asked for: screenshots and screen shares should not give away where someone lives.
            ui::AlignTextToFramePadding();
            ui::TextDisabled("Reachable over the internet");ui::SameLine();
            if(showAddress){
                ui::TextDisabled("%s",v.publicAddress.c_str());ui::SameLine();
                if(ui::SmallButton("Hide##address"))showAddress=false;
            }else if(ui::SmallButton("Show address"))showAddress=true;
        }
        else if(*ice)ui::TextDisabled("No public address found. Only the same network can connect.");
        else ui::TextDisabled("No STUN server set. Only the same network can connect.");
    }
    void connections(const View& v){
        if(v.phase==View::Online){
            ui::SeparatorText("Connected");
            ui::AlignTextToFramePadding();
            ui::Text("%s   /   %s   /   Encrypted",v.peer.c_str(),v.route.c_str());
            ui::SameLine();
            if(ui::Button("Close tunnel"))disconnect(v);
            return;
        }
        bool canJoin=v.phase==View::Idle;
        bool hosting=v.phase==View::Starting||v.phase==View::Waiting||v.phase==View::Approval||
                     (v.phase==View::Connecting&&v.reply.empty()&&!joining);
        bool narrow=ui::GetContentRegionAvail().x<47*ui::GetFontSize();
        ui::PushStyleVar(ImGuiStyleVar_CellPadding,{10,8});
        if(ui::BeginTable("Connection",narrow?1:2,ImGuiTableFlags_Borders|ImGuiTableFlags_Resizable|ImGuiTableFlags_SizingStretchSame)){
            ui::TableNextColumn();
            ui::TextUnformatted("Host a tunnel");
            ui::Spacing();
            if(v.phase==View::Waiting){
                ui::TextDisabled(v.automatic?"Send this code to one person":"1. Send this invite code to one person");
                codeField("##mycode",v.code);
                if(ui::Button(Clock::now()-copied<2s?"Copied!":"Copy code"))copyCode(v);
                ui::SameLine();
                if(ui::Button("Close tunnel"))disconnect(v);
                reach(v);
                if(v.via=="direct"&&v.automatic){
                    ui::Spacing();
                    ui::PushStyleColor(ImGuiCol_Text,ui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    ui::TextWrapped("They paste it under Join a tunnel. You'll be asked to let them in. The code works once, for 24 hours.");
                    ui::PopStyleColor();
                }else if(v.via=="direct"){
                    ui::Spacing();
                    ui::TextDisabled("2. Paste the reply code they send back");
                    ui::SetNextItemWidth(-1);
                    bool enter=ui::InputTextWithHint("##reply","Reply code",replyIn,sizeof replyIn,
                                                     ImGuiInputTextFlags_EnterReturnsTrue|ImGuiInputTextFlags_Password);
                    if(ui::Button("Paste##reply"))pasteInto(replyIn,sizeof replyIn,"a reply code");
                    ui::SameLine();ui::BeginDisabled(!replyIn[0]);
                    if(ui::Button("Continue")||(enter&&replyIn[0]))sendReply();
                    ui::EndDisabled();
                    if(!v.endpoint.empty())ui::TextDisabled("On the same network the reply arrives by itself.");
                }else ui::TextDisabled("Waiting for a peer via broker");
            } else if(v.phase==View::Approval){
                ui::TextWrapped("%s wants to connect.",v.peer.c_str());
                if(ui::Button("Approve"))worker.approve();
                ui::SameLine();if(ui::Button("Deny"))disconnect(v);
            } else if(v.phase==View::Starting){
                ui::TextDisabled(*ice&&!*broker?"Creating an invitation and finding your public address...":"Creating an invitation...");
                if(ui::Button("Cancel"))disconnect(v);
            } else if(hosting){
                ui::TextDisabled("Connecting securely to %s...",v.peer.c_str());
                if(ui::Button("Cancel##host"))disconnect(v);
            } else {
                ui::TextDisabled("Your invite code");
                char empty[1]={};
                ui::SetNextItemWidth(-1);
                ui::InputTextWithHint("##unusedcode","Create a private code for one person",empty,sizeof empty,ImGuiInputTextFlags_ReadOnly);
                ui::BeginDisabled(!canJoin);
                if(ui::Button("Create code")){joining=false;connect(false);}
                ui::EndDisabled();
                if(!*broker)ui::TextDisabled("Works across the internet. Share codes by any chat app.");
            }
            ui::TableNextColumn();
            ui::TextUnformatted("Join a tunnel");
            ui::Spacing();
            if(!hosting&&(v.phase==View::Joining||v.phase==View::Connecting)){
                if(!v.reply.empty()){
                    ui::TextDisabled("Send this reply code back to %s",v.peer.c_str());
                    codeField("##myreply",v.reply);
                    if(ui::Button(Clock::now()-replyCopied<2s?"Copied!":"Copy reply")){
                        ui::SetClipboardText(v.reply.c_str());replyCopied=Clock::now();
                    }
                    ui::SameLine();
                }else if(v.automatic&&v.phase==View::Joining)ui::TextDisabled("%s",v.notice.empty()?"Connecting...":v.notice.c_str());
                else ui::TextDisabled(v.phase==View::Joining?(v.via=="direct"?"Preparing a reply...":"Waiting for host approval..."):"Connecting securely...");
                if(ui::Button("Cancel connection"))disconnect(v);
                if(!v.reply.empty())ui::TextDisabled("%s",v.notice.empty()?"Waiting for the host to connect...":v.notice.c_str());
                reach(v);
            } else {
                ui::BeginDisabled(!canJoin);
                ui::TextDisabled("Invite code");
                ui::SetNextItemWidth(-1);
                bool enter=ui::InputTextWithHint("##join","Paste a code here",invite,sizeof invite,ImGuiInputTextFlags_EnterReturnsTrue);
                if(ui::Button("Paste"))pasteInto(invite,sizeof invite,"an invite");
                ui::SameLine();
                ui::BeginDisabled(!invite[0]);
                if(ui::Button("Join")||(enter&&invite[0])){joining=true;connect(true);}
                ui::EndDisabled();ui::EndDisabled();
            }
            ui::EndTable();
        }
        ui::PopStyleVar();
    }
    bool joining=false;   // which column started the current attempt, for the shared Connecting phase
    void job(const View::Job& j,bool incoming,const std::string& receipt){
        ui::PushID(incoming?"in":"out");
        ui::TextUnformatted(incoming?"Receiving":"Sending");
        if(!j){
            if(receipt.empty())ui::TextDisabled(incoming?"No incoming files":"No outgoing files");
            else {
                ui::ProgressBar(1.f,{-1,0},"100%  Verified");
                ui::TextWrapped("%s",receipt.c_str());
            }
            ui::PopID();return;
        }
        ui::SameLine();ui::TextDisabled("%zu items   %s",j.entries,sizeText(j.total).c_str());
        if(j.resume)ui::TextDisabled("Waiting for resume decision");
        else if(j.pending){
            ui::TextWrapped("%s",j.title.c_str());
            if(incoming){
                auto accept=[&](fs::path dest){
                    worker.accept(j.items,dest);
                };
                if(ui::Button("Accept"))accept({});
                if(ui::GetContentRegionAvail().x>11*ui::GetFontSize())ui::SameLine();
                if(ui::Button("Save to..."))add(true,&j);
            }else ui::TextDisabled("Awaiting acceptance");
        }else{
            uint64_t bytes=(!incoming&&j.reports&&!j.checking)?j.confirmed:j.done;
            float fraction=j.total?float(double(bytes)/j.total):float(j.current)/j.entries;
            char progress[80];
            snprintf(progress,sizeof progress,"%.1f%%   %s",fraction*100,
                j.checking?"Checking saved files":j.verifying && bytes==j.total?"Verifying":incoming?"Received":"Sent");
            ui::ProgressBar(fraction,{-1,0},progress);
            std::string pace=j.speed>=1?sizeText((uint64_t)j.speed)+"/s":j.checking||bytes==j.total?"":
                j.reused?(incoming?"Using parts already on this device":"Skipping parts already on the other device"):"Waiting for data";
            ui::TextWrapped("%s / %s    %s",sizeText(bytes).c_str(),sizeText(j.total).c_str(),pace.c_str());
            ui::TextWrapped("%s",(*j.items)[j.current].path.c_str());
        }
        if(j.pending&&ui::GetContentRegionAvail().x>17*ui::GetFontSize())ui::SameLine();
        if(ui::Button(j.pending&&incoming?"Decline":"Cancel"))
            worker.cancel(incoming,j.items);
        if(!incoming)ui::SameLine();
        if(incoming||ui::TreeNode("Contents")){
            float& setting=incoming?inHeight:outHeight;
            float height=panelHeight(setting,ui::GetTextLineHeightWithSpacing()*6);
            ui::PushStyleVar(ImGuiStyleVar_CellPadding,{5,2});
            if(ui::BeginTable("ContentsList",2,ImGuiTableFlags_ScrollY|ImGuiTableFlags_Borders|
                              ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable,{0,height})){
                ui::TableSetupScrollFreeze(0,1);
                ui::TableSetupColumn("Contents",ImGuiTableColumnFlags_WidthStretch);
                ui::TableSetupColumn("Size",ImGuiTableColumnFlags_WidthFixed,7*ui::GetFontSize());
                ui::TableHeadersRow();
                ImGuiListClipper rows;
                rows.Begin((int)j.entries);
                while(rows.Step())for(int i=rows.DisplayStart;i<rows.DisplayEnd;++i){
                    const auto& item=(*j.items)[i];
                    ui::TableNextRow();ui::TableNextColumn();
                    ui::TextUnformatted(item.path.c_str());
                    if(ui::IsItemHovered())ui::SetTooltip("%s",item.path.c_str());
                    ui::TableNextColumn();
                    if(item.folder)ui::TextDisabled("Folder");
                    else {
                        ui::TextUnformatted(sizeText(item.bytes).c_str());
                        if(ui::IsItemHovered())ui::SetTooltip("%llu bytes",(unsigned long long)item.bytes);
                    }
                }
                ui::EndTable();
            }
            ui::PopStyleVar();
            divider("##contentsHeight",setting,height);
            if(!incoming)ui::TreePop();
        }
        ui::PopID();
    }
    void transfers(const View& v){
        if(v.phase!=View::Online)return;
        ui::PushStyleVar(ImGuiStyleVar_CellPadding,{10,8});
        if(ui::BeginTable("Transfers",ui::GetContentRegionAvail().x<47*ui::GetFontSize()?1:2,
                          ImGuiTableFlags_Borders|ImGuiTableFlags_Resizable|ImGuiTableFlags_SizingStretchSame)){
            ui::TableNextColumn();job(v.out,false,v.sentReceipt);
            ui::TableNextColumn();job(v.in,true,v.receivedReceipt);
            ui::EndTable();
        }
        ui::PopStyleVar();
    }
    void resumePopup(const View& v){
        const char* title="Resume previous transfer?";
        bool incoming=v.in.resume;
        const auto& j=incoming?v.in:v.out;
        if(j.resume&&!ui::IsPopupOpen(title))ui::OpenPopup(title);
        if(!ui::BeginPopupModal(title,nullptr,ImGuiWindowFlags_AlwaysAutoResize))return;
        if(!j.resume)ui::CloseCurrentPopup();
        else {
            ui::PushTextWrapPos(ui::GetCursorPosX()+ui::GetFontSize()*28);
            ui::Text("%s %s",incoming?"Receive from":"Send to",v.peer.c_str());
            ui::Separator();
            ui::TextUnformatted(j.title.c_str());
            ui::Text("%zu items   %s",j.entries,sizeText(j.total).c_str());
            if(incoming)ui::Text("%s already saved",sizeText(j.reused).c_str());
            ui::Spacing();
            ui::TextWrapped("Accept to check the saved files and continue. Deny discards this incomplete delivery.");
            if(!v.error.empty())ui::TextWrapped("%s",v.error.c_str());
            ui::PopTextWrapPos();
            auto decide=[&](bool accept){
                worker.decideResume(incoming,j.items,accept);
            };
            if(ui::Button("Accept",{ui::GetFontSize()*9,0}))decide(true);
            ui::SameLine();
            if(ui::Button("Deny",{ui::GetFontSize()*9,0}))decide(false);
        }
        ui::EndPopup();
    }
    void draw(const View& v){
        finishSelection();
        titleBar();
        if(ui::IsKeyPressed(ImGuiKey_F11))toggleFullscreen();
        auto* vp=ui::GetMainViewport();
        ui::SetNextWindowPos(vp->WorkPos);ui::SetNextWindowSize(vp->WorkSize);
        ui::Begin("Crane",nullptr,ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoMove|
            ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoBringToFrontOnFocus|ImGuiWindowFlags_MenuBar);
        menu(v);
        pageKeys();
        moduleProblems();
        if(ui::BeginTabBar("pages",ImGuiTabBarFlags_FittingPolicyScroll)){
            for(auto& [id,title]:pages()){
                ImGuiTabItemFlags flags=wantTab==id?ImGuiTabItemFlags_SetSelected:0;
                if(!ui::BeginTabItem(title.c_str(),nullptr,flags))continue;
                tab=id;
                ui::BeginChild(("page-"+id).c_str(),{0,0},ImGuiChildFlags_None);
                if(id=="home")homePage(v);
                else if(auto m=features.find(id))m->api().page();
                ui::EndChild();
                ui::EndTabItem();
            }
            if(ui::TabItemButton("+",ImGuiTabItemFlags_Trailing|ImGuiTabItemFlags_NoTooltip))openModules();
            ui::SetItemTooltip("Add or remove modules. Each one adds a tab here.");
            ui::EndTabBar();
        }
        wantTab.clear();
        if(showGroup)groupPanel();
        drawModules();
        popups(v);
        ui::End();
    }
    void homePage(const View& v){
        ui::Spacing();
        identity(v);
        ui::Spacing();
        connections(v);
        transfers(v);
        if(!v.error.empty())ui::TextWrapped("%s",v.error.c_str());
        if(!uiError.empty())ui::TextWrapped("%s",uiError.c_str());
        if(!v.notice.empty()&&v.notice!="Delivered and verified"&&v.notice!="Received and verified"&&
           !(v.automatic&&v.phase==View::Joining))   // shown in the Join column instead
            ui::TextWrapped("%s",v.notice.c_str());
        ui::SeparatorText("Send queue");
        if(ui::Button("Add files..."))add(false);
        ui::SameLine();if(ui::Button("Add folder..."))add(true);
        ui::SameLine();ui::BeginDisabled(picks.empty());
        if(ui::Button("Clear"))picks.clear();
        ui::EndDisabled();
        float height=panelHeight(queueHeight,std::clamp((ui::GetContentRegionAvail().y-ui::GetFrameHeightWithSpacing()*4)*0.4f,
                                4*ui::GetFontSize(),18*ui::GetFontSize()));
        ui::BeginChild("selection",{0,height},ImGuiChildFlags_Borders,ImGuiWindowFlags_HorizontalScrollbar);
        if(picks.empty()){
            const char* prompt="Drop files and folders anywhere in Crane";
            auto avail=ui::GetContentRegionAvail();
            ImVec2 start=ui::GetCursorPos();
            ui::SetCursorPos({start.x+std::max(0.f,(avail.x-ui::CalcTextSize(prompt).x)/2),
                              start.y+std::max(0.f,(avail.y-ui::GetTextLineHeight())/2)});
            ui::TextDisabled("%s",prompt);
        }
        for(size_t i=0;i<picks.size();){
            ui::PushID((int)i);
            bool remove=ui::SmallButton("x");ui::SameLine();ui::TextUnformatted(utf8(picks[i]).c_str());
            ui::PopID();
            if(remove)picks.erase(picks.begin()+i);else ++i;
        }
        ui::EndChild();
        divider("##queueHeight",queueHeight,height);
        ui::BeginDisabled(v.phase!=View::Online||v.out||picks.empty());
        if(ui::Button("  Send  ")){
            worker.offer(picks);picks.clear();
        }
        ui::EndDisabled();ui::SameLine();ui::TextDisabled("%zu selected",picks.size());
        if(!picks.empty()&&v.phase!=View::Online){ui::SameLine();ui::TextDisabled("Connect to send");}
        ui::Spacing();ui::SeparatorText("Received cache");
        if(ui::Button("Open Cache"))explore(cache);
        ui::SameLine();if(ui::Button("Refresh"))refresh();
        if(!v.received.empty()){
            ui::SameLine();
            if(ui::Button("Show last delivery"))explore(v.received);
        }
        static fs::path last;
        if(last!=v.received){last=v.received;refresh();}
        cacheTable();
    }
    void popups(const View& v){
        resumePopup(v);
        if(settings){ui::OpenPopup("Settings");settings=false;}
        if(ui::BeginPopupModal("Settings",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextDisabled("Changes apply to the next tunnel.");
            ui::InputText("Display name",name,sizeof name);
            ui::InputTextWithHint("Bind IPv4","Automatic (same-network listener)",ip,sizeof ip);
            // No server is needed: invite and reply codes connect people directly. A self-hosted broker is optional.
            if(ui::CollapsingHeader(*broker?"Advanced: broker (in use)":"Advanced: broker (not needed)")){
                ui::InputTextWithHint("Broker","Leave empty. Optional wss://your-own-server",broker,sizeof broker);
                ui::TextDisabled("Crane needs no server. Leave this empty unless you run your own CraneBroker.");
                if(*broker&&ui::SmallButton("Stop using the broker"))broker[0]='\0';
            }
            // TURN URIs can carry a password, so hide the field only when it holds one.
            bool secret=strchr(ice,'@')!=nullptr;
            ui::InputTextWithHint("ICE server","Empty: same network only",ice,sizeof ice,secret?ImGuiInputTextFlags_Password:0);
            ui::SameLine();
            if(ui::SmallButton("Default"))std::memcpy(ice,DefaultIce,sizeof DefaultIce);
            ui::TextDisabled("Default: Cloudflare's public STUN server, which only reports your public address.\nNo file data passes through it. For strict firewalls use turn:user:password@host:3478.\nThe ICE server is not saved.");
            if(ui::Button("Done")){
                std::ofstream(home/"profile.txt")<<name<<'\n'<<broker<<'\n';ui::CloseCurrentPopup();
            }
            ui::EndPopup();
        }
        if(credits){ui::OpenPopup("Credits");credits=false;}
        if(ui::BeginPopupModal("Credits",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextUnformatted("Logo");ui::SameLine(6*ui::GetFontSize());ui::TextUnformatted("Josh");ui::SameLine();
            ui::TextLinkOpenURL("github.com/joshcayo","https://github.com/joshcayo");
            ui::Spacing();if(ui::Button("Close",{9*ui::GetFontSize(),0}))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        if(about){ui::OpenPopup("About Crane");about=false;}
        if(ui::BeginPopupModal("About Crane",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextUnformatted("Crane " CRANE_VERSION "   /   C++20 + Dear ImGui\n\nShare only with people you trust.\nNames are chosen by peers. Review Contents before accepting.\nShort codes are swapped through Crane's meeting point, which only\never sees encrypted connection details, never your files.\nIf it can't be reached, Crane falls back to long codes and a reply code.");
            if(ui::Button("Close"))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
    }
};


fs::path profileDirectory(){
#ifdef _WIN32
    PWSTR dir=nullptr;
    require(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&dir)),"Cannot find LocalAppData");
    auto result=fs::path(dir)/"Crane";
    CoTaskMemFree(dir);
    return result;
#else
    char* dir=SDL_GetPrefPath("","Crane");
    require(dir!=nullptr,"Cannot find user data directory");
    auto result=path(dir);
    SDL_free(dir);
    return fs::canonical(result);
#endif
}

void run(bool smoke){
    if(!SDL_Init(SDL_INIT_VIDEO))throw std::runtime_error(SDL_GetError());
    struct TrialHome {
        fs::path dir;
        ~TrialHome(){if(!dir.empty()){std::error_code ec;fs::remove_all(dir,ec);}}
    } trial;
    if(smoke){
        auto scratch=fs::temp_directory_path()/("Crane-Trial-"+std::to_string(randombytes_random()));
        require(fs::create_directory(scratch),"Cannot create isolated test profile");
        trial.dir=scratch;home=scratch;
    }else home=managedProfile.empty()?profileDirectory():managedProfile;
    cache=home/"Cache"/"Received";
    fs::create_directories(cache);
    float scale=SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if(scale<=0)scale=1;
    window=SDL_CreateWindow("Crane",int(900*scale),int(600*scale),
        SDL_WINDOW_RESIZABLE|SDL_WINDOW_HIGH_PIXEL_DENSITY|SDL_WINDOW_HIDDEN);
    if(!window)throw std::runtime_error(SDL_GetError());
    SDL_SetWindowMinimumSize(window,650,420);
    frame.attach(window);
    auto* renderer=SDL_CreateRenderer(window,nullptr);
    if(!renderer)throw std::runtime_error(SDL_GetError());
    SDL_SetRenderVSync(renderer,1);
    IMGUI_CHECKVERSION();ui::CreateContext();
    auto& io=ui::GetIO();
    io.IniFilename=nullptr;
    io.ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard;
    require(ImGui_ImplSDL3_InitForSDLRenderer(window,renderer),"Cannot initialize window backend");
    require(ImGui_ImplSDLRenderer3_Init(renderer),"Cannot initialize renderer backend");
    if(!smoke)SDL_ShowWindow(window);
    {
        Desktop app;
        for(;;){
            SDL_Event e;
            while(SDL_PollEvent(&e)){
                ImGui_ImplSDL3_ProcessEvent(&e);
                if(e.type==SDL_EVENT_QUIT||e.type==SDL_EVENT_WINDOW_CLOSE_REQUESTED)exiting=true;
                if(e.type==SDL_EVENT_DROP_FILE&&e.drop.data)enqueuePath(path(e.drop.data));
                if(e.type==SDL_EVENT_WINDOW_FOCUS_GAINED)app.nextScan=0;   // back from the launcher: look for changes now
            }
            app.watchLauncher();
            app.scanModules();
            auto v=app.worker.get();
            if(exiting&&!app.choosing){
                if(restartRequested){
                    if(!(v.in||v.out)||confirm("Restart Crane to load the new modules? Resumable transfers will pause."))break;
                    restartRequested=false;   // declined: the modules still attach while Crane keeps running
                }else if(uninstallRequested){
                    if(!(v.in||v.out)||confirm("Close Crane so it can be uninstalled? Transfers in progress will stop."))break;
                    uninstallRequested=false;   // the uninstall helper gives up after a while and says so
                }else if(!(v.in||v.out)||confirm("Exit Crane? Resumable transfers will pause."))break;
                exiting=false;
            }
            if(SDL_GetWindowFlags(window)&SDL_WINDOW_MINIMIZED){
                app.finishSelection();SDL_Delay(80);continue;
            }
            fullscreen=SDL_GetWindowFlags(window)&SDL_WINDOW_FULLSCREEN;
            ImGui_ImplSDLRenderer3_NewFrame();ImGui_ImplSDL3_NewFrame();
            ui::GetStyle().FontScaleDpi=std::max(1.f,SDL_GetWindowDisplayScale(window)/io.DisplayFramebufferScale.y);
            ui::NewFrame();app.draw(v);ui::Render();
            SDL_SetRenderScale(renderer,io.DisplayFramebufferScale.x,io.DisplayFramebufferScale.y);
            SDL_SetRenderDrawColor(renderer,0,0,0,255);SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ui::GetDrawData(),renderer);
            SDL_RenderPresent(renderer);
            if(smoke){
#ifdef _WIN32
                if(std::string_view(SDL_GetCurrentVideoDriver())=="windows"){
                    require(customFrame&&(SDL_GetWindowFlags(window)&SDL_WINDOW_BORDERLESS)&&barHeight>0,
                            "Custom title bar unavailable");
                    SDL_Point drag{(dragLeft+dragRight)/2,barHeight/2};
                    SDL_Point close{dragRight+10,barHeight/2};
                    require(frame.hit(drag)==SDL_HITTEST_DRAGGABLE&&
                            frame.hit(close)==SDL_HITTEST_NORMAL,"Invalid caption hit areas");
                }
#endif
                break;
            }
            SDL_WaitEventTimeout(nullptr,ui::IsAnyItemActive()?8:30);
        }
    }
    ImGui_ImplSDLRenderer3_Shutdown();ImGui_ImplSDL3_Shutdown();ui::DestroyContext();
    SDL_DestroyRenderer(renderer);SDL_DestroyWindow(window);
}
}
int main(int argc,char** argv){
    bool smoke=argc==2&&std::string_view(argv[1])=="--smoke-test";
    int result=0;
    try{
        require(sodium_init()>=0,"Cannot initialize libsodium");
        if(argc==3&&std::string_view(argv[1])=="--managed-launcher"){
            managedLauncher=crane::path(argv[2]);
        }else if(argc==5&&std::string_view(argv[1])=="--managed-launcher"&&std::string_view(argv[3])=="--profile"){
            managedLauncher=crane::path(argv[2]);managedProfile=fs::absolute(crane::path(argv[4]));
        }
        for(int i=0;i<argc;++i)launchArgs.push_back(argv[i]);
        if(auto base=SDL_GetBasePath();base&&!managedLauncher.empty())crane::renewLauncher(crane::path(base),fs::absolute(managedLauncher));
        rtcInitLogger(RTC_LOG_ERROR,nullptr);rtcPreload();run(smoke);
        if(restartRequested){   // after the engine and its profile endpoint have shut down
            std::vector<const char*> args;
            // Through the launcher when there is one: it starts the newest Crane. After an update that is another file
            // than this one, and restarting this one would leave the old version running.
            auto launcher=managedLauncher.empty()?std::string():utf8(fs::absolute(managedLauncher)),profile=utf8(managedProfile);
            std::error_code gone;
            if(!launcher.empty()&&fs::is_regular_file(managedLauncher,gone)){
                args.push_back(launcher.c_str());
                if(!profile.empty()){args.push_back("--profile");args.push_back(profile.c_str());}
                args.push_back(nullptr);
                if(auto* p=SDL_CreateProcess(args.data(),false)){SDL_DestroyProcess(p);rtcCleanup();SDL_Quit();return result;}
                args.clear();
            }
            for(auto& a:launchArgs)args.push_back(a.c_str());
            std::string self;   // the absolute path of this executable: never resolved through PATH
#ifdef _WIN32
            std::wstring buf(32768,L'\0');
            buf.resize(GetModuleFileNameW(nullptr,buf.data(),(DWORD)buf.size()));
            self=utf8(fs::path(buf));
#else
            self=launchArgs[0];
            if(auto base=SDL_GetBasePath();base&&!crane::path(self).is_absolute())self=utf8(crane::path(base)/crane::path(self).filename());
#endif
            args[0]=self.c_str();
            args.push_back(nullptr);
            if(auto* p=SDL_CreateProcess(args.data(),false))SDL_DestroyProcess(p);
            else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Crane","Could not restart Crane. Open it again to use the new modules.",nullptr);
        }
    }catch(const std::exception& e){
        if(smoke)fprintf(stderr,"%s\n",e.what());
        else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Crane",e.what(),nullptr);
        result=1;
    }
    rtcCleanup();SDL_Quit();return result;
}
