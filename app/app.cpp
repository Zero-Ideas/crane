#include "cache.hpp"
#include "ipc.hpp"
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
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
SDL_Window* window=nullptr;
fs::path managedProfile,managedLauncher;
bool exiting=false,fullscreen=false;
bool customFrame=false;
int dragLeft=0,dragRight=0,barHeight=0;
SDL_HitTestResult SDLCALL hitTest(SDL_Window* w,const SDL_Point* p,void*){
    if(fullscreen)return SDL_HITTEST_NORMAL;
    if(!(SDL_GetWindowFlags(w)&SDL_WINDOW_MAXIMIZED)){
        int width,height;SDL_GetWindowSize(w,&width,&height);
        int edge=std::max(4,barHeight/6);
        bool left=p->x<edge,right=p->x>=width-edge;
        if(p->y<edge)return left?SDL_HITTEST_RESIZE_TOPLEFT:right?SDL_HITTEST_RESIZE_TOPRIGHT:SDL_HITTEST_RESIZE_TOP;
        if(p->y>=height-edge)return left?SDL_HITTEST_RESIZE_BOTTOMLEFT:right?SDL_HITTEST_RESIZE_BOTTOMRIGHT:SDL_HITTEST_RESIZE_BOTTOM;
        if(left)return SDL_HITTEST_RESIZE_LEFT;
        if(right)return SDL_HITTEST_RESIZE_RIGHT;
    }
    if(p->y<barHeight&&p->x>=dragLeft&&p->x<dragRight)return SDL_HITTEST_DRAGGABLE;
    return SDL_HITTEST_NORMAL;
}
void toggleFullscreen();
void maximize(){
    if(fullscreen)SDL_SetWindowFullscreen(window,false);
    else if(SDL_GetWindowFlags(window)&SDL_WINDOW_MAXIMIZED)SDL_RestoreWindow(window);
    else SDL_MaximizeWindow(window);
}
void titleBar(){
    if(!customFrame)return;
    ui::PushStyleColor(ImGuiCol_MenuBarBg,ui::GetStyleColorVec4(ImGuiCol_TitleBgActive));
    bool visible=ui::BeginMainMenuBar();
    ui::PopStyleColor();
    if(!visible)return;
    float em=ui::GetFontSize(),width=roundf(em*2.4f);
    bool restore=fullscreen||(SDL_GetWindowFlags(window)&SDL_WINDOW_MAXIMIZED);
    if(ui::BeginMenu("Crane")){
        if(ui::MenuItem("Minimize"))SDL_MinimizeWindow(window);
        if(ui::MenuItem(restore?"Restore":"Maximize"))maximize();
        if(ui::MenuItem("Fullscreen","F11",fullscreen))toggleFullscreen();
        ui::Separator();
        if(ui::MenuItem("Close"))exiting=true;
        ui::EndMenu();
    }
    dragLeft=int(ui::GetCursorScreenPos().x);
    dragRight=int(ui::GetWindowWidth()-width*3);
    barHeight=int(ui::GetWindowHeight());
    auto* dl=ui::GetWindowDrawList();
    auto color=ui::GetColorU32(ImGuiCol_Text);
    for(int i=0;i<3;++i){
        ui::SetCursorScreenPos({dragRight+i*width,ui::GetWindowPos().y});
        ui::PushID(i);
        bool clicked=ui::InvisibleButton("caption",{width,float(barHeight)});
        auto p=ui::GetItemRectMin();
        if(ui::IsItemHovered()||ui::IsItemActive())
            dl->AddRectFilled(p,ui::GetItemRectMax(),i==2?IM_COL32(165,34,42,255):ui::GetColorU32(ImGuiCol_ButtonHovered));
        float x=floorf(p.x+width/2),y=floorf(p.y+barHeight/2),r=roundf(em*.29f);
        if(i==0)dl->AddLine({x-r,y},{x+r,y},color);
        if(i==1){
            float d=restore?roundf(r*.55f):0;
            dl->AddRect({x-r,y-r+d},{x+r+1-d,y+r+1},color);
            if(restore){
                dl->AddLine({x-r+d,y-r+d},{x-r+d,y-r},color);
                dl->AddLine({x-r+d,y-r},{x+r,y-r},color);
                dl->AddLine({x+r,y-r},{x+r,y+r-d},color);
                dl->AddLine({x+r,y+r-d},{x+r-d,y+r-d},color);
            }
        }
        if(i==2){
            dl->AddLine({x-r,y-r},{x+r,y+r},color);
            dl->AddLine({x-r,y+r},{x+r,y-r},color);
        }
        if(clicked){
            if(i==0)SDL_MinimizeWindow(window);
            if(i==1)maximize();
            if(i==2)exiting=true;
        }
        ui::PopID();
    }
    ui::EndMainMenuBar();
}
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
void toggleFullscreen(){
    if(SDL_SetWindowFullscreen(window,!fullscreen))fullscreen=!fullscreen;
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
    char name[65]="Guest",invite[384]={},broker[384]={},ice[512]={},ip[64]={};
    std::vector<Delivery> history;
    bool cacheReadable=true;
    std::string uiError;
    bool settings=false,about=false;
    std::unique_ptr<SDL_Process,decltype(&SDL_DestroyProcess)> featureWindow{nullptr,SDL_DestroyProcess};
#include "group.inl"
    Desktop(){
        try{server=std::make_unique<ipc::Server>(engine,home);}catch(const std::exception&){}   // another engine already serves this profile
        std::ifstream preference(home/"always-on-top.txt");
        topmost=preference.get()!='0';
        applyTopmost();
        std::ifstream f(home/"profile.txt");
        if(f){f.getline(name,sizeof name);f.getline(broker,sizeof broker);}
        refresh();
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
        Config cfg{name,broker,ice,ip};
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
    void menu(const View& v){
        if(!ui::BeginMenuBar())return;
        if(ui::BeginMenu("File")){
            if(ui::MenuItem("Add files..."))add(false);
            if(ui::MenuItem("Add folder..."))add(true);
            ui::Separator();
            if(ui::MenuItem("Open Cache"))explore(cache);
            if(ui::MenuItem("Settings..."))settings=true;
            ui::Separator();
            if(ui::MenuItem("Exit"))exiting=true;
            ui::EndMenu();
        }
        if(ui::BeginMenu("Tunnel")){
            ui::MenuItem("Send to multiple people...",nullptr,&showGroup);
            if(ui::MenuItem("Create",nullptr,false,v.phase==View::Idle))connect(false);
            if(ui::MenuItem("Copy code",nullptr,false,v.phase==View::Waiting))copyCode(v);
            if(ui::MenuItem("Close tunnel",nullptr,false,v.phase!=View::Idle))disconnect(v);
            ui::EndMenu();
        }
        if(ui::BeginMenu("View")){
            if(ui::MenuItem("Fullscreen","F11",fullscreen))toggleFullscreen();
            ui::EndMenu();
        }
        if(ui::BeginMenu("Settings")){
            if(ui::MenuItem("Preferences..."))settings=true;
            if(featureWindow&&SDL_WaitProcess(featureWindow.get(),false,nullptr))featureWindow.reset();
            if(ui::MenuItem("Features...",nullptr,false,!featureWindow)){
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
                const char* args[]={u.c_str(),"--features",nullptr,nullptr,nullptr};
                if(!profile.empty()){args[1]="--profile";args[2]=profile.c_str();args[3]="--features";}
                if(launch.is_absolute())featureWindow.reset(SDL_CreateProcess(args,false));
                if(!featureWindow)uiError="Install CraneLauncher from the desktop archive alongside Crane to manage features.";
            }
            ui::EndMenu();
        }
        if(ui::BeginMenu("Help")){
            if(ui::MenuItem("About Crane"))about=true;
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
    void identity(const View& v){
        float f=ui::GetFontSize();
        ui::AlignTextToFramePadding();
        ui::TextUnformatted("Display name");ui::SameLine();
        ui::SetNextItemWidth(std::min(14*f,ui::GetContentRegionAvail().x*.42f));
        ui::BeginDisabled(v.phase!=View::Idle);
        ui::InputText("##name",name,sizeof name);
        ui::EndDisabled();
        if(ui::GetContentRegionAvail().x>34*f)ui::SameLine();
        ui::TextDisabled(*broker?"Internet broker":"Local network");
        float x=ui::GetWindowContentRegionMax().x-ui::CalcTextSize("Always on top").x-
                ui::GetFrameHeight()-ui::GetStyle().ItemInnerSpacing.x;
        if(ui::GetItemRectMax().x+10<x)ui::SameLine(x);
        if(ui::Checkbox("Always on top",&topmost)){
            applyTopmost();
            std::ofstream(home/"always-on-top.txt")<<(topmost?1:0);
        }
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
        bool narrow=ui::GetContentRegionAvail().x<47*ui::GetFontSize();
        ui::PushStyleVar(ImGuiStyleVar_CellPadding,{10,8});
        if(ui::BeginTable("Connection",narrow?1:2,ImGuiTableFlags_Borders|ImGuiTableFlags_Resizable|ImGuiTableFlags_SizingStretchSame)){
            ui::TableNextColumn();
            ui::TextUnformatted("Host a tunnel");
            ui::Spacing();
            if(v.phase==View::Waiting){
                ui::TextDisabled("Your join code");
                char code[64];snprintf(code,sizeof code,"%s",v.code.c_str());
                ui::SetNextItemWidth(-1);
                ui::InputText("##mycode",code,sizeof code,ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
                if(ui::Button(Clock::now()-copied<2s?"Copied!":"Copy code"))copyCode(v);
                ui::SameLine();
                if(ui::Button("Close tunnel"))disconnect(v);
                if(!v.endpoint.empty())ui::TextDisabled("Local address   %s",v.endpoint.c_str());
                else ui::TextDisabled("Waiting for a peer via broker");
            } else if(v.phase==View::Approval){
                ui::TextWrapped("%s wants to connect.",v.peer.c_str());
                if(ui::Button("Approve"))worker.approve();
                ui::SameLine();if(ui::Button("Deny"))disconnect(v);
            } else if(v.phase==View::Starting){
                ui::TextDisabled("Creating an invitation...");
                if(ui::Button("Cancel"))disconnect(v);
            } else {
                ui::TextDisabled("Your join code");
                char empty[1]={};
                ui::SetNextItemWidth(-1);
                ui::InputTextWithHint("##unusedcode","Create a private code for one person",empty,sizeof empty,ImGuiInputTextFlags_ReadOnly);
                ui::BeginDisabled(!canJoin);
                if(ui::Button("Create code"))connect(false);
                ui::EndDisabled();
            }
            ui::TableNextColumn();
            ui::TextUnformatted("Join a tunnel");
            ui::Spacing();
            if(v.phase==View::Joining||v.phase==View::Connecting){
                ui::TextDisabled(v.phase==View::Joining?"Waiting for host approval...":"Connecting securely...");
                if(!v.endpoint.empty())ui::TextDisabled("Address   %s",v.endpoint.c_str());
                if(ui::Button("Cancel connection"))disconnect(v);
            } else {
                ui::BeginDisabled(!canJoin);
                ui::TextDisabled("Peer join code");
                ui::SetNextItemWidth(-1);
                bool enter=ui::InputTextWithHint("##join","Paste a code here",invite,sizeof invite,ImGuiInputTextFlags_EnterReturnsTrue);
                if(ui::Button("Paste")){
                    if(const char* clip=ui::GetClipboardText()){
                        if(strlen(clip)<sizeof invite)snprintf(invite,sizeof invite,"%s",clip);
                        else uiError="Clipboard text is too long for an invite.";
                    }
                }
                ui::SameLine();
                ui::BeginDisabled(!invite[0]);
                if(ui::Button("Join")||(enter&&invite[0]))connect(true);
                ui::EndDisabled();ui::EndDisabled();
            }
            ui::EndTable();
        }
        ui::PopStyleVar();
    }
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
            ui::TextWrapped("%s / %s    %s/s",sizeText(bytes).c_str(),sizeText(j.total).c_str(),sizeText((uint64_t)j.speed).c_str());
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
        if(showGroup)groupPanel();
        ui::Spacing();
        identity(v);
        ui::Spacing();
        connections(v);
        transfers(v);
        if(!v.error.empty())ui::TextWrapped("%s",v.error.c_str());
        if(!uiError.empty())ui::TextWrapped("%s",uiError.c_str());
        if(!v.notice.empty()&&v.notice!="Delivered and verified"&&v.notice!="Received and verified")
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
        resumePopup(v);
        if(settings){ui::OpenPopup("Settings");settings=false;}
        if(ui::BeginPopupModal("Settings",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextDisabled("Changes apply to the next tunnel.");
            ui::InputText("Display name",name,sizeof name);
            ui::InputTextWithHint("Bind IPv4","Automatic (LAN only)",ip,sizeof ip);
            ui::InputTextWithHint("Broker","Empty for LAN or wss://your-server",broker,sizeof broker);
            ui::InputTextWithHint("ICE server","Optional stun: or turn: URI",ice,sizeof ice,ImGuiInputTextFlags_Password);
            ui::TextDisabled("The ICE server and bind address stay in memory only.");
            if(ui::Button("Done")){
                std::ofstream(home/"profile.txt")<<name<<'\n'<<broker<<'\n';ui::CloseCurrentPopup();
            }
            ui::EndPopup();
        }
        if(about){ui::OpenPopup("About Crane");about=false;}
        if(ui::BeginPopupModal("About Crane",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextUnformatted("Crane 0.1   /   C++20 + Dear ImGui\n\nShare only with people you trust.\nNames are chosen by peers. Review Contents before accepting.\nLAN invites include your local address.\nFor internet transfers both peers need the same broker.");
            if(ui::Button("Close"))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        ui::End();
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
    customFrame=SDL_SetWindowHitTest(window,hitTest,nullptr)&&SDL_SetWindowBordered(window,false);
    if(!customFrame)SDL_SetWindowHitTest(window,nullptr,nullptr);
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
            }
            auto v=app.worker.get();
            if(exiting&&!app.choosing){
                if(!(v.in||v.out)||confirm("Exit Crane? Resumable transfers will pause."))break;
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
                    require(hitTest(window,&drag,nullptr)==SDL_HITTEST_DRAGGABLE&&
                            hitTest(window,&close,nullptr)==SDL_HITTEST_NORMAL,"Invalid caption hit areas");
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
        rtcInitLogger(RTC_LOG_ERROR,nullptr);rtcPreload();run(smoke);
    }catch(const std::exception& e){
        if(smoke)fprintf(stderr,"%s\n",e.what());
        else SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Crane",e.what(),nullptr);
        result=1;
    }
    rtcCleanup();SDL_Quit();return result;
}
