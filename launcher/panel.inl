struct Panel {
    Console& c;
    features::Profile profile;
    std::set<std::string> selected;
    Args sent;
    std::future<json> pending;
    Uint64 nextRefresh=0;
    std::string status;
    json plan,review,apps,preview,network,networkList;
    json candidate;
    char installRoot[80]{},updateRepo[1024]{},updateAnchor[1024]{};
    bool self=false;
    char publisher[128]{};
    char codeFile[1024]{},requestFile[1024]{},uses[8]="1",inviteId[96]{};
    char repo[1024]{},anchor[1024]{},pkg[128]{},branch[100]="stable",project[1024]{},dist[1024]{},keys[1024]{},revision[32]="0";
    char net[128]{},name[128]{},archive[1024]{},rule[100]="public",backup[1024]{},post[8192]{},launchProfile[96]{};
    explicit Panel(Console& client):c(client),profile(c.store.load()),selected(profile.requested){}
    bool enabled(std::string id){return profile.installed.count(id)&&!profile.disabled.count(id);}
    void send(Args args){
        if(pending.valid())return;
        sent=args;status="Working...";
        pending=std::async(std::launch::async,[this,args]{return c.run(args);});
    }
    void poll(){
        if(!pending.valid()&&enabled("packages")&&SDL_GetTicks()>=nextRefresh){
            nextRefresh=SDL_GetTicks()+(355+randombytes_uniform(11))*60*1000;
            if(fs::exists(c.home/"sources"))send({"refresh-subscriptions"});
        }
        if(!pending.valid()||pending.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        try{
            auto result=pending.get();
            auto cmd=sent.front();status="Ready";
            if(cmd=="plan")plan=result;
            else if(cmd=="check-update"||cmd=="update"){
                candidate=result;
                SDL_strlcpy(installRoot,result.at("root").get_ref<const std::string&>().c_str(),sizeof installRoot);
                if(cmd=="update")status="Trial passed. Start the new version below.";
            }
            else if(cmd=="apply"){profile=c.store.load();selected=profile.requested;plan=nullptr;status="Feature selection saved.";}
            else if(cmd=="list")apps=result;
            else if(cmd=="review")review=result;
            else if(cmd=="preview")preview=result;
            else if(cmd=="network-list")networkList=result;
            else if(cmd.starts_with("network-")){
                network=result;SDL_strlcpy(net,result.at("network").get_ref<const std::string&>().c_str(),sizeof(net));
                status=result.value("decision","Network saved.")+" "+result.value("reason","");
                if(result.contains("invitation"))SDL_strlcpy(inviteId,result.at("invitation").get_ref<const std::string&>().c_str(),sizeof inviteId);
            }else{
                status=cmd=="build"?"Build verified.":result.dump();
                if(cmd=="install"||cmd=="uninstall"||cmd=="activate"){apps=nullptr;review=nullptr;}
            }
        }catch(const std::exception& e){status=e.what();}
    }
    void button(const char* label,Args args){if(ui::Button(label))send(args);}
    static void line(const std::string& text){ui::TextWrapped("%s",text.c_str());}
    static bool page(const json& doc){
        if(!doc.is_object()||!doc.contains("summary")||!doc.at("summary").is_string()||
           (doc.contains("components")&&!doc.at("components").is_array())){
            line("Page unavailable. See the release details above.");return false;
        }
        auto field=[](const json& obj,const char* key){return obj.contains(key)&&obj[key].is_string()?obj[key].get<std::string>():std::string();};
        line(field(doc,"title"));line(field(doc,"summary"));
        if(doc.contains("components")&&doc["components"].is_array())for(auto& block:doc["components"]){
            if(!block.is_object()||!block.contains("value"))continue;
            line(field(block,"title"));
            if(block["value"].is_string())line(field(block,"value"));
            else if(block["value"].is_array())for(auto& v:block["value"])if(v.is_string())line(v.get<std::string>());
        }
        return true;
    }
    void maintenanceTab(){
        ui::SeparatorText("Development channel");
        line("An approved update runs a trial executable. Only use an independently verified Crane root.");
        bool edit=ui::InputText("Repository folder or HTTPS",updateRepo,sizeof updateRepo);
        edit|=ui::InputText("Trusted root file",updateAnchor,sizeof updateAnchor);
        edit|=ui::Checkbox("Update launcher instead of desktop",&self);
        if(edit)candidate=nullptr;
        std::string kind=self?"launcher":"core";
        button("Check for update",{"check-update",updateRepo,updateAnchor,kind});
        if(candidate.is_object()){
            line(candidate.at("file"));line(candidate.at("root"));line(candidate.at("sha256"));
            line(std::to_string(candidate.at("bytes").get<uint64_t>())+" bytes");
            if(!candidate.contains("status"))button("Approve trial and install",{"update",updateRepo,updateAnchor,kind,candidate.at("approval")});
        }
        ui::SeparatorText("Offline recovery");
        ui::InputText("Repository identity",installRoot,sizeof installRoot);
        button("Show versions",{"status",installRoot});ui::SameLine();
        button("Start active version",{"start",installRoot,kind});
        if(ui::Button("Roll back..."))ui::OpenPopup("Return to previous version?");
        if(ui::BeginPopupModal("Return to previous version?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            line("Switch "+kind+" back to the previous verified slot?");
            if(ui::Button("Roll back")){send({"rollback",installRoot,kind,"--confirm"});ui::CloseCurrentPopup();}
            ui::SameLine();if(ui::Button("Cancel"))ui::CloseCurrentPopup();ui::EndPopup();
        }
    }
    void featuresTab(){
        ui::SeparatorText("Optional tools");
        line("Choose tools bundled with this launcher. Removing a tool preserves its files and settings.");
        for(auto& [id,desc]:components().components){
            bool on=selected.count(id);
            if(ui::Checkbox(id.c_str(),&on)){if(on)selected.insert(id);else selected.erase(id);plan=nullptr;}
            ui::SameLine();ui::TextDisabled("%s",desc.permissions.front().c_str());
            if(enabled(id)&&!on)ui::TextDisabled("Currently active or required by another tool");
        }
        Args args{"plan"};args.insert(args.end(),selected.begin(),selected.end());
        button("Review changes",args);
        if(plan.is_object()){
            for(auto key:{"steps","required","permissions","blockers"})if(!plan[key].empty()){
                ui::SeparatorText(key);for(auto& v:plan[key])line(v.get<std::string>());
            }
            if(plan["blockers"].empty()){
                args[0]="apply";args.insert(args.begin()+1,plan["approval"].get<std::string>());
                button("Apply changes",args);
            }
        }
    }
    void libraryTab(){
        ui::SeparatorText("Installed applications");
        button("Refresh library",{"list"});
        ui::InputText("Launch profile (optional)",launchProfile,sizeof launchProfile);
        if(apps.is_array())for(auto& app:apps){
            Args a={"launch",app["root"],app["publisher"],app["package"],app["branch"]};
            ui::PushID(&app);
            auto title=a[3]+"   "+app["version"].get<std::string>()+"   /   "+a[4];
            if(ui::TreeNode("details","%s",title.c_str())){
                line("Publisher "+a[2]);line("Repository "+a[1]);page(app["page"]);ui::TreePop();
            }
            auto start=a;if(*launchProfile)start.push_back(launchProfile);
            button("Launch",start);ui::SameLine();a[0]="verify";button("Verify",a);
            if(app.value("pending",false)){ui::SameLine();a[0]="activate";button("Recheck and apply pending",a);}
            ui::SameLine();if(ui::Button("Uninstall..."))ui::OpenPopup("Remove application");
            if(ui::BeginPopupModal("Remove application",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                line("Remove "+a[3]+" and keep user data?");
                if(ui::Button("Remove")){a[0]="uninstall";a.push_back("--confirm");send(a);ui::CloseCurrentPopup();}
                ui::SameLine();if(ui::Button("Cancel"))ui::CloseCurrentPopup();ui::EndPopup();
            }
            ui::PopID();
        }
        ui::SeparatorText("Signed repository");
        line("Development builds only. Select a trusted root from the publisher independently.");
        bool edit=ui::InputText("Repository folder or HTTPS",repo,sizeof repo);
        edit|=ui::InputText("Pinned root file",anchor,sizeof anchor);
        edit|=ui::InputText("Package ID",pkg,sizeof pkg);
        edit|=ui::InputText("Branch",branch,sizeof branch);
        if(edit)review=nullptr;
        Args a={"review",repo,anchor,pkg,branch};
        button("Review release",a);ui::SameLine();button("Check subscriptions",{"updates",repo,anchor});
        if(review.is_object()){
            ui::SeparatorText("Release details");
            line(review["package"].get<std::string>()+"   "+review["version"].get<std::string>()+"   /   "+review["publisher"].get<std::string>());
            line(review["root"]);line(review["artifact"]);
            for(auto& p:review["permissions"])line(p);
            a.push_back(review["approval"]);a[0]="install";button("Approve and install",a);
            ui::SameLine();a[0]="subscribe";button("Subscribe",a);
            a.push_back("auto");button("Auto-download on refresh",a);
            ui::SameLine();a.back()="pin";button("Pin this version",a);
            ui::SameLine();button("Unsubscribe",{"unsubscribe",review["root"],review["publisher"],review["package"],review["branch"]});
            line("Automatic downloads run at launcher startup and about every six hours. Installing still requires approval.");
            ui::SeparatorText("Publisher page");page(review["page"]);
        }
    }

    void studioTab(){
        ui::SeparatorText("Publisher project");
        ui::InputText("Manifest (.toml)",project,sizeof project);
        ui::InputText("Artifact folder",dist,sizeof dist);
        button("Validate",{"validate",project});ui::SameLine();
        button("Preview",{"preview",project});ui::SameLine();
        button("Build",{"build",project,dist});ui::SameLine();
        button("Test installation",{"test",project,dist});
        ui::SeparatorText("Local publication");
        ui::InputText("Repository folder",repo,sizeof repo);
        ui::InputText("Separate key directory",keys,sizeof keys);
        ui::InputText("Expected revision",revision,sizeof revision);
        button("Create repository and keys",{"init",repo,keys});
        button("Sign and publish locally",{"publish",project,dist,repo,keys,revision});
        if(preview.is_object()){ui::SeparatorText("Page preview");page(preview);}
    }
    void networksTab(){
        ui::SeparatorText("Local replicas");
        button("List networks",{"network-list"});
        if(networkList.is_array())for(auto& n:networkList)button(n.get_ref<const std::string&>().c_str(),{"network-show",n});
        if(ui::InputText("Network fingerprint",net,sizeof net))network=nullptr;
        button("Open network",{"network-show",net});
        ui::InputText("Public rule",rule,sizeof rule);
        ui::InputText("Exchange file",archive,sizeof archive);
        line("Exchange signed public network history by file. Confirm the fingerprint with the owner before joining.");
        button("Join",{"network-join",net,archive,rule});ui::SameLine();
        button("Import changes",{"network-sync",net,archive});ui::SameLine();
        button("Export copy",{"network-export",net,archive});
          ui::SeparatorText("Connected Crane tunnel");
          line("Exchange signed history with your connected peer. The recipient reviews the transfer in Crane.");
          button("Send history",{"network-send",net});ui::SameLine();
          button("Merge received history",{"network-receive",net});
          if(ui::CollapsingHeader("Private invitations")){
              line("Keep the code file private. Send only the request to the owner. After approval, load the signed exchange file.");
              ui::InputText("Private code file",codeFile,sizeof codeFile);
              ui::InputText("Request file",requestFile,sizeof requestFile);
              button("Create request",{"network-request",net,codeFile,requestFile});ui::SameLine();
              button("Accept grant",{"network-accept",net,archive});
              if(enabled("admin")){
                  ui::InputText("Use limit",uses,sizeof uses);
                  button("Issue seven-day code",{"network-code",net,uses,codeFile});ui::SameLine();
                  button("Review request",{"network-review",net,requestFile});
                  ui::InputText("Invitation ID",inviteId,sizeof inviteId);
                  button("Revoke invitation",{"network-cancel-code",net,inviteId});
                  if(network.contains("pending"))for(auto& item:network["pending"]){
                      ui::PushID(&item);line("Device "+item["device"].get<std::string>());
                      line("Invitation "+item["invite"].get<std::string>());
                      button("Approve",{"network-approve",net,item["id"]});ui::SameLine();
                      button("Deny",{"network-deny",net,item["id"]});ui::PopID();
                  }
              }
          }
        if(network.is_object()){
              if(network.value("issuer_locked",false))line("Issuing is locked. Sync the latest history before rotating the admin key.");
              if(network.value("suspended",false))line("Conflicting signed histories detected. Protected access is suspended.");
              if(network.contains("current")&&!network.value("current",true))line("Checkpoint expired. Ask the owner for current history.");
            for(auto key:{"members","public_rules","catalog","announcements"})if(network.contains(key)){
                ui::SeparatorText(key);
                for(auto& x:network[key])line(x.is_string()?x.get<std::string>():x.contains("markdown")?x["markdown"].get<std::string>():x.dump());
            }
        }
        if(enabled("admin")&&ui::CollapsingHeader("Administration")){
            ui::InputText("Network name",name,sizeof name);
            ui::InputText("Offline recovery key path",backup,sizeof backup);
            button("Create network",{"network-create",name,backup});
              ui::SameLine();if(ui::Button("Rotate admin key..."))ui::OpenPopup("Replace admin key?");
              if(ui::BeginPopupModal("Replace admin key?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                  line("Use the offline recovery key to trust this history and invalidate outstanding private invitations.");
                  line(net);
                  if(ui::Button("Replace key")){send({"network-rotate",net,backup,"--confirm"});ui::CloseCurrentPopup();}
                  ui::SameLine();if(ui::Button("Cancel"))ui::CloseCurrentPopup();ui::EndPopup();
              }
            button("Open public rule",{"network-invite",net,rule});ui::SameLine();
            button("Revoke rule",{"network-revoke",net,rule});ui::SameLine();
            button("Refresh checkpoint",{"network-refresh",net});
            ui::InputTextMultiline("Announcement",post,sizeof post);
            button("Sign announcement",{"network-post",net,"announcements",post});
              ui::SeparatorText("Network catalog");
              ui::InputText("Publisher",publisher,sizeof publisher);
              ui::InputText("Package",pkg,sizeof pkg);ui::InputText("Branch",branch,sizeof branch);
              button("Bind package",{"network-bind",net,publisher,pkg,branch});
        }
    }
    void draw(){
        poll();
        ui::SetNextWindowPos({0,0});ui::SetNextWindowSize(ui::GetIO().DisplaySize);
        ui::Begin("Crane Launcher",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoSavedSettings);
        ui::TextColored({0.35f,.86f,.77f,1},"CRANE   /   LAUNCHER");
        ui::SameLine();ui::TextDisabled("Local development profile");
        ui::BeginChild("body",{0,-86});
        ui::BeginDisabled(pending.valid());
        if(ui::BeginTabBar("Workspace")){
            if(ui::BeginTabItem("Features")){featuresTab();ui::EndTabItem();}
            if(ui::BeginTabItem("Updates")){maintenanceTab();ui::EndTabItem();}
            if(enabled("packages")&&ui::BeginTabItem("Packages")){libraryTab();ui::EndTabItem();}
            if(enabled("networks")&&ui::BeginTabItem("Networks")){networksTab();ui::EndTabItem();}
            if(enabled("studio")&&ui::BeginTabItem("Studio")){studioTab();ui::EndTabItem();}
            ui::EndTabBar();
        }
        ui::EndDisabled();ui::EndChild();ui::Separator();
        ui::BeginChild("result");line(status);ui::EndChild();ui::End();
    }
};
int gui(Console& c,bool smoke){
    check(SDL_Init(SDL_INIT_VIDEO),SDL_GetError());
    auto w=SDL_CreateWindow("Crane Launcher",910,680,SDL_WINDOW_RESIZABLE|(smoke?SDL_WINDOW_HIDDEN:0));
    check(w,SDL_GetError());
    auto r=SDL_CreateRenderer(w,nullptr);check(r,SDL_GetError());
    ui::CreateContext();ui::GetIO().IniFilename=nullptr;
    ui::GetIO().ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard;
    auto& style=ui::GetStyle();style.FramePadding={10,7};style.ItemSpacing={9,10};style.WindowPadding={20,18};
    style.FrameRounding=4;style.Colors[ImGuiCol_Button]={.09f,.34f,.33f,1};
    check(ImGui_ImplSDL3_InitForSDLRenderer(w,r)&&ImGui_ImplSDLRenderer3_Init(r),"Renderer initialization failed");
    Panel p(c);
    bool quit=false;
    do{
        SDL_Event e;
        while(SDL_PollEvent(&e)){
            ImGui_ImplSDL3_ProcessEvent(&e);
            if(e.type==SDL_EVENT_QUIT||e.type==SDL_EVENT_WINDOW_CLOSE_REQUESTED)quit=true;
        }
        ImGui_ImplSDLRenderer3_NewFrame();ImGui_ImplSDL3_NewFrame();ui::NewFrame();p.draw();
        if(smoke){
            ui::Begin("Page rendering");
            check(!Panel::page(nullptr)&&!Panel::page({{"summary","x"},{"components",7}}),"Malformed page accepted");
            check(Panel::page({{"summary","Example"},{"components",json::array({nullptr,42})}}),"Page failed");
            ui::End();
        }
        ui::Render();
        SDL_RenderClear(r);ImGui_ImplSDLRenderer3_RenderDrawData(ui::GetDrawData(),r);SDL_RenderPresent(r);
        SDL_WaitEventTimeout(nullptr,25);
    }while(!quit&&!smoke);
    ImGui_ImplSDLRenderer3_Shutdown();ImGui_ImplSDL3_Shutdown();ui::DestroyContext();
    SDL_DestroyRenderer(r);SDL_DestroyWindow(w);SDL_Quit();return 0;
}
