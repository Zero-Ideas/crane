// The Studio module: publish programs and files from a form. Crane writes the manifest, keeps the repository and its
// keys, and counts revisions. The hand-written manifest tools are under Advanced. Needs Packages.
#include "module_impl.hpp"
#include "shared.hpp"
#include "pick.hpp"
#include "project.hpp"
#include "studio.hpp"
#include "archive.hpp"
#include "journal.hpp"
#include <ctime>
#include <deque>

namespace console {
using namespace crane;
using crane::module::line;
namespace ui=ImGui;

static std::string entryFor(const std::string& kind){
    check(kind=="core"||kind=="launcher","Expected core or launcher");
    std::string name=kind=="core"?"Crane":"CraneLauncher";
#ifdef _WIN32
    name+=".exe";
#endif
    return name;
}

struct Studio final:module::Feature {
    fs::path home=module::featureHome;
    json run(const Args& a)override{
        check(!a.empty(),"Choose a command");
        Lease lease(home,"packages");   // studio builds and tests through the package store
        if(a[0]!="studio-publish")return execute(a);
        release::Progress local;
        auto* p=release::current?release::current:&local;
        p->begin("Publishing",home/"logs"/"packages.log");
        release::Reporting reporting(p);
        try{auto r=execute(a);p->end("Finished");return r;}
        catch(const std::exception& e){p->end(std::string("Failed: ")+e.what());throw;}
    }
    json execute(const Args& a){
        Params p{a};
        auto cmd=a[0];
        auto now=std::time(nullptr);
        // Saved form settings: <home>/studio/projects/<package id>.json
        auto projects=home/"studio"/"projects";
        if(cmd=="studio-projects"){
            json out=json::array();
            std::error_code e;
            for(auto& f:fs::directory_iterator(projects,e))if(f.path().extension()==".json")
                try{auto j=json::parse(read(f.path(),1<<20));if(j.is_object())out.push_back(j);}catch(const std::exception&){}
            std::sort(out.begin(),out.end(),[](const json& x,const json& y){return x.value("name","")<y.value("name","");});
            return out;
        }
        if(cmd=="studio-remove"){   // forgets the form only. Published releases stay
            check(p.arg(2)=="--confirm","Confirm removal");
            std::error_code e;fs::remove(projects/(p.id(1)+".json"),e);
            return execute({"studio-projects"});
        }
        if(cmd=="studio-save"||cmd=="studio-publish"){
            auto spec=json::parse(p.arg(1),nullptr,false);
            check(spec.is_object(),"The project settings are not valid");
            auto str=[&](const char* k){return spec.contains(k)&&spec[k].is_string()?spec[k].get<std::string>():std::string();};
            if(str("id").empty()){
                auto who=studio::slugOf(str("publisher")),what=studio::slugOf(str("name"));
                check(!who.empty()&&!what.empty(),"Enter a name and a publisher first");
                spec["id"]=who+"."+what;
                check(!fs::exists(projects/(str("id")+".json")),"You already have a package called "+str("name")+". Open it, or use another name");
            }
            auto file=projects/(str("id")+".json");
            check(token(str("id")),"That name can't be used");
            if(cmd=="studio-publish"){
                auto r=studio::publishProject(spec,home/"studio",now);
                spec["published"]=r.version;spec["published_branch"]=r.branch;
                spec["version"]=studio::nextVersion(r.version);spec["notes"]="";
            }
            fs::create_directories(projects);save(file,spec);
            return spec;
        }
        if(cmd=="github-export"){
            auto src=p.file(1),dest=p.file(2);
            release::requireOutside(dest,src);
            check(!fs::exists(dest),"Choose a new output directory");
            fs::create_directories(dest);
            size_t count=0;
            for(auto area:{"metadata","targets"}){
                check(!fs::is_symlink(src/area),"Repository must not contain symlinks");
                for(auto& e:fs::recursive_directory_iterator(src/area)){
                    check(!e.is_symlink(),"Repository must not contain symlinks");
                    if(!e.is_regular_file())continue;
                    auto relative=e.path().lexically_relative(src).generic_u8string();
                    std::string name(relative.begin(),relative.end());
                    check(!name.ends_with(".key"),"Refusing to export key material");
                    fs::copy_file(e.path(),dest/release::Https::asset(name));++count;
                }
            }
            return {{"assets",count}};
        }
        if(cmd=="publish-native"){
            release::requireOutside(p.file(2),p.file(1));
            release::Author author(p.file(1),release::loadKeys(p.file(2)),now);
            auto kind=p.id(3),entry=entryFor(kind),version=p.id(4);
            auto host=release::detectHost();
            auto folder="apps/"+kind+"/";
            auto fileName=utf8(p.file(5).filename());
            auto format=packages::formatOf(fileName);
            auto name=version+"-"+host.os+"-"+host.arch+"-"+(format==packages::Format::Single?entry:fileName);
            json inventory=json::array();
            if(format==packages::Format::Single)check(p.file(5).filename()==entry,"Unexpected executable name");
            else{
                // The inventory comes from the same extraction the client runs, so producer and consumer cannot disagree.
                struct Scratch{fs::path p;~Scratch(){std::error_code e;fs::remove_all(p,e);}}scratch{home/("publish-"+std::to_string(randombytes_random()))};
                fs::create_directories(scratch.p);
                for(auto& e:packages::extract(p.file(5),format,scratch.p))
                    if(!e.directory)inventory.push_back({{"path",e.path},{"sha256",e.sha256},{"length",e.size}});
                bool hasEntry=false;
                for(auto& f:inventory)hasEntry|=(f.at("path")==entry);
                check(hasEntry,"The archive does not contain "+entry);
            }
            check(!author.get(folder+name),"Build already published");
            auto bytes=read(p.file(5),128u<<20);
            constexpr size_t chunk=1u<<20;
            json sums=json::array();
            for(size_t i=0;i<bytes.size();i+=chunk)sums.push_back(tuf::sha256Hex(std::string_view(bytes).substr(i,chunk)));
            json artifact={{"os",host.os},{"arch",host.arch},{"entry",entry},{"file",name}};
            if(!inventory.empty())artifact["inventory"]=inventory;
            if(!host.libc.empty())artifact["libc"]=host.libc;
            json manifest={{"schema",1},{"package","crane."+kind},{"version",version},{"artifacts",json::array({artifact})}};
            author.put(folder+name,bytes,json{{"chunks",{{"size",chunk},{"sha256",sums}}},{"profile_schema_max",Journal::latestSchema()}}.dump());
            author.put(folder+"manifest.json",manifest.dump());author.commit();
            return manifest;
        }
        check(cmd=="validate"||cmd=="build"||cmd=="publish"||cmd=="test"||cmd=="preview"||cmd=="init"||cmd=="promote"||cmd=="withdraw",
              "Unknown studio command");
        if(cmd=="init"){
            auto repo=p.file(1),keys=p.file(2);
            release::requireOutside(keys,repo);
            check(!fs::exists(repo/"metadata"),"Repository already initialized");
            release::generateKeys(keys);release::Author::init(repo,release::loadKeys(keys),now);
            return {{"root",(repo/"metadata"/"1.root.json").string()}};
        }
        if(cmd=="promote"||cmd=="withdraw"){
            release::requireOutside(p.file(2),p.file(1));
            release::Author author(p.file(1),release::loadKeys(p.file(2)),now);
            if(cmd=="withdraw"){studio::withdraw(author,p.id(3),p.id(4));return {{"withdrawn",p.id(4)}};}
            return {{"revision",studio::promote(author,p.id(3),p.id(4),p.id(5),std::stoll(p.arg(6))).branchRevision}};
        }
        auto text=read(p.file(1),262144);
        auto errors=studio::validateProject(text);
        if(!errors.empty())throw std::runtime_error(studio::toJson(errors.front()).dump());
        if(cmd=="validate")return {{"valid",true}};
        if(cmd=="preview")return studio::previewPage(text);
        auto lock=studio::buildRelease(text,p.file(2));
        if(cmd=="build")return json::parse(lock);
        if(cmd=="test"){
            auto r=studio::testRelease(lock,p.file(2),release::detectHost(),home/("scratch-"+std::to_string(randombytes_random())));
            check(r.ok,r.problems.empty()?"Test failed":r.problems.front().message);
            return {{"steps",r.steps}};
        }
        for(auto dir:{p.file(1).parent_path(),p.file(2),p.file(3)})release::requireOutside(p.file(4),dir);
        release::Author author(p.file(3),release::loadKeys(p.file(4)),now);
        auto r=studio::publish(author,lock,p.file(2),std::stoll(p.arg(5)));
        return {{"revision",r.branchRevision},{"digest",r.releaseDigest}};
    }

