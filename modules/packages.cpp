// The Packages module: per-user applications from signed repositories. Its commands are the launcher's package
// commands (the launcher dispatches them here once Packages is active) and its window is the library the desktop
// opens from the Packages menu.
#include "module_impl.hpp"
#include "pick.hpp"
#include "app_shortcuts.hpp"
#include "progress_ui.hpp"
#include "shared.hpp"
#include "library.hpp"
#include "studio.hpp"
#include <ctime>

namespace console {
using namespace crane;
using crane::module::line;
namespace ui=ImGui;

// Where programs usually go for one user, without administrator rights.
static fs::path programsFolder(){
    auto env=[](const char* k){
#ifdef _WIN32
        wchar_t b[1024];auto n=GetEnvironmentVariableW(std::wstring(k,k+std::strlen(k)).c_str(),b,1024);return n&&n<1024?fs::path(b):fs::path();
#else
        auto* v=std::getenv(k);return v?fs::path(v):fs::path();
#endif
    };
#ifdef _WIN32
    auto base=env("LOCALAPPDATA");return base.empty()?base:base/"Programs";
#elif defined(__APPLE__)
    auto base=env("HOME");return base.empty()?base:base/"Applications";
#else
    auto base=env("HOME");return base.empty()?base:base/".local"/"opt";
#endif
}

// Everything a person should know before installing, taken from the signed release and nowhere else.
static json factsOf(const json& lock,const std::string& file,const std::string& root){
    auto str=[](const json& j,const char* k){return j.is_object()&&j.contains(k)&&j[k].is_string()?j[k].get<std::string>():std::string();};
    auto& in=lock.at("install");
    json about=lock.value("about",json::object()),f={{"key",root},{"license",str(about,"license")},{"notes",str(about,"notes")},{"entry",str(in,"entry")},
        {"launch",json::array()},{"files",json::array()},{"programs",json::array()}};
    for(auto& a:lock.at("artifacts")){
        if(str(a,"file")!=file)continue;
        if(auto e=str(a,"entry");!e.empty())f["entry"]=e;
        f["system"]={{"os",str(a,"os")},{"arch",str(a,"arch")},{"min_os",str(a,"min_os")}};
        uint64_t bytes=0;size_t count=0;
        for(auto& i:a.at("inventory")){
            auto path=str(i,"path");auto size=i.value("size",uint64_t(0));bytes+=size;++count;
            if(f["files"].size()<1000)f["files"].push_back({path,size});
            auto ext=fs::u8path(path).extension().string();for(auto& c:ext)c=(char)std::tolower((unsigned char)c);
            static const std::set<std::string> runs={".exe",".msi",".bat",".cmd",".ps1",".vbs",".scr",".com",".sh",".appimage",".jar"};
            if(runs.contains(ext)&&f["programs"].size()<200)f["programs"].push_back(path);
        }
        f["download_bytes"]=a.value("size",uint64_t(0));f["installed_bytes"]=bytes;f["file_count"]=count;
    }
    if(auto l=lock.value("launch",json::object());l.is_object()&&l.contains("profiles"))for(auto& p:l["profiles"])
        f["launch"].push_back({{"label",str(p,"label")},{"args",p.value("args",json::array())},{"default",str(p,"id")==str(l,"default")}});
    return f;
}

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
    static shortcuts::Target shortcutTarget(const packages::PackageStore& apps,const packages::PackageId& k){
        auto r=apps.receipt(k);check(r&&!r->entry.empty(),"Only installed programs can have shortcuts");
        shortcuts::Target t{apps.versionDir(k,r->version)/fs::u8path(r->entry),apps.versionDir(k,r->version),{},k.package};
        try{auto page=json::parse(read(apps.slotPath(k)/"page.json",1<<20)).at("page");if(auto n=module::pageTitle(page);!n.empty())t.name=n;}catch(const std::exception&){}
        for(auto& c:t.name)if((unsigned char)c<32)c=' ';
        if(auto l=json::parse(r->launch,nullptr,false);l.is_object())for(auto& pr:l.value("profiles",json::array()))
            if(pr.value("id","")==l.value("default",""))for(auto& x:pr.value("args",json::array()))t.args.push_back(x);
        return t;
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
                    entries.push_back({{"source",source},{"folder",utf8(apps.versionDir(k,r->version))},{"kind",r->kind},{"shortcuts",shortcuts::kept(apps.slotPath(k))},{"root",root.path().filename().string()},{"publisher",k.publisher},{"package",k.package},{"branch",k.slot},{"version",r->version},{"launch",r->launch},{"page",page},{"pending",bool(apps.pending(k))}});
                }
            }
            return entries;
        }
        if(cmd=="published"){   // what this person published from Studio, ready to install here without typing any paths
            json out=json::array();
            std::error_code e;
            auto repo=home/"studio"/"repository";
            for(auto& f:fs::directory_iterator(home/"studio"/"projects",e))try{
                auto j=json::parse(read(f.path(),1<<20));
                if(j.value("published","").empty())continue;
                out.push_back({{"package",j.at("id")},{"name",j.at("name")},{"version",j.at("published")},{"branch",j.at("published_branch")},
                               {"location",utf8(repo)},{"root",utf8(repo/"metadata"/"1.root.json")}});
            }catch(const std::exception&){}
            return out;
        }
        if(cmd=="launch"||cmd=="verify"||cmd=="uninstall"||cmd=="activate"||cmd=="shortcuts"){
            packages::PackageStore apps(home/"apps"/p.id(1));
            packages::PackageId k{p.id(2),p.id(3),p.id(4)};
            if(cmd=="verify"){apps.verify(k);return {{"verified",true}};}
            if(cmd=="uninstall"){
                check(p.arg(5)=="--confirm","Confirm removal");
                check(apps.liveLeases(k)==0,"Close the application before removing it");
                try{shortcuts::clear(apps,k);}catch(const std::exception& e){release::reportLog(std::string("A shortcut could not be removed: ")+e.what());}
                apps.uninstall(k);return {{"removed",k.package}};
            }
            if(cmd=="shortcuts"){
                check(shortcuts::supported(),"Shortcuts are not available on this system");
                return {{"shortcuts",shortcuts::apply(apps,k,shortcutTarget(apps,k),shortcuts::parse(p.arg(5)))}};
            }
            if(cmd=="activate"){
                check(bool(apps.pending(k)),"No pending update");
                auto pending=json::parse(read(apps.slotPath(k)/"approved-update.json"));
                auto anchor=apps.slotPath(k)/"pinned-root.json";
                check(tuf::identityOf({read(anchor)})==p.id(1),"Unexpected repository identity");
                return execute({"install",pending.at("location"),utf8(anchor),k.package,k.slot,pending.at("approval"),"",
                                pending.value("shortcuts",shortcuts::text(shortcuts::kept(apps.slotPath(k))))});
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
        check(hit.found&&hit.descriptor.length<=(4<<20),"Missing release lock");
        auto data=src.targets.readRange(path,0,hit.descriptor.length);
        tuf::Repository::verifyBytes(hit.descriptor,data);
        auto lock=json::parse(data);
        packages::PackageId target{r.publisher,package,branch};
        check(studio::lockIsIntact(lock)&&lock.at("digest")==ptr.release,"Branch and lock disagree");
        auto digest=tuf::sha256Hex(json::array({root,package,branch,ptr.revision,r.digest}).dump());
        if(cmd=="review"){
            // The publisher only suggests a folder name. It is checked again here, and the person installing decides.
            auto name=lock["install"].value("folder",std::string());
            if(!packages::folderName(name))name.clear();
            auto base=programsFolder();
            auto at=apps.location(target);
            bool have=bool(apps.receipt(target));
            return {{"package",package},{"publisher",r.publisher},{"root",root},{"branch",branch},
            {"version",ptr.version},{"artifact",r.artifact},{"permissions",r.permissions},{"approval",digest},
            {"kind",r.kind},{"facts",factsOf(lock,r.artifact,root)},{"installed",have},{"installed_version",have?apps.receipt(target)->version:""},
            {"shortcuts",have?json(shortcuts::kept(apps.slotPath(target))):lock["install"].value("shortcuts",json::array())},
            {"can_shortcut",shortcuts::supported()&&r.kind=="portable"},{"current_folder",have&&at?utf8(*at):""},{"folder_name",name},
            {"install_folder",name.empty()||base.empty()?"":utf8(base/fs::u8path(name))},
            {"page",lock.value("page",json::object())}};
        }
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
        fs::path chosen;
        if(a.size()>6&&!a[6].empty()){
            chosen=fs::u8path(a[6]);
            check(chosen.is_absolute(),"Enter the whole install folder, starting with the drive");
            std::error_code e;
            auto inside=fs::weakly_canonical(chosen,e).lexically_relative(fs::weakly_canonical(home,e));
            check(inside.empty()||*inside.begin()=="..","choose a folder outside Crane's own data");
        }
        auto result=packages::installRelease(apps,*src.repo,src.session,src.reader,src.targets,package,branch,ptr.version,home/"staging"/root,false,r.digest,
                                             chosen);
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
            json update={{"location",origin},{"approval",digest}};
            if(a.size()>7)update["shortcuts"]=shortcuts::text(shortcuts::parse(a[7]));   // made when the update is applied
            save(slot/"approved-update.json",update);
        }
        // Shortcuts are extra: a problem with one never undoes the installation.
        std::string shortcutProblem;
        if(result==packages::Activation::Active&&r.kind=="portable"&&shortcuts::supported())try{
            auto want=a.size()>7?shortcuts::parse(a[7]):shortcuts::kept(slot);
            if(!want.empty()||fs::exists(slot/"shortcuts.json"))shortcuts::apply(apps,installed,shortcutTarget(apps,installed),want);
            for(auto& w:want)release::reportLog(w=="desktop"?"Added the desktop shortcut":"Added the Start menu shortcut");
        }catch(const std::exception& e){shortcutProblem=e.what();release::reportLog("Installed, but without a shortcut: "+shortcutProblem);}
        return {{"shortcut_problem",shortcutProblem},{"status",result==packages::Activation::Active?"Installed":"Waiting for application exit"},{"version",ptr.version}};
    }

    // The library window.
    release::Progress progress;   // declared before the runner, which may still be reporting to it as it closes
    module::Runner runner;
    Packages(){runner.progress=&progress;}
    bool open=false,listed=false;
    json apps,review,published=json::array();
    char installFolder[1024]{};
    module::FolderPick folderPick;
    bool mineListed=false;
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
        else if((open||visible)&&!mineListed&&!runner.busy()){mineListed=true;runner.send({"published"});}
        json result;
        if(runner.poll(result)){
            auto& cmd=runner.sent.front();
            if(cmd=="list")apps=result;
            else if(cmd=="published"){published=result;runner.status.clear();}
            else if(cmd=="review"){
                review=result;
                snprintf(installFolder,sizeof installFolder,"%s",result.value("install_folder",std::string()).c_str());
            }
            else{
                runner.status=cmd=="install"||cmd=="activate"?module::installedText(result):cmd=="refresh-subscriptions"?"Subscriptions checked.":"Done.";
                if(cmd=="install"||cmd=="uninstall"||cmd=="activate"||cmd=="shortcuts"){listed=mineListed=false;review=nullptr;}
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
    void openFolder(const std::string& folder){
        auto& io=ui::GetPlatformIO();
        if(folder.empty()||!io.Platform_OpenInShellFn||!io.Platform_OpenInShellFn(ui::GetCurrentContext(),folder.c_str()))runner.status="Could not open "+folder;
    }
    void body(){
        float em=ui::GetFontSize();
        ui::BeginDisabled(runner.busy());
        ui::SeparatorText("Installed applications");
        if(ui::Button("Refresh")){listed=mineListed=false;}
        ui::SameLine();ui::SetNextItemWidth(std::min(14*em,ui::GetContentRegionAvail().x));
        ui::InputTextWithHint("##profile","Launch profile (optional)",launchProfile,sizeof launchProfile);
        if(ui::BeginTable("Applications",4,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable)){
            ui::TableSetupColumn("Application",ImGuiTableColumnFlags_WidthStretch);
            ui::TableSetupColumn("Version",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Branch",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Actions",ImGuiTableColumnFlags_WidthFixed,30*em);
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
                ui::SameLine();if(ui::SmallButton("Open folder"))openFolder(app.value("folder",std::string()));
                ui::SameLine();a[0]="verify";if(ui::SmallButton("Verify"))runner.send(a);
                if(app.value("kind","")=="portable"&&shortcuts::supported()){
                    ui::SameLine();if(ui::SmallButton("Shortcuts..."))ui::OpenPopup("shortcuts");
                    if(ui::BeginPopup("shortcuts")){
                        std::set<std::string> have;for(auto& x:app["shortcuts"])have.insert(x);
                        bool changed=false;
                        for(auto [which,label]:{std::pair{"desktop","Desktop"},{"applications",module::MenuName}}){
                            bool on=have.contains(which);
                            if(ui::Checkbox(label,&on)){changed=true;if(on)have.insert(which);else have.erase(which);}
                        }
                        if(changed){a[0]="shortcuts";auto c=a;c.push_back(shortcuts::text(have));runner.send(c);ui::CloseCurrentPopup();}
                        ui::EndPopup();
                    }
                }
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
        if(!published.empty()){
            ui::SeparatorText("Published from this PC");
            for(auto& p:published){
                ui::PushID(&p);
                ui::AlignTextToFramePadding();ui::TextUnformatted(p["name"].get<std::string>().c_str());ui::SameLine();
                ui::TextDisabled("%s",p["version"].get<std::string>().c_str());ui::SameLine();
                if(ui::SmallButton("Install here...")){
                    auto put=[](char* to,size_t n,const json& v){snprintf(to,n,"%s",v.get<std::string>().c_str());};
                    put(repo,sizeof repo,p["location"]);put(anchor,sizeof anchor,p["root"]);put(pkg,sizeof pkg,p["package"]);put(branch,sizeof branch,p["branch"]);
                    review=nullptr;runner.send({"review",repo,anchor,pkg,branch});
                }
                ui::PopID();
            }
        }
        if(review.is_object()){
            ui::SeparatorText(review.value("installed",false)?"Update":"Before you install");
            Args a={"install",repo,anchor,pkg,branch,review["approval"]};
            module::packageSummary(review);
            ui::Spacing();
            module::installFolderField(review,installFolder,sizeof installFolder,folderPick);
            module::shortcutBoxes(review);
            ui::Spacing();
            a.push_back(installFolder);a.push_back(module::shortcutChoice(review));
            button(review.value("installed",false)?"Update":"Install",a);a.resize(6);
            ui::SameLine();if(ui::Button("Cancel"))review=nullptr;
            if(review.is_object()&&ui::CollapsingHeader("Follow updates")){
                a[0]="subscribe";button("Subscribe",a);
                ui::SameLine();a.push_back("auto");button("Auto-download",a);
                ui::SameLine();a.back()="pin";button("Pin version",a);
                ui::SameLine();button("Unsubscribe",{"unsubscribe",review["root"],review["publisher"],review["package"],review["branch"]});
            }
        }
        ui::Spacing();
        if(ui::CollapsingHeader("Advanced: install from a repository")){
            module::note("For a repository somebody gave you. Get its trusted root file from the publisher directly.");
            bool edit=module::field("Repository folder or HTTPS",repo,sizeof repo);
            edit|=module::field("Pinned root file",anchor,sizeof anchor);
            edit|=module::field("Package ID",pkg,sizeof pkg,"studio.atlas");
            edit|=module::field("Branch",branch,sizeof branch);
            if(edit)review=nullptr;
            button("Review release",{"review",repo,anchor,pkg,branch});
            ui::SameLine();button("Check subscriptions",{"updates",repo,anchor});
        }
        ui::EndDisabled();
        if(!runner.status.empty()){ui::Spacing();line(runner.status);}
        progress_ui::panel(progress,utf8(home/"logs"/"packages.log"));
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Packages>();}
CRANE_DEFINE_MODULE("packages","Packages")
