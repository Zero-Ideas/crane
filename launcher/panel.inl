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
struct Mode {
    bool fromCrane=false;      // opened from Crane's Settings > Features: Crane is running
    bool customProfile=false;  // started with --profile: Crane gets the same one
    std::string message;       // shown first, e.g. why Crane could not start
    bool uninstall=false;      // opened from Settings > Apps: show the uninstall dialog at once
};
struct Panel {
    Console& c;
    chrome::Frame& frame;
    Mode mode;
    features::Profile profile;
    features::ReleaseSet offered=components(moduleSource(c.home));
    json installed=c.run({"release-info"});   // the active release set and the update channel
    json offer;                                 // the last release-check answer
    std::future<json> checking;                 // checks run beside the UI; a download blocks it like an apply
    std::string updateStatus;
    std::set<std::string> selected;
    std::future<json> pending;
    std::string status;
    json candidate;
    char installRoot[80]{},updateRepo[1024]{},updateAnchor[1024]{};
    bool self=false,about=false,askUninstall=false;
    bool inInstallFolder=runningInstalled();   // this launcher runs from the installation folder
    bool desktopIcon=true;
    Removal removal;
    int exitCode=0;
    Panel(Console& client,chrome::Frame& f,Mode m):c(client),frame(f),mode(std::move(m)),profile(c.store.load()),selected(profile.requested){
        status=!mode.message.empty()?mode.message:mode.fromCrane?"Change the modules Crane loads. Apply changes restarts Crane with them.":
               "Choose the modules you want, then Apply changes, or just Launch Crane. Next time Crane starts directly.";
        askUninstall=mode.uninstall;
        if(firstInstall()&&mode.message.empty())status.clear();
        try{if(!c.sync().empty()){profile=c.store.load();selected=profile.requested;}}catch(const std::exception&){}
        startCheck();
    }
    // Not installed yet: this screen is the installer, and modules are chosen before anything is downloaded.
    bool firstInstall(){return !inInstallFolder&&!mode.fromCrane;}
    // Sent on its own: no Crane on this computer yet, everything comes from the channel.
    bool bare(){return offered.components.empty()&&version()=="unknown";}
    // A module's own download size from the last release check, or 0 when not known yet.
    uint64_t moduleBytes(const char* id){
        if(!offer.is_object()||!offer.contains("sizes"))return 0;
        return offer["sizes"]["modules"].value(id,uint64_t(0));
    }
    bool hasChannel(){return installed.value("channel",json()).is_string();}
    std::string version(){return installed.value("version",json()).is_string()?installed["version"].get<std::string>():"unknown";}
    void startCheck(){
        if(checking.valid()||!hasChannel())return;
        updateStatus="Checking for updates...";
        checking=std::async(std::launch::async,[this]{return c.run({"release-check"});});
    }
    void pollCheck(){
        if(!checking.valid()||checking.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            offer=checking.get();
            updateStatus=offer["update"]?"Crane "+offer["available"].get<std::string>()+" is available.":"Crane is up to date.";
        }catch(const std::exception& e){offer=nullptr;updateStatus=std::string("Could not check for updates: ")+e.what();}
    }
    bool enabled(const std::string& id){return profile.installed.count(id)&&!profile.disabled.count(id);}
    fs::path craneHome(){return mode.customProfile?c.home:c.engineHome;}
    // Leaves the launcher for Crane: from Crane, closing is enough; otherwise start it first.
    void launch(int code=0){
        markSeen(c.home);
        if(!mode.fromCrane){
            auto why=startCrane(c.home,craneHome(),mode.customProfile);
            if(!why.empty()){status=why;return;}
        }
        exitCode=mode.fromCrane?code:0;
        frame.closeRequested=true;
    }
    release::Progress progress;   // the running or last job: bytes and log, shown under the status line
    fs::path logFile(){return c.home/"logs"/"install.log";}
    void runAsync(std::function<json()> work,std::string label="Working"){
        if(pending.valid())return;
        status=label+"...";
        progress.begin(label,logFile());
        pending=std::async(std::launch::async,[this,work=std::move(work)]{
            release::Reporting reporting(&progress);
            try{auto r=work();progress.end("Finished");return r;}
            catch(const std::exception& e){progress.end(std::string("Failed: ")+e.what());throw;}
        });
    }
    // Apply in one step: plan the selection, apply it if nothing blocks it, then (re)start Crane with the result.
    void apply(){
        Args ids(selected.begin(),selected.end());
        runAsync([this,ids]{
            Args plan{"plan"};plan.insert(plan.end(),ids.begin(),ids.end());
            auto p=c.run(plan);
            if(!p["blockers"].empty())return json{{"kind","apply"},{"blocked",p["blockers"]}};
            if(!p["steps"].empty()){
                Args a{"apply",p["approval"].get<std::string>()};a.insert(a.end(),ids.begin(),ids.end());
                c.run(a);
            }
            return json{{"kind","apply"},{"changed",!p["steps"].empty()}};
        },"Applying module changes");
    }
    void poll(){
        if(!pending.valid()||pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            auto result=pending.get();
            auto kind=result.value("kind","");
            if(kind=="apply"){
                profile=c.store.load();selected=profile.requested;
                if(result.contains("blocked")){
                    status="This change cannot be applied:";
                    for(auto& b:result["blocked"])status+="\n"+b.get<std::string>();
                    return;
                }
                status=result["changed"]?"Modules updated. Starting Crane...":"Nothing changed. Starting Crane...";
                launch(result["changed"]?chrome::RestartCrane:0);
            }else if(kind=="install"){
                // The installed launcher takes over and starts Crane with the chosen modules straight away.
                markSeen(c.home);
                auto why=startInstalled(mode.customProfile?c.home:c.engineHome,mode.customProfile);
                if(!why.empty()){status=why;return;}
                frame.closeRequested=true;
            }else if(kind=="download"){
                installed=c.run({"release-info"});offer=nullptr;
                offered=components(moduleSource(c.home));profile=c.store.load();selected=profile.requested;
                updateStatus="Crane "+version()+" is ready.";
                status=mode.fromCrane?"Updated. Restarting Crane...":"Updated. Starting Crane...";
                launch(chrome::RestartCrane);
            }else if(kind=="update"){
                candidate=result["result"];
                SDL_strlcpy(installRoot,candidate.at("root").get_ref<const std::string&>().c_str(),sizeof installRoot);
                status=result["cmd"]=="update"?"Trial passed. Start the new version under Offline recovery.":"Update found. Review it before approving.";
            }else status=result.dump();
        }catch(const std::exception& e){status=e.what();}
    }
    void command(const char* label,Args args){
        if(!ui::Button(label))return;
        runAsync([this,args]{
            auto r=c.run(args);
            if(args[0]=="check-update"||args[0]=="update")return json{{"kind","update"},{"cmd",args[0]},{"result",r}};
            return r;
        },std::string(label));
    }
    void menu(SDL_Window* window){
        if(!ui::BeginMenuBar())return;
        if(ui::BeginMenu("File")){
            if(ui::MenuItem(mode.fromCrane?"Back to Crane":"Launch Crane"))launch();
            if(ui::MenuItem("Open profile folder"))explore(c.home,window);
            ui::Separator();
            if(ui::MenuItem("Uninstall Crane..."))askUninstall=true;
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
    // The main action, larger than everything else so it reads first.
    bool bigButton(const char* label){
        float em=ui::GetFontSize();
        ui::PushFont(nullptr,em*1.5f);
        ui::PushStyleColor(ImGuiCol_Button,ui::GetStyleColorVec4(ImGuiCol_ButtonHovered));
        ui::PushStyleColor(ImGuiCol_ButtonHovered,ui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        bool go=ui::Button(label,{-1,ui::GetFontSize()*2.6f});
        ui::PopStyleColor(2);ui::PopFont();
        return go;
    }
    void launchButton(){
        if(firstInstall()){
            ui::SeparatorText("2. Install");
            std::string label=bare()?"Download and install Crane":"Install Crane";
            if(offer.is_object()&&offer.contains("sizes")&&bare()){
                uint64_t total=offer["sizes"].value("crane",uint64_t(0));
                for(auto& id:withDependencies(selected))total+=moduleBytes(id.c_str());
                label+="  ("+release::byteText(total)+")";
            }
            if(bigButton(label.c_str())){
                auto chosen=selected;
                runAsync([this,chosen]{installCrane(c,desktopIcon,chosen);return json{{"kind","install"}};},"Installing Crane");
            }
            ui::TextDisabled("Gets the newest Crane%s, checks its signatures and installs it to %s for you only. No administrator rights needed.",
                             hasChannel()?" from GitHub":"",utf8(installDir()).c_str());
            ui::Checkbox("Desktop shortcut",&desktopIcon);
            ui::SameLine();ui::TextDisabled("A Start menu shortcut and a Settings > Apps entry are always added.");
            if(!bare()&&ui::SmallButton("Run without installing"))launch();
            return;
        }
        if(bigButton(mode.fromCrane?"Back to Crane":"Launch Crane"))launch();
        if(!mode.fromCrane)ui::TextDisabled("Starts Crane with the modules marked Active below.");
    }
    void featuresSection(){
        bool installing=firstInstall();
        ui::SeparatorText(installing?"1. Choose modules":"Modules");
        note(installing?"Crane sends files on its own. Each module you tick adds a tab to Crane, and only ticked modules are "
                        "downloaded. You can add or remove them later from Crane's Settings menu.":
                        "Each module adds a tab to Crane. Removing one keeps its files and settings.");
        float em=ui::GetFontSize();
        auto needed=withDependencies(selected);
        bool any=false;
        if(ui::BeginTable("Modules",3,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable)){
            ui::TableSetupColumn("Module",ImGuiTableColumnFlags_WidthFixed,11*em);
            ui::TableSetupColumn("What it adds",ImGuiTableColumnFlags_WidthStretch);
            ui::TableSetupColumn(installing?"Download":"State",ImGuiTableColumnFlags_WidthFixed,9*em);
            ui::TableHeadersRow();
            for(auto& b:modules::catalog){
                // Before installing, every module this Crane knows; afterwards, those the installed release offers.
                if(!installing&&!offered.components.count(b.id))continue;
                any=true;
                ui::PushID(b.id);ui::TableNextRow();ui::TableNextColumn();
                bool on=needed.count(b.id),forced=on&&!selected.count(b.id);
                ui::BeginDisabled(forced);
                if(ui::Checkbox(b.title,&on)){if(on)selected.insert(b.id);else selected.erase(b.id);}
                ui::EndDisabled();
                ui::TableNextColumn();ui::TextUnformatted(b.grant);
                if(forced){
                    for(auto& id:selected)if(auto m=modules::bundled(id);m&&std::string(m->requires_)==b.id){
                        ui::SameLine();ui::TextDisabled("(needed by %s)",m->title);break;
                    }
                }else if(*b.requires_){ui::SameLine();ui::TextDisabled("(also adds %s)",modules::bundled(b.requires_)->title);}
                ui::TableNextColumn();
                if(installing){
                    auto bytes=moduleBytes(b.id);
                    if(!modules::providesLibrary(b))ui::TextDisabled("included");
                    else if(bytes)ui::TextUnformatted(release::byteText(bytes).c_str());
                    else ui::TextDisabled("-");
                }else if(enabled(b.id))ui::TextUnformatted(profile.requested.count(b.id)?"Active":"Active (needed)");
                else ui::TextDisabled("%s",profile.installed.count(b.id)?"Disabled":"Not installed");
                ui::PopID();
            }
            if(!any){ui::TableNextColumn();ui::TextDisabled("This Crane offers no modules.");}
            ui::EndTable();
        }
        if(installing)return;   // the install button applies the choice
        // What Apply changes will do, worked out from the checkboxes. Dependencies are added on apply.
        auto title=[](const std::string& id){auto b=modules::bundled(id.c_str());return std::string(b?b->title:id.c_str());};
        std::string add,remove;
        for(auto& id:selected)if(!profile.requested.count(id))add+=(add.empty()?"":", ")+title(id);
        for(auto& id:profile.requested)if(!selected.count(id))remove+=(remove.empty()?"":", ")+title(id);
        bool changed=!add.empty()||!remove.empty();
        ui::BeginDisabled(!changed);
        if(ui::Button("Apply changes"))apply();
        ui::EndDisabled();
        ui::SameLine();
        if(!changed)ui::TextDisabled("Tick or clear modules to change them.");
        else{
            std::string what=(add.empty()?"":"Add "+add)+(!add.empty()&&!remove.empty()?"; ":"")+(remove.empty()?"":"Remove "+remove);
            ui::TextDisabled("%s, then %s Crane. New modules are downloaded if needed.",what.c_str(),mode.fromCrane?"restart":"start");
        }
    }
    void maintenanceSection(){
        pollCheck();
        ui::SeparatorText("Updates");
        if(version()=="unknown")ui::Text("Crane is not downloaded yet");   // a launcher sent on its own
        else{
            ui::Text("Crane %s",version().c_str());
            ui::SameLine();
            ui::TextDisabled(installed.value("downloaded",false)?"(downloaded update)":"(from releases/%s)",installed.value("platform","").c_str());
        }
        if(!hasChannel())note("This build has no update channel. Updates come from a newer releases folder.");
        else{
            ui::BeginDisabled(checking.valid());
            if(ui::Button("Check for updates"))startCheck();
            ui::EndDisabled();
            if(!bare()&&offer.is_object()&&offer.value("update",false)){
                ui::SameLine();
                std::string label="Download "+offer["available"].get<std::string>()+(offer.contains("download")?" ("+release::byteText(offer["download"].get<uint64_t>())+")":"")+" and restart";
                if(ui::Button(label.c_str()))runAsync([this]{c.run({"release-download"});return json{{"kind","download"}};},"Updating Crane");
            }
            if(!updateStatus.empty()){ui::SameLine();ui::TextDisabled("%s",updateStatus.c_str());}
            note("Every downloaded file is checked against Crane's signing keys before it is used.");
        }
        if(ui::CollapsingHeader("Advanced: other signed repository and recovery"))advancedSection();
    }
    void advancedSection(){
        std::string kind=self?"launcher":"core";
        if(!beginSection("Maintenance"))return;
        ui::TableNextColumn();
        ui::TextUnformatted("Other repository");ui::Spacing();
        bool edit=field("Repository folder or HTTPS",updateRepo,sizeof updateRepo);
        edit|=field("Trusted root file",updateAnchor,sizeof updateAnchor);
        edit|=ui::Checkbox("Update the launcher instead of Crane",&self);
        if(edit)candidate=nullptr;
        command("Check for update",{"check-update",updateRepo,updateAnchor,kind});
        if(candidate.is_object()){
            ui::TextDisabled("%s",candidate.value("file","").c_str());
            ui::TextDisabled("%s bytes   /   sha256 %.16s...",std::to_string(candidate.value("bytes",uint64_t(0))).c_str(),candidate.value("sha256","").c_str());
            if(!candidate.contains("status"))command("Approve trial and install",{"update",updateRepo,updateAnchor,kind,candidate.at("approval")});
        }
        note("A trial run checks every update. Only use an independently verified Crane root.");
        ui::TableNextColumn();
        ui::TextUnformatted("Offline recovery");ui::Spacing();
        field("Repository identity",installRoot,sizeof installRoot);
        command("Show versions",{"status",installRoot});ui::SameLine();
        command("Start active version",{"start",installRoot,kind});
        if(ui::Button("Roll back..."))ui::OpenPopup("Return to previous version?");
        if(ui::BeginPopupModal("Return to previous version?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::Text("Switch %s back to the previous verified slot?",kind=="core"?"Crane":"the launcher");
            float em=ui::GetFontSize();
            if(ui::Button("Roll back",{9*em,0})){
                Args a{"rollback",installRoot,kind,"--confirm"};
                runAsync([this,a]{return c.run(a);},"Rolling back");ui::CloseCurrentPopup();
            }
            ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        endSection();
    }    void uninstallSection(){
        ui::SeparatorText("Remove Crane");
        if(ui::Button("Uninstall Crane..."))askUninstall=true;
        ui::SameLine();ui::TextDisabled("Removes Crane, this launcher and the modules. You choose what happens to your files.");
    }
    void uninstallPopup(){
        const char* title="Uninstall Crane?";
        if(askUninstall){ui::OpenPopup(title);askUninstall=false;removal=Removal{};}
        if(!ui::BeginPopupModal(title,nullptr,ImGuiWindowFlags_AlwaysAutoResize))return;
        float em=ui::GetFontSize();
        ui::PushTextWrapPos(ui::GetCursorPosX()+em*30);
        ui::TextUnformatted("This removes:");
        ui::BulletText("Crane, Crane Launcher and the installed modules");
        ui::TextDisabled("    in %s",utf8(selfPath().parent_path()).c_str());
        ui::BulletText("Starting Crane at sign-in, if it was turned on");
        ui::Spacing();
        ui::Checkbox("Also delete my Crane settings and history",&removal.data);
        ui::TextDisabled("Display name, transfer history, resume records, networks and applications installed with Packages.");
        ui::Checkbox("Also delete received files",&removal.received);
        ui::TextDisabled("%s",utf8(craneHome()/"Cache"/"Received").c_str());
        if(mode.fromCrane){ui::Spacing();ui::TextWrapped("Crane will close first. Unfinished transfers stop.");}
        ui::PopTextWrapPos();
        ui::Spacing();
        if(ui::Button("Uninstall",{9*em,0})){
            auto why=scheduleUninstall(c.home,craneHome(),mode.customProfile,removal,mode.fromCrane);
            if(why.empty()){exitCode=mode.fromCrane?chrome::UninstallCrane:0;frame.closeRequested=true;}
            else status=why;
            ui::CloseCurrentPopup();
        }
        ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
        ui::EndPopup();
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
        ui::BeginDisabled(pending.valid());
        if(firstInstall()){featuresSection();ui::Spacing();}   // installing: choose first, then install
        launchButton();
        ui::Spacing();
        if(!status.empty())ui::TextWrapped("%s",status.c_str());
        ui::EndDisabled();
        progress_ui::panel(progress,utf8(logFile()));   // never greyed out: it is what you watch while you wait
        ui::BeginDisabled(pending.valid());
        ui::Spacing();
        if(!firstInstall()){featuresSection();ui::Spacing();}
        maintenanceSection();
        ui::Spacing();
        uninstallSection();
        ui::EndDisabled();
        uninstallPopup();
        if(about){ui::OpenPopup("About Crane Launcher");about=false;}
        if(ui::BeginPopupModal("About Crane Launcher",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ui::Text("Crane Launcher %s   /   C++20 + Dear ImGui\n\nInstalls the modules Crane attaches to and keeps Crane up to date.\nModules are verified by SHA-256 before Crane loads them.",CRANE_VERSION);
            ui::TextDisabled("Profile   %s",utf8(c.home).c_str());
            if(ui::Button("Close"))ui::CloseCurrentPopup();
            ui::EndPopup();
        }
        ui::End();
    }
};
int gui(Console& c,bool smoke,Mode mode){
    check(SDL_Init(SDL_INIT_VIDEO),SDL_GetError());
    // The same window setup as the desktop (app.cpp run()).
    float scale=SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if(scale<=0)scale=1;
    auto window=SDL_CreateWindow("Crane Launcher",int(780*scale),int(660*scale),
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
        Panel p(c,frame,std::move(mode));
        for(;;){
            SDL_Event e;
            while(SDL_PollEvent(&e)){
                ImGui_ImplSDL3_ProcessEvent(&e);
                if(e.type==SDL_EVENT_QUIT||e.type==SDL_EVENT_WINDOW_CLOSE_REQUESTED)frame.closeRequested=true;
            }
            if(frame.closeRequested&&!p.pending.valid()){SDL_HideWindow(window);break;}   // never abandon an apply halfway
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
        result=p.exitCode;
    }
    ImGui_ImplSDLRenderer3_Shutdown();ImGui_ImplSDL3_Shutdown();ui::DestroyContext();
    SDL_DestroyRenderer(renderer);SDL_DestroyWindow(window);SDL_Quit();return result;
}