    // ---- the form ----
    struct Build {char source[1024]{},entry[513]{};int os=0,arch=0;std::string scanned;std::vector<std::string> programs;std::future<std::vector<std::string>> scan;};
    struct Profile {char label[65]="Standard",args[513]{};};
    struct Form {
        char name[129]{},publisher[65]{},version[33]="1.0.0",folder[65]{},branch[65]="stable",license[129]{},summary[181]{},about[4096]{},
             notes[4096]{},documentation[513]{},support[513]{},highlights[600]{};
        int kind=0,accent=0;
        bool desktop=true,menu=true;   // the shortcuts suggested to whoever installs it
        std::string id,published;
        std::deque<Build> builds;
        std::vector<Profile> profiles;
    };
    static constexpr const char* OsIds[]={"windows","macos","linux"};
    static constexpr const char* OsNames[]={"Windows","macOS","Linux"};
    static constexpr const char* ArchIds[]={"x64","arm64","universal"};
    static constexpr const char* ArchNames[]={"64-bit (x64)","ARM64","Universal (Mac)"};
    static constexpr const char* AccentIds[]={"lagoon","violet","apricot"};
    static constexpr const char* AccentNames[]={"Lagoon","Violet","Apricot"};
    release::Progress progress;   // declared before the runner, which may still be reporting to it as it closes
    module::Runner runner;
    json saved=json::array();
    Form form;
    bool loaded=false,editing=false,folderTyped=false;
    std::string chosen,notice;
    module::FolderPick pick;
    size_t pickFor=0;
    Studio(){runner.progress=&progress;}

