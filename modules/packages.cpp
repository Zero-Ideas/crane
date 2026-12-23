// The Packages module: per-user applications from signed repositories. Its commands are the launcher's package
// commands (the launcher dispatches them here once Packages is active) and its window is the library the desktop
// opens from the Packages menu.
#include "module_impl.hpp"
#include "progress_ui.hpp"
#include "shared.hpp"
#include "library.hpp"
#include "studio.hpp"
#include <ctime>

namespace console {
using namespace crane;
using crane::module::line;
namespace ui=ImGui;

struct Packages final:module::Feature {
    fs::path home=module::featureHome;
    // Installs and update downloads are jobs: their bytes and steps go to the window's progress (or, from the
    // command line, a local one) and to <feature home>/logs/packages.log.
    json run(const Args& a)override{
        check(!a.empty(),"Choose a command");
        Lease lease(home,"packages");
        auto cmd=a[0];
        if(cmd!="install"&&cmd!="activate"&&cmd!="updates"&&cmd!="refresh-subscriptions")return execute(a);
        auto what=cmd=="install"&&a.size()>3?"Installing "+a[3]:cmd=="activate"&&a.size()>3?"Applying the update to "+a[3]:
                  std::string("Checking subscriptions");
        release::Progress local;
        auto* p=release::current?release::current:&local;
        p->begin(what,home/"logs"/"packages.log");
        release::Reporting reporting(p);
        try{auto r=execute(a);p->end("Finished");return r;}
        catch(const std::exception& e){p->end(std::string("Failed: ")+e.what());throw;}
    }
    json execute(const Args& a){
        Params p{a};
        auto cmd=a[0];
        if(cmd=="refresh-subscriptions"){
            json reports=json::array();
            auto sources=home/"sources";
            if(fs::exists(sources))for(auto& d:fs::directory_iterator(sources)){
                if(d.is_symlink()||!d.is_directory())continue;
                try{
                    auto source=json::parse(read(d.path()/"source.json"));
                    auto anchor=d.path()/"root.json";
                    check(tuf::identityOf({read(anchor)})==d.path().filename().string(),"Pinned root changed");
                    packages::Library library(home/"subscriptions"/(d.path().filename().string()+".json"));
                    bool automatic=false;
                    for(auto& s:library.list())automatic|=s.policy=="auto";
                    if(automatic)for(auto& row:execute({"updates",source.at("location"),utf8(anchor)}))reports.push_back(row);
                }catch(const std::exception& e){reports.push_back({{"error",e.what()}});}
            }
            return reports;
        }
        if(cmd=="unsubscribe"){
            packages::Library library(home/"subscriptions"/(p.id(1)+".json"));
            library.unsubscribe(p.id(2),p.id(3),p.id(4));
            return {{"unsubscribed",p.id(3)}};
        }
        if(cmd=="list"){
            json entries=json::array();
            if(fs::exists(home/"apps"))for(auto& root:fs::directory_iterator(home/"apps")){
                if(!root.is_directory()||root.is_symlink())continue;
                packages::PackageStore apps(root.path());
                for(auto& k:apps.installed())if(auto r=apps.receipt(k)){
                    json page=nullptr;
                    try{
                        auto saved=json::parse(read(apps.slotPath(k)/"page.json",1<<20));
                        if(saved.at("version")==r->version&&saved.at("digest")==r->digest)page=saved.at("page");
                    }catch(const std::exception&){} // local applications still work without the optional page
                    json source=nullptr;
                    try{source=json::parse(read(apps.slotPath(k)/"source.json",1<<20));}catch(const std::exception&){}
                    entries.push_back({{"source",source},{"root",root.path().filename().string()},{"publisher",k.publisher},{"package",k.package},{"branch",k.slot},{"version",r->version},{"launch",r->launch},{"page",page},{"pending",bool(apps.pending(k))}});
                }
            }
            return entries;
        }
        if(cmd=="launch"||cmd=="verify"||cmd=="uninstall"||cmd=="activate"){
            packages::PackageStore apps(home/"apps"/p.id(1));
            packages::PackageId k{p.id(2),p.id(3),p.id(4)};
            if(cmd=="verify"){apps.verify(k);return {{"verified",true}};}
            if(cmd=="uninstall"){check(p.arg(5)=="--confirm","Confirm removal");apps.uninstall(k);return {{"removed",k.package}};}
            if(cmd=="activate"){
                check(bool(apps.pending(k)),"No pending update");
                auto pending=json::parse(read(apps.slotPath(k)/"approved-update.json"));
                auto anchor=apps.slotPath(k)/"pinned-root.json";
                check(tuf::identityOf({read(anchor)})==p.id(1),"Unexpected repository identity");
                return execute({"install",pending.at("location"),utf8(anchor),k.package,k.slot,pending.at("approval")});
            }
            packages::Launcher start(apps);
            auto proc=start.start({k,a.size()>5?a[5]:"",packages::Origin::Local});
            proc.lease.detach();
            return {{"pid",proc.pid}};
        }
        check(cmd=="updates"||cmd=="review"||cmd=="subscribe"||cmd=="install","Unknown package command");
        Opened src(p.arg(1),p.file(2),home/"trust");
        auto& root=src.root;
        packages::PackageStore apps(home/"apps"/root);
        packages::Library library(home/"subscriptions"/(root+".json"));
        if(cmd=="updates"){
            json updates=json::array();
            for(auto& u:library.updates(*src.repo,src.session,src.targets,apps)){
                bool automatic=u.subscription.policy=="auto";
                if(automatic)packages::downloadUpdate(u,*src.repo,src.session,src.reader,src.targets,home/"staging"/root);
                updates.push_back({{"package",u.subscription.package},{"branch",u.subscription.branch},{"version",u.available},{"downloaded",automatic}});
            }
            return updates;
        }
        auto package=p.id(3),branch=p.id(4);
        auto ptr=packages::readPointer(*src.repo,src.session,src.targets,package,branch);
        check(token(ptr.version),"Branch has no available version");
        auto r=packages::reviewRelease(*src.repo,src.session,src.reader,src.targets,package,ptr.version);
        check(token(r.publisher),"Invalid publisher");
        auto path=studio::releasePath(package,ptr.version,"lock.json");
        auto hit=src.repo->lookup(src.session,path);
        check(hit.found&&hit.descriptor.length<=262144,"Missing release lock");
        auto data=src.targets.readRange(path,0,hit.descriptor.length);
        tuf::Repository::verifyBytes(hit.descriptor,data);
        auto lock=json::parse(data);
        check(studio::lockIsIntact(lock)&&lock.at("digest")==ptr.release,"Branch and lock disagree");
        auto digest=tuf::sha256Hex(json::array({root,package,branch,ptr.revision,r.digest}).dump());
        if(cmd=="review")return {{"package",package},{"publisher",r.publisher},{"root",root},{"branch",branch},
            {"version",ptr.version},{"artifact",r.artifact},{"permissions",r.permissions},{"approval",digest},
            {"page",lock.value("page",json::object())}};
        check(p.arg(5)==digest,"Review changed. Review this branch again.");
        auto origin=src.remote?src.location:utf8(src.directory);
        if(cmd=="subscribe"){
            auto policy=a.size()>6?p.id(6):"notify";
            if(policy=="auto"){
                auto dest=home/"sources"/root;
                save(dest/"root.json",json::parse(src.anchor.rootBytes));
                save(dest/"source.json",{{"location",origin}});
            }
            library.subscribe({r.publisher,package,branch,policy,policy=="pin"?ptr.version:"",ptr.revision});
            return {{"subscribed",package}};
        }
        auto result=packages::installRelease(apps,*src.repo,src.session,src.reader,src.targets,package,branch,ptr.version,home/"staging"/root,false,r.digest);
        packages::PackageId installed{r.publisher,package,branch};
        auto slot=apps.slotPath(installed);
        // Where it came from, so it can be shared (a network's package list) and fetched again by others.
        try{save(slot/"source.json",{{"location",origin},{"root",json::parse(src.anchor.rootBytes)}});}catch(const std::exception&){}
        if(result==packages::Activation::Active){
            packages::Launcher(apps).acknowledge(installed,ptr.version,r.permissions);
            if(auto receipt=apps.receipt(installed);receipt&&receipt->version==ptr.version){
                save(slot/"page.json",{{"version",ptr.version},{"digest",receipt->digest},{"page",lock.value("page",json::object())}});
            }
        }else{
            save(slot/"pinned-root.json",json::parse(src.anchor.rootBytes));
            save(slot/"approved-update.json",{{"location",origin},{"approval",digest}});
        }
        return {{"status",result==packages::Activation::Active?"Installed":"Waiting for application exit"},{"version",ptr.version}};
    }

