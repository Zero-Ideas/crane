// The Studio module: validate, build, test and sign releases into a local repository. Needs Packages.
#include "module_impl.hpp"
#include "shared.hpp"
#include "studio.hpp"
#include "archive.hpp"
#include "journal.hpp"
#include <ctime>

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
        return execute(a);
    }
    json execute(const Args& a){
        Params p{a};
        auto cmd=a[0];
        auto now=std::time(nullptr);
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

    module::Runner runner;
    bool open=false;
    json preview;
    char project[1024]{},dist[1024]{},repo[1024]{},keys[1024]{},revision[32]="0";
    void button(const char* label,Args args){if(ui::Button(label))runner.send(std::move(args));}
    void menu()override{ui::MenuItem("Publisher project",nullptr,&open);}
    void draw()override{
        json result;
        if(runner.poll(result)){
            auto& cmd=runner.sent.front();
            if(cmd=="preview")preview=result;
            runner.status=cmd=="build"?"Build verified.":cmd=="validate"?"Project is valid.":cmd=="preview"?"Page preview below.":result.dump();
        }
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
        ui::BeginDisabled(runner.busy());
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
        ui::EndDisabled();
        if(preview.is_object()){ui::SeparatorText("Page preview");module::page(preview);}
        if(!runner.status.empty()){ui::Spacing();line(runner.status);}
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Studio>();}
CRANE_DEFINE_MODULE("studio","Studio")