    static void put(char* to,size_t n,const std::string& v){snprintf(to,n,"%s",v.c_str());}
    static std::string str(const json& j,const char* k){return j.is_object()&&j.contains(k)&&j[k].is_string()?j[k].get<std::string>():std::string();}
    template<size_t N> static int indexOf(const char* const (&ids)[N],const std::string& v){for(size_t i=0;i<N;++i)if(v==ids[i])return int(i);return 0;}
    void addBuild(){
        form.builds.emplace_back();auto& b=form.builds.back();
        auto host=release::detectHost();b.os=indexOf(OsIds,host.os);b.arch=indexOf(ArchIds,host.arch);
    }
    void startNew(){
        form=Form{};form.profiles.push_back({});addBuild();chosen.clear();editing=true;folderTyped=false;notice.clear();
        for(auto& j:saved)if(!str(j,"publisher").empty())put(form.publisher,sizeof form.publisher,str(j,"publisher"));
    }
    void openProject(const json& j){
        form=Form{};chosen=form.id=str(j,"id");form.published=str(j,"published");editing=true;folderTyped=true;
        put(form.name,sizeof form.name,str(j,"name"));put(form.publisher,sizeof form.publisher,str(j,"publisher"));
        put(form.version,sizeof form.version,str(j,"version"));put(form.folder,sizeof form.folder,str(j,"folder"));
        put(form.branch,sizeof form.branch,str(j,"branch"));put(form.license,sizeof form.license,str(j,"license"));
        put(form.summary,sizeof form.summary,str(j,"summary"));put(form.about,sizeof form.about,str(j,"about"));
        put(form.notes,sizeof form.notes,str(j,"notes"));put(form.documentation,sizeof form.documentation,str(j,"documentation"));
        put(form.support,sizeof form.support,str(j,"support"));
        form.kind=str(j,"kind")=="archive";form.accent=indexOf(AccentIds,str(j,"accent"));
        std::string lines;for(auto& h:j.value("highlights",json::array()))if(h.is_string())lines+=(lines.empty()?"":"\n")+h.get<std::string>();
        put(form.highlights,sizeof form.highlights,lines);
        if(j.contains("shortcuts")){auto& s=j["shortcuts"];form.desktop=std::find(s.begin(),s.end(),json("desktop"))!=s.end();form.menu=std::find(s.begin(),s.end(),json("applications"))!=s.end();}
        for(auto& x:j.value("builds",json::array())){
            form.builds.emplace_back();auto& b=form.builds.back();
            put(b.source,sizeof b.source,str(x,"source"));put(b.entry,sizeof b.entry,str(x,"entry"));
            b.os=indexOf(OsIds,str(x,"os"));b.arch=indexOf(ArchIds,str(x,"arch"));
        }
        for(auto& x:j.value("profiles",json::array())){Profile r;put(r.label,sizeof r.label,str(x,"label"));put(r.args,sizeof r.args,str(x,"args"));form.profiles.push_back(r);}
        if(form.builds.empty())addBuild();
        if(form.profiles.empty())form.profiles.push_back({});
    }
    json spec() const {
        json j={{"id",form.id},{"name",form.name},{"publisher",form.publisher},{"version",form.version},{"kind",form.kind?"archive":"portable"},
            {"folder",form.folder},{"branch",form.branch},{"license",form.license},{"summary",form.summary},{"about",form.about},{"notes",form.notes},
            {"documentation",form.documentation},{"support",form.support},{"accent",AccentIds[form.accent]},{"highlights",json::array()},
            {"builds",json::array()},{"profiles",json::array()},{"shortcuts",json::array()}};
        if(form.desktop)j["shortcuts"].push_back("desktop");
        if(form.menu)j["shortcuts"].push_back("applications");
        if(!form.published.empty()){j["published"]=form.published;for(auto& x:saved)if(str(x,"id")==form.id)j["published_branch"]=str(x,"published_branch");}
        std::stringstream lines(form.highlights);
        for(std::string l;std::getline(lines,l);)if(!l.empty())j["highlights"].push_back(l);
        for(auto& b:form.builds)j["builds"].push_back({{"source",b.source},{"entry",form.kind?"":b.entry},{"os",OsIds[b.os]},{"arch",ArchIds[b.arch]}});
        for(auto& r:form.profiles)j["profiles"].push_back({{"label",r.label},{"args",r.args}});
        return j;
    }
    bool text(const char* label,char* buf,size_t n,const char* hint=""){return module::field(label,buf,n,hint);}
    // Finds the programs in a newly chosen folder, off the window's thread, and picks the likeliest one.
    void scan(Build& b){
        std::string key=std::string(b.source)+"|"+OsIds[b.os];
        if(b.scan.valid()&&b.scan.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            try{b.programs=b.scan.get();}catch(const std::exception&){b.programs.clear();}
            if(!b.entry[0]&&!b.programs.empty())put(b.entry,sizeof b.entry,b.programs.front());
        }
        if(b.scan.valid()||b.scanned==key||!b.source[0])return;
        b.scanned=key;b.programs.clear();
        auto path=fs::u8path(std::string(b.source));std::string os=OsIds[b.os];
        b.scan=std::async(std::launch::async,[path,os]{
            std::error_code e;
            if(fs::is_directory(path,e))return studio::programsIn(path,os);
            auto ext=path.extension().string();
            if(fs::is_regular_file(path,e)&&ext!=".zip"&&ext!=".gz"&&ext!=".tgz"&&ext!=".tar")return std::vector<std::string>{utf8(path.filename())};
            return std::vector<std::string>{};
        });
    }
    void filesSection(){
        float em=ui::GetFontSize();
        if(auto p=pick.take();!p.empty()&&pickFor<form.builds.size()){
            auto& b=form.builds[pickFor];put(b.source,sizeof b.source,utf8(p));b.entry[0]=0;
            if(!form.name[0])put(form.name,sizeof form.name,utf8(fs::is_directory(p)?p.filename():p.stem()));
        }
        for(size_t i=0;i<form.builds.size();++i){
            auto& b=form.builds[i];ui::PushID(int(i));
            scan(b);
            if(form.builds.size()>1){ui::Spacing();ui::TextDisabled("Build %d",int(i)+1);}
            ui::TextDisabled("Folder or file to publish");
            float room=module::canPick()?14*em:0;
            ui::SetNextItemWidth(std::max(10*em,ui::GetContentRegionAvail().x-room));
            if(ui::InputTextWithHint("##source","The folder with everything in it. Subfolders are kept",b.source,sizeof b.source))b.entry[0]=0;
            if(module::canPick()){
                ui::BeginDisabled(pick.busy());
                ui::SameLine();if(ui::Button("Folder...")){pickFor=i;pick.open(true,"Choose the folder to publish");}
                ui::SameLine();if(ui::Button("File...")){pickFor=i;pick.open(false,"Choose the file to publish");}
                ui::EndDisabled();
            }
            if(!form.kind){
                ui::TextDisabled("Program to run");
                ui::SetNextItemWidth(std::max(10*em,ui::GetContentRegionAvail().x-8*em));
                ui::InputTextWithHint("##entry",b.scan.valid()?"Looking for programs...":"For example Game.exe or bin/Game.exe",b.entry,sizeof b.entry);
                ui::SameLine();ui::BeginDisabled(b.programs.empty());
                if(ui::Button("Choose..."))ui::OpenPopup("programs");
                ui::EndDisabled();
                if(ui::BeginPopup("programs")){for(auto& x:b.programs)if(ui::Selectable(x.c_str()))put(b.entry,sizeof b.entry,x);ui::EndPopup();}
            }
            ui::TextDisabled("Runs on");
            ui::SetNextItemWidth(9*em);ui::Combo("##os",&b.os,OsNames,3);ui::SameLine();
            ui::SetNextItemWidth(11*em);ui::Combo("##arch",&b.arch,ArchNames,b.os==1?3:2);
            if(b.os!=1&&b.arch==2)b.arch=0;
            if(form.builds.size()>1){ui::SameLine();if(ui::SmallButton("Remove this build")&&!pick.busy()){form.builds.erase(form.builds.begin()+i);ui::PopID();break;}}
            ui::PopID();
        }
        if(form.builds.size()<8&&ui::SmallButton("+ Add another system"))addBuild();
    }
    void formPage(){
        float em=ui::GetFontSize();
        ui::SeparatorText("What you're publishing");
        ui::RadioButton("Program or game",&form.kind,0);ui::SameLine();ui::RadioButton("Files only",&form.kind,1);
        filesSection();
        ui::Spacing();
        if(ui::BeginTable("basics",2,ImGuiTableFlags_SizingStretchSame)){
            ui::TableNextColumn();
            text("Name",form.name,sizeof form.name,"My Game");
            ui::TableNextColumn();
            ui::BeginDisabled(!form.published.empty());text("Publisher",form.publisher,sizeof form.publisher,"Your name or team");ui::EndDisabled();
            ui::TableNextColumn();text("Version",form.version,sizeof form.version,"1.0.0");
            ui::TableNextColumn();text("One-line description",form.summary,sizeof form.summary);
            ui::EndTable();
        }
        ui::SeparatorText("Installing");
        if(!folderTyped){   // follows the name until somebody edits it
            std::string f=form.name;for(auto& c:f)if((unsigned char)c<32||std::strchr("\\/:*?\"<>|",c))c=' ';
            while(!f.empty()&&(f.back()==' '||f.back()=='.'))f.pop_back();
            put(form.folder,sizeof form.folder,f);
        }
        if(text("Install folder name",form.folder,sizeof form.folder,"My Game"))folderTyped=true;
        module::note("Suggested to whoever installs it, inside their usual programs folder. They can pick any other folder.");
        if(!form.kind){
            ui::TextDisabled("Shortcuts to suggest");
            ui::Checkbox("Desktop",&form.desktop);ui::SameLine();ui::Checkbox("Start menu or app menu",&form.menu);
        }
        if(!form.kind&&ui::CollapsingHeader("Launch options")){
            module::note("The first one is the default. Put arguments with spaces in \"quotes\".");
            for(size_t i=0;i<form.profiles.size();++i){
                ui::PushID(int(i));auto& r=form.profiles[i];
                ui::SetNextItemWidth(12*em);ui::InputTextWithHint("##label","Name",r.label,sizeof r.label);ui::SameLine();
                ui::SetNextItemWidth(std::max(8*em,ui::GetContentRegionAvail().x-5*em));ui::InputTextWithHint("##args","Arguments, for example -windowed",r.args,sizeof r.args);
                if(form.profiles.size()>1){ui::SameLine();if(ui::SmallButton("Remove")){form.profiles.erase(form.profiles.begin()+i);ui::PopID();break;}}
                ui::PopID();
            }
            if(form.profiles.size()<12&&ui::SmallButton("+ Add launch option"))form.profiles.push_back({});
        }
        if(ui::CollapsingHeader("Page and details")){
            ui::TextDisabled("About");ui::InputTextMultiline("##about",form.about,sizeof form.about,{-1,5*em});
            ui::TextDisabled("Highlights, one per line (up to 6)");ui::InputTextMultiline("##highlights",form.highlights,sizeof form.highlights,{-1,4.5f*em});
            ui::TextDisabled("What's new in this version");ui::InputTextMultiline("##notes",form.notes,sizeof form.notes,{-1,4*em});
            text("Documentation link",form.documentation,sizeof form.documentation,"https://");
            text("Support link",form.support,sizeof form.support,"https://");
            text("License (shown before installing)",form.license,sizeof form.license,"All rights reserved");
            ui::TextDisabled("Color");ui::SetNextItemWidth(10*em);ui::Combo("##accent",&form.accent,AccentNames,3);
            text("Branch",form.branch,sizeof form.branch,"stable");
            module::note("Use another branch, such as beta, to keep test versions apart.");
        }
        ui::Spacing();
        if(ui::Button("Publish",{9*em,0})){notice.clear();runner.send({"studio-publish",spec().dump()});}
        ui::SameLine();if(ui::Button("Save draft")){notice.clear();runner.send({"studio-save",spec().dump()});}
        if(!form.id.empty()){
            ui::SameLine();if(ui::Button("Remove from list..."))ui::OpenPopup("Remove from list?");
            if(ui::BeginPopupModal("Remove from list?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                ui::TextUnformatted("This forgets these settings. Versions you already published stay available.");
                if(ui::Button("Remove",{8*em,0})){runner.send({"studio-remove",form.id,"--confirm"});ui::CloseCurrentPopup();}
                ui::SameLine();if(ui::Button("Cancel",{8*em,0}))ui::CloseCurrentPopup();
                ui::EndPopup();
            }
            ui::TextDisabled("%s%s",form.id.c_str(),form.published.empty()?"":("   last published "+form.published).c_str());
        }
    }
    bool open=false;
    json preview;
    char project[1024]{},dist[1024]{},repo[1024]{},keys[1024]{},revision[32]="0";
    void button(const char* label,Args args){if(ui::Button(label))runner.send(std::move(args));}
    void menu()override{ui::MenuItem("Publisher project",nullptr,&open);}
    void draw()override{
        json result;
        if(runner.poll(result)){
            auto& cmd=runner.sent.front();
            if(cmd=="studio-projects"||cmd=="studio-remove"){
                saved=result;runner.status.clear();
                if(cmd=="studio-remove"){editing=false;chosen.clear();}
                return finish();
            }
            if(cmd=="studio-save"||cmd=="studio-publish"){
                bool replaced=false;
                for(auto& x:saved)if(str(x,"id")==str(result,"id")){x=result;replaced=true;}
                if(!replaced)saved.push_back(result);
                openProject(result);runner.status.clear();
                notice=cmd=="studio-save"?"Draft saved.":"Published "+str(result,"name")+" "+str(result,"published")+
                    ". Install it from the Packages tab. It's on this PC only for now, so other people can't download it yet.";
                return finish();
            }
            if(cmd=="preview")preview=result;
            runner.status=cmd=="build"?"Build verified.":cmd=="validate"?"Project is valid.":cmd=="preview"?"Page preview below.":result.dump();
        }
        if((open||visible)&&!loaded&&!runner.busy()){loaded=true;runner.send({"studio-projects"});}
        finish();
    }
    void finish(){
        visible=false;
        if(!open)return;   // a host without tabs: the floating window
        float em=ui::GetFontSize();
        ui::SetNextWindowSize({46*em,30*em},ImGuiCond_FirstUseEver);
        if(ui::Begin("Studio",&open,ImGuiWindowFlags_NoSavedSettings))body();
        ui::End();
    }
    bool visible=false;   // its tab was drawn this frame
    void page()override{visible=true;body();}
    void body(){
        float em=ui::GetFontSize();
        ui::BeginChild("projects",{13*em,0},ImGuiChildFlags_Borders);
        ui::TextDisabled("YOUR PACKAGES");ui::Spacing();
        ui::BeginDisabled(runner.busy());
        for(auto& j:saved){
            ui::PushID(&j);
            if(ui::Selectable(str(j,"name").c_str(),editing&&chosen==str(j,"id"))){notice.clear();runner.status.clear();openProject(j);}
            ui::PopID();
        }
        if(ui::Selectable("+ New package",editing&&chosen.empty())){runner.status.clear();startNew();}
        ui::Separator();
        if(ui::Selectable("Advanced",!editing&&advanced)){editing=false;advanced=true;chosen.clear();}
        ui::EndDisabled();
        ui::EndChild();
        ui::SameLine();
        ui::BeginChild("project",{0,0});
        ui::BeginDisabled(runner.busy());
        if(editing)formPage();
        else if(advanced)tools();
        else{
            ui::Spacing();ui::TextUnformatted("Publish a program, a game or a set of files");
            module::note("Choose a folder, give it a name and press Publish. Crane handles the signing, keys and version records.");
            ui::Spacing();if(ui::Button("New package",{10*em,0}))startNew();
        }
        ui::EndDisabled();
        if(!notice.empty()){ui::Spacing();line(notice);}
        if(!runner.status.empty()&&runner.status!="Ready"&&runner.status!="Working..."){ui::Spacing();line(runner.status);}
        // The steps so far. The full log is also in <home>/logs/packages.log.
        if(auto now=progress.snapshot();now.active){ui::Spacing();ui::Text("%s...",now.phase.c_str());}
        else if(editing&&!now.lines.empty()&&ui::CollapsingHeader("Publishing log"))for(auto& l:now.lines)ui::TextDisabled("%s",l.c_str());
        ui::EndChild();
    }
    bool advanced=false;
    void tools(){
        module::note("For a hand-written manifest and your own repository. The form does all of this by itself.");
        if(module::beginSection("Studio")){
            ui::TableNextColumn();
            ui::TextUnformatted("Publisher project");ui::Spacing();
            module::field("Manifest (.toml)",project,sizeof project);
            module::field("Artifact folder",dist,sizeof dist);
            button("Validate",{"validate",project});ui::SameLine();
            button("Preview",{"preview",project});ui::SameLine();
            button("Build",{"build",project,dist});ui::SameLine();
            button("Test install",{"test",project,dist});
            ui::TableNextColumn();
            ui::TextUnformatted("Local publication");ui::Spacing();
            module::field("Repository folder",repo,sizeof repo);
            module::field("Separate key folder",keys,sizeof keys);
            module::field("Expected revision",revision,sizeof revision);
            button("Create repository and keys",{"init",repo,keys});
            button("Sign and publish",{"publish",project,dist,repo,keys,revision});
            module::note("Keys must live outside the project folder.");
            module::endSection();
        }
        if(preview.is_object()){ui::SeparatorText("Page preview");module::page(preview);}
        if(!runner.status.empty()){ui::Spacing();line(runner.status);}
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Studio>();}
CRANE_DEFINE_MODULE("studio","Studio")