    // The library window.
    release::Progress progress;   // declared before the runner, which may still be reporting to it as it closes
    module::Runner runner;
    Packages(){runner.progress=&progress;}
    bool open=false,listed=false;
    json apps,review;
    uint64_t nextRefresh=0;
    char launchProfile[96]{},repo[1024]{},anchor[1024]{},pkg[128]{},branch[100]="stable";
    void button(const char* label,Args args){if(ui::Button(label))runner.send(std::move(args));}
    void menu()override{
        ui::MenuItem("Library",nullptr,&open);
        if(ui::MenuItem("Refresh library",nullptr,false,!runner.busy())){open=true;runner.send({"list"});}
        if(ui::MenuItem("Check subscriptions now",nullptr,false,!runner.busy()&&fs::exists(home/"sources")))runner.send({"refresh-subscriptions"});
    }
    void draw()override{
        // Automatic subscriptions download at startup and about every six hours. Installing still needs approval.
        auto now=uint64_t(std::time(nullptr));
        if(!runner.busy()&&now>=nextRefresh&&fs::exists(home/"sources")){
            nextRefresh=now+(355+randombytes_uniform(11))*60;
            runner.send({"refresh-subscriptions"});
        }
        if((open||visible)&&!listed&&!runner.busy()){listed=true;runner.send({"list"});}
        json result;
        if(runner.poll(result)){
            auto& cmd=runner.sent.front();
            if(cmd=="list")apps=result;
            else if(cmd=="review")review=result;
            else{
                runner.status=cmd=="install"?result.value("status","Installed"):cmd=="refresh-subscriptions"?"Subscriptions checked.":"Done.";
                if(cmd=="install"||cmd=="uninstall"||cmd=="activate"){listed=false;review=nullptr;}
                if(cmd=="refresh-subscriptions")listed=false;
            }
        }
        visible=false;
        if(!open)return;   // a host without tabs: the floating window
        float em=ui::GetFontSize();
        ui::SetNextWindowSize({46*em,34*em},ImGuiCond_FirstUseEver);
        if(ui::Begin("Packages",&open,ImGuiWindowFlags_NoSavedSettings))body();
        ui::End();
    }
    bool visible=false;   // its tab was drawn this frame
    void page()override{visible=true;body();}
    void body(){
        float em=ui::GetFontSize();
        ui::BeginDisabled(runner.busy());
        ui::SeparatorText("Installed applications");
        button("Refresh",{"list"});
        ui::SameLine();ui::SetNextItemWidth(std::min(14*em,ui::GetContentRegionAvail().x));
        ui::InputTextWithHint("##profile","Launch profile (optional)",launchProfile,sizeof launchProfile);
        if(ui::BeginTable("Applications",4,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable)){
            ui::TableSetupColumn("Application",ImGuiTableColumnFlags_WidthStretch);
            ui::TableSetupColumn("Version",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Branch",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Actions",ImGuiTableColumnFlags_WidthFixed,15*em);
            ui::TableHeadersRow();
            if(!apps.is_array()||apps.empty()){ui::TableNextColumn();ui::TextDisabled("%s",apps.is_array()?"No applications installed yet":"Loading...");}
            if(apps.is_array())for(auto& app:apps){
                Args a={"launch",app["root"],app["publisher"],app["package"],app["branch"]};
                ui::PushID(&app);ui::TableNextRow();ui::TableNextColumn();
                if(ui::TreeNodeEx("app",ImGuiTreeNodeFlags_SpanAvailWidth,"%s",a[3].c_str())){
                    ui::TextDisabled("Publisher   %s",a[2].c_str());ui::TextDisabled("Repository   %.16s...",a[1].c_str());
                    module::page(app["page"]);ui::TreePop();
                }
                ui::TableNextColumn();ui::TextUnformatted(app["version"].get_ref<const std::string&>().c_str());
                ui::TableNextColumn();ui::TextUnformatted(a[4].c_str());
                ui::TableNextColumn();
                auto start=a;if(*launchProfile)start.push_back(launchProfile);
                if(ui::SmallButton("Launch"))runner.send(start);
                ui::SameLine();a[0]="verify";if(ui::SmallButton("Verify"))runner.send(a);
                if(app.value("pending",false)){ui::SameLine();a[0]="activate";if(ui::SmallButton("Apply update"))runner.send(a);}
                ui::SameLine();if(ui::SmallButton("Remove..."))ui::OpenPopup("Remove application?");
                if(ui::BeginPopupModal("Remove application?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                    ui::Text("Remove %s and keep its user data?",a[3].c_str());
                    if(ui::Button("Remove",{9*em,0})){a[0]="uninstall";a.push_back("--confirm");runner.send(a);ui::CloseCurrentPopup();}
                    ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
                    ui::EndPopup();
                }
                ui::PopID();
            }
            ui::EndTable();
        }
        ui::SeparatorText("Signed repository");
        module::note("Development builds only. Get the trusted root from the publisher independently.");
        if(module::beginSection("Repository")){
            ui::TableNextColumn();
            bool edit=module::field("Repository folder or HTTPS",repo,sizeof repo);
            edit|=module::field("Pinned root file",anchor,sizeof anchor);
            edit|=module::field("Package ID",pkg,sizeof pkg,"studio.atlas");
            edit|=module::field("Branch",branch,sizeof branch);
            if(edit)review=nullptr;
            button("Review release",{"review",repo,anchor,pkg,branch});
            ui::SameLine();button("Check subscriptions",{"updates",repo,anchor});
            ui::TableNextColumn();
            if(!review.is_object())module::note("Review a release to see its publisher, permissions and page.");
            else{
                Args a={"install",repo,anchor,pkg,branch,review["approval"]};
                ui::Text("%s   %s",review["package"].get_ref<const std::string&>().c_str(),review["version"].get_ref<const std::string&>().c_str());
                ui::TextDisabled("Publisher   %s",review["publisher"].get_ref<const std::string&>().c_str());
                auto& artifact=review["artifact"];
                ui::TextDisabled("Artifact   %s",(artifact.is_string()?artifact.get<std::string>():artifact.dump()).c_str());
                for(auto& perm:review["permissions"])line(perm.is_string()?perm.get<std::string>():perm.dump());
                button("Approve and install",a);
                ui::SameLine();a[0]="subscribe";button("Subscribe",a);
                a.push_back("auto");button("Auto-download",a);
                ui::SameLine();a.back()="pin";button("Pin version",a);
                ui::SameLine();button("Unsubscribe",{"unsubscribe",review["root"],review["publisher"],review["package"],review["branch"]});
                module::note("Installing always asks for approval.");
                ui::SeparatorText("Publisher page");module::page(review["page"]);
            }
            module::endSection();
        }
        ui::EndDisabled();
        if(!runner.status.empty()){ui::Spacing();line(runner.status);}
        progress_ui::panel(progress,utf8(home/"logs"/"packages.log"));
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Packages>();}
CRANE_DEFINE_MODULE("packages","Packages")
