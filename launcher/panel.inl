// The launcher window: choose modules, review and apply the change, and the update and recovery tools. It uses the
// desktop's frame (chrome.hpp), window setup and layout: a menu bar, SeparatorText headings, bordered two-column
// sections and wrapped status text, all in stock Dear ImGui.
static void explore(const fs::path& dir,SDL_Window* window){
    std::string url="file://";
#ifdef _WIN32
    url+='/';
#endif
    for(unsigned char ch:utf8(fs::absolute(dir).generic_u8string())){
        if((ch>='A'&&ch<='Z')||(ch>='a'&&ch<='z')||(ch>='0'&&ch<='9')||strchr("/:-._~",ch))url+=char(ch);
        else{char hex[4];snprintf(hex,sizeof hex,"%%%02X",ch);url+=hex;}
    }
    if(!SDL_OpenURL(url.c_str()))SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Crane Launcher",SDL_GetError(),window);
}
// The section layout the desktop uses for "Host a tunnel" and "Join a tunnel".
static bool beginSection(const char* id){
    ui::PushStyleVar(ImGuiStyleVar_CellPadding,{10,8});
    bool narrow=ui::GetContentRegionAvail().x<47*ui::GetFontSize();
    if(ui::BeginTable(id,narrow?1:2,ImGuiTableFlags_Borders|ImGuiTableFlags_Resizable|ImGuiTableFlags_SizingStretchSame))return true;
    ui::PopStyleVar();return false;
}
static void endSection(){ui::EndTable();ui::PopStyleVar();}
// Secondary text that wraps inside a section, in the stock disabled colour.
static void note(const char* text){
    ui::PushStyleColor(ImGuiCol_Text,ui::GetStyleColorVec4(ImGuiCol_TextDisabled));ui::TextWrapped("%s",text);ui::PopStyleColor();
}
static bool field(const char* label,char* buf,size_t size,const char* hint=""){
    ui::TextDisabled("%s",label);ui::SetNextItemWidth(-1);
    ui::PushID(label);bool edited=ui::InputTextWithHint("##field",hint,buf,size);ui::PopID();
    return edited;
}
struct Panel {
    Console& c;
    chrome::Frame& frame;
    features::Profile profile;
    features::ReleaseSet offered=components();
    std::set<std::string> selected;
    Args sent;
    std::future<json> pending;
    std::string status="Choose the modules Crane should load, then review the change.";
    json plan,candidate;
    char installRoot[80]{},updateRepo[1024]{},updateAnchor[1024]{};
    bool self=false,about=false;
    Panel(Console& client,chrome::Frame& f):c(client),frame(f),profile(c.store.load()),selected(profile.requested){}
    bool enabled(const std::string& id){return profile.installed.count(id)&&!profile.disabled.count(id);}
    void send(Args args){
        if(pending.valid())return;
        sent=args;status="Working...";
        pending=std::async(std::launch::async,[this,args]{return c.run(args);});
    }
    void poll(){
        if(!pending.valid()||pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            auto result=pending.get();
            auto cmd=sent.front();status="Ready.";
            if(cmd=="plan"){plan=result;status=result["blockers"].empty()?"Review the change below, then apply it.":"This change cannot be applied yet.";}
            else if(cmd=="apply"){
                profile=c.store.load();selected=profile.requested;plan=nullptr;
                status="Modules updated. Crane picks up the change within a few seconds.";
            }
            else if(cmd=="check-update"||cmd=="update"){
                candidate=result;
                SDL_strlcpy(installRoot,result.at("root").get_ref<const std::string&>().c_str(),sizeof installRoot);
                status=cmd=="update"?"Trial passed. Start the new version under Offline recovery.":"Update found. Review it before approving.";
            }
            else status=result.dump();
        }catch(const std::exception& e){status=e.what();}
    }
    void button(const char* label,Args args){if(ui::Button(label))send(args);}
    void menu(SDL_Window* window){
        if(!ui::BeginMenuBar())return;
        if(ui::BeginMenu("File")){
            if(ui::MenuItem("Open profile folder"))explore(c.home,window);
            ui::Separator();
            if(ui::MenuItem("Exit"))frame.closeRequested=true;
            ui::EndMenu();
        }
        if(ui::BeginMenu("View")){
            if(ui::MenuItem("Fullscreen","F11",frame.fullscreen))frame.toggleFullscreen();
            ui::EndMenu();
        }
        if(ui::BeginMenu("Help")){
            if(ui::MenuItem("About Crane Launcher"))about=true;
            ui::EndMenu();
        }
        ui::EndMenuBar();
    }
    void featuresSection(){
        ui::SeparatorText("Modules");
        ui::TextDisabled("Each module adds a menu to Crane. Removing one keeps its files and settings.");
        float em=ui::GetFontSize();
        if(ui::BeginTable("Modules",3,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable)){
            ui::TableSetupColumn("Module",ImGuiTableColumnFlags_WidthFixed,11*em);
            ui::TableSetupColumn("Adds",ImGuiTableColumnFlags_WidthStretch);
            ui::TableSetupColumn("State",ImGuiTableColumnFlags_WidthFixed,9*em);
            ui::TableHeadersRow();
            if(offered.components.empty()){
                ui::TableNextColumn();ui::TextDisabled("No modules are bundled with this launcher.");
            }
            for(auto& b:modules::catalog){
                auto it=offered.components.find(b.id);
                if(it==offered.components.end())continue;
                ui::PushID(b.id);ui::TableNextRow();ui::TableNextColumn();
                bool on=selected.count(b.id);
                if(ui::Checkbox(b.title,&on)){if(on)selected.insert(b.id);else selected.erase(b.id);plan=nullptr;}
                ui::TableNextColumn();ui::TextUnformatted(b.grant);
                if(*b.requires_){ui::SameLine();ui::TextDisabled("needs %s",modules::bundled(b.requires_)->title);}
                ui::TableNextColumn();
                if(enabled(b.id))ui::TextUnformatted(profile.requested.count(b.id)?"Active":"Active (needed)");
                else ui::TextDisabled("%s",profile.installed.count(b.id)?"Disabled":"Not installed");
                ui::PopID();
            }
            ui::EndTable();
        }
        Args args{"plan"};args.insert(args.end(),selected.begin(),selected.end());
        button("Review changes",args);
        if(!plan.is_object())return;
        ui::SameLine();
        ui::BeginDisabled(!plan["blockers"].empty()||plan["steps"].empty());
        if(ui::Button("Apply changes")){
            args[0]="apply";args.insert(args.begin()+1,plan["approval"].get<std::string>());send(args);
        }
        ui::EndDisabled();
        if(plan["steps"].empty()&&plan["blockers"].empty()){ui::SameLine();ui::TextDisabled("Nothing to change");}
        if(beginSection("Plan")){
            ui::TableNextColumn();
            ui::TextUnformatted("Changes");ui::Spacing();
            for(auto& s:plan["steps"])ui::BulletText("%s",s.get_ref<const std::string&>().c_str());
            for(auto& s:plan["required"])note((s.get<std::string>()+" is added because another module needs it").c_str());
            if(plan["steps"].empty())ui::TextDisabled("None");
            ui::TableNextColumn();
            ui::TextUnformatted("Permissions and blockers");ui::Spacing();
            for(auto& s:plan["permissions"])ui::BulletText("%s",s.get_ref<const std::string&>().c_str());
            for(auto& s:plan["blockers"])ui::TextWrapped("%s",s.get_ref<const std::string&>().c_str());
            if(plan["permissions"].empty()&&plan["blockers"].empty())ui::TextDisabled("No new permissions");
            endSection();
        }
    }
    void maintenanceSection(){
        ui::SeparatorText("Updates and recovery");
        std::string kind=self?"launcher":"core";
        if(!beginSection("Maintenance"))return;
        ui::TableNextColumn();
        ui::TextUnformatted("Development channel");ui::Spacing();
        bool edit=field("Repository folder or HTTPS",updateRepo,sizeof updateRepo);
        edit|=field("Trusted root file",updateAnchor,sizeof updateAnchor);
        edit|=ui::Checkbox("Update the launcher instead of Crane",&self);
        if(edit)candidate=nullptr;
        button("Check for update",{"check-update",updateRepo,updateAnchor,kind});
        if(candidate.is_object()){
            ui::TextDisabled("%s",candidate.value("file","").c_str());
            ui::TextDisabled("%s bytes   /   sha256 %.16s...",std::to_string(candidate.value("bytes",uint64_t(0))).c_str(),candidate.value("sha256","").c_str());
            if(!candidate.contains("status"))button("Approve trial and install",{"update",updateRepo,updateAnchor,kind,candidate.at("approval")});
        }
        note("A trial run checks every update. Only use an independently verified Crane root.");
        ui::TableNextColumn();
        ui::TextUnformatted("Offline recovery");ui::Spacing();
        field("Repository identity",installRoot,sizeof installRoot);
        button("Show versions",{"status",installRoot});ui::SameLine();
        button("Start active version",{"start",installRoot,kind});
        if(ui::Button("Roll back..."))ui::OpenPopup("Return to previous version?");
        if(ui::BeginPopupModal("Return to previous version?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::Text("Switch %s back to the previous verified slot?",kind=="core"?"Crane":"the launcher");
            float em=ui::GetFontSize();
            if(ui::Button("Roll back",{9*em,0})){send({"rollback",installRoot,kind,"--confirm"});ui::CloseCurrentPopup();}
            ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        endSection();
    }
    void draw(SDL_Window* window){
        poll();
        frame.draw();
        if(ui::IsKeyPressed(ImGuiKey_F11))frame.toggleFullscreen();
        auto* vp=ui::GetMainViewport();
        ui::SetNextWindowPos(vp->WorkPos);ui::SetNextWindowSize(vp->WorkSize);
        ui::Begin("Crane Launcher",nullptr,ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoMove|
            ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoBringToFrontOnFocus|ImGuiWindowFlags_MenuBar);
        menu(window);
        ui::Spacing();
        ui::TextUnformatted("Crane Launcher");ui::SameLine();ui::TextDisabled("%s",utf8(c.home).c_str());
        ui::Spacing();
        ui::BeginDisabled(pending.valid());
        featuresSection();
        ui::Spacing();
        maintenanceSection();
        ui::EndDisabled();
        ui::Spacing();ui::Separator();
        ui::TextWrapped("%s",status.c_str());
        if(about){ui::OpenPopup("About Crane Launcher");about=false;}
        if(ui::BeginPopupModal("About Crane Launcher",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::TextUnformatted("Crane Launcher 0.1   /   C++20 + Dear ImGui\n\nInstalls the modules Crane attaches to and keeps Crane up to date.\nModules are verified by SHA-256 before Crane loads them.");
            if(ui::Button("Close"))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        ui::End();
    }
};
int gui(Console& c,bool smoke){
    check(SDL_Init(SDL_INIT_VIDEO),SDL_GetError());
    // The same window setup as the desktop (app.cpp run()).
    float scale=SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if(scale<=0)scale=1;
    auto window=SDL_CreateWindow("Crane Launcher",int(780*scale),int(620*scale),
        SDL_WINDOW_RESIZABLE|SDL_WINDOW_HIGH_PIXEL_DENSITY|SDL_WINDOW_HIDDEN);
    check(window,SDL_GetError());
    SDL_SetWindowMinimumSize(window,600,420);
    chrome::Frame frame;
    frame.attach(window);
    auto renderer=SDL_CreateRenderer(window,nullptr);check(renderer,SDL_GetError());
    SDL_SetRenderVSync(renderer,1);
    IMGUI_CHECKVERSION();ui::CreateContext();
    auto& io=ui::GetIO();
    io.IniFilename=nullptr;
    io.ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard;
    check(ImGui_ImplSDL3_InitForSDLRenderer(window,renderer)&&ImGui_ImplSDLRenderer3_Init(renderer),"Renderer initialization failed");
    if(!smoke)SDL_ShowWindow(window);
    int result=0;
    {
        Panel p(c,frame);
        for(;;){
            SDL_Event e;
            while(SDL_PollEvent(&e)){
                ImGui_ImplSDL3_ProcessEvent(&e);
                if(e.type==SDL_EVENT_QUIT||e.type==SDL_EVENT_WINDOW_CLOSE_REQUESTED)frame.closeRequested=true;
            }
            if(frame.closeRequested)break;
            if(SDL_GetWindowFlags(window)&SDL_WINDOW_MINIMIZED){p.poll();SDL_Delay(80);continue;}
            frame.fullscreen=SDL_GetWindowFlags(window)&SDL_WINDOW_FULLSCREEN;
            ImGui_ImplSDLRenderer3_NewFrame();ImGui_ImplSDL3_NewFrame();
            ui::GetStyle().FontScaleDpi=std::max(1.f,SDL_GetWindowDisplayScale(window)/io.DisplayFramebufferScale.y);
            ui::NewFrame();p.draw(window);ui::Render();
            SDL_SetRenderScale(renderer,io.DisplayFramebufferScale.x,io.DisplayFramebufferScale.y);
            SDL_SetRenderDrawColor(renderer,0,0,0,255);SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ui::GetDrawData(),renderer);
            SDL_RenderPresent(renderer);
            if(smoke){
#ifdef _WIN32
                // The same caption checks as the desktop smoke test: a real drag strip and a clickable close control.
                if(std::string_view(SDL_GetCurrentVideoDriver())=="windows"){
                    check(frame.custom&&(SDL_GetWindowFlags(window)&SDL_WINDOW_BORDERLESS)&&frame.barHeight>0,"Custom title bar unavailable");
                    SDL_Point drag{(frame.dragLeft+frame.dragRight)/2,frame.barHeight/2};
                    SDL_Point close{frame.dragRight+10,frame.barHeight/2};
                    check(frame.hit(drag)==SDL_HITTEST_DRAGGABLE&&frame.hit(close)==SDL_HITTEST_NORMAL,"Invalid caption hit areas");
                }
#endif
                break;
            }
            SDL_WaitEventTimeout(nullptr,ui::IsAnyItemActive()?8:30);
        }
    }
    ImGui_ImplSDLRenderer3_Shutdown();ImGui_ImplSDL3_Shutdown();ui::DestroyContext();
    SDL_DestroyRenderer(renderer);SDL_DestroyWindow(window);SDL_Quit();return result;
}
