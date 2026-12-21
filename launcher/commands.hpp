// The launcher's own commands: the feature profile, module installation, updates and recovery. Feature commands
// (packages, studio, network-*) are not implemented here: they run inside the installed module that owns them.
#include "shared.hpp"
#include "host.hpp"
#include "planner.hpp"
#include "ipc.hpp"
#include <sqlite3.h>
#include "slots.hpp"
#include "update.hpp"
#include <SDL3/SDL.h>
#include <ctime>
#include <map>
#include <optional>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif
namespace console {
using namespace crane;
namespace mods=crane::modules;

// Modules ship in a "modules" folder beside the launcher executable. The release set is whatever is bundled there,
// identified by the real SHA-256 of each library, so a feature whose library is missing is simply not offered.
static fs::path bundleDir(){
    auto base=SDL_GetBasePath();
    return base?crane::path(base)/"modules":fs::path{};
}
static const std::map<std::string,std::string>& bundledDigests(){
    static std::map<std::string,std::string> digests=[]{
        std::map<std::string,std::string> out;
        for(auto& b:mods::catalog){
            auto file=bundleDir()/mods::fileName(b);
            std::error_code ec;
            if(fs::is_regular_file(file,ec))try{out[b.id]=mods::sha256File(file);}catch(const std::exception&){}
        }
        return out;
    }();
    return digests;
}
static features::ReleaseSet components(){
    features::ReleaseSet set;
    auto h=release::detectHost();set.platform=h.os+"-"+h.arch;
    for(auto& b:mods::catalog){
        auto digest=bundledDigests().find(b.id);
        if(digest==bundledDigests().end())continue;
        Args deps;if(*b.requires_)deps.push_back(b.requires_);
        set.components[b.id]={b.id,"1",digest->second,deps,{},{b.grant}};
    }
    return set;
}
// Installs bundled modules into <root>/modules/<id>/<sha256>/<file> and keeps <root>/modules/<id>/active.json in
// step with the profile. Installed directories are immutable: a new build lands beside the old one, so a desktop
// that still has the old library attached keeps working until it rescans. Nothing is deleted on removal; the
// files stay for rollback and user data is never touched.
struct Builtins:features::ModuleOps {
    fs::path root;
    std::map<std::string,std::optional<std::string>> before;   // active records as they were, for undo
    std::vector<fs::path> created;
    explicit Builtins(fs::path r):root(std::move(r)){}
    std::optional<std::string> record(const std::string& id){
        std::error_code ec;
        if(!fs::exists(mods::recordFile(root,id),ec))return std::nullopt;
        return read(mods::recordFile(root,id),4096);
    }
    void remember(const std::string& id){if(!before.count(id))before[id]=record(id);}
    void restore(const std::string& id){
        auto it=before.find(id);
        if(it==before.end())return;
        auto file=mods::recordFile(root,id);
        std::error_code ec;
        if(it->second)save(file,json::parse(*it->second));else fs::remove(file,ec);
    }
    fs::path place(const features::Step& s){
        auto b=mods::bundled(s.id);check(b,"Unavailable feature");
        auto source=bundleDir()/mods::fileName(*b);
        check(fs::is_regular_file(source)&&mods::sha256File(source)==s.digest,"Incompatible component: "+s.id);
        if(!mods::providesLibrary(*b))return {};   // a capability of another module
        auto dir=root/"modules"/s.id/s.digest,dest=dir/mods::fileName(*b);
        std::error_code ec;
        if(fs::is_regular_file(dest,ec)&&mods::sha256File(dest)==s.digest)return dest;
        bool fresh=!fs::exists(dir,ec);
        fs::create_directories(dir);
        if(fresh)created.push_back(dir);
        auto tmp=dest;tmp+=".partial";
        fs::copy_file(source,tmp,fs::copy_options::overwrite_existing);
        check(mods::sha256File(tmp)==s.digest,"Module copy failed verification: "+s.id);
        fs::rename(tmp,dest);
        return dest;
    }
    void install(const features::Step& s)override{place(s);}
    void activate(const features::Step& s)override{
        auto dest=place(s);
        if(dest.empty())return;
        remember(s.id);
        save(mods::recordFile(root,s.id),{{"file",utf8(dest.filename())},{"sha256",s.digest},{"version",s.version},{"since",std::time(nullptr)}});
    }
    void deactivate(const std::string& id)override{
        remember(id);
        std::error_code ec;fs::remove(mods::recordFile(root,id),ec);
    }
    void remove(const std::string&,bool data)override{check(!data,"Remove data separately");}
    void undo(const features::Step& s)override{
        restore(s.id);
        if(s.action==features::Action::Install||s.action==features::Action::Upgrade){
            auto dir=root/"modules"/s.id/s.digest;
            for(auto& c:created)if(c==dir){std::error_code ec;fs::remove_all(dir,ec);}
        }
    }
};
struct Console {
    fs::path home;
    fs::path engineHome;
    features::Store store;
#include "maintenance.inl"
    explicit Console(fs::path dir,fs::path engine):home(dir),engineHome(engine),store(home/"features.json"){fs::create_directories(home);}
    bool active(const std::string& id){
        auto p=store.load();return p.installed.count(id)&&!p.disabled.count(id);
    }
    json run(const Args& a){
        check(!a.empty(),"Choose a command");
        const auto& cmd=a.front();
        if(cmd=="features"||cmd=="plan"||cmd=="start"||cmd=="status"||cmd=="rollback"||
           cmd=="check-update"||cmd=="update"||cmd=="login-start")return execute(a);
        if(cmd=="apply"){
            Lease features(home,"features"),packages(home,"packages"),networks(home,"networks");
            return execute(a);
        }
        return dispatch(a);
    }
    // Runs a feature command inside the module that owns it, loaded exactly as the desktop loads it.
    json dispatch(const Args& a){
        auto owner=mods::ownerOf(a.front());
        check(!owner.empty(),"Unknown command "+a.front());
        auto b=mods::bundled(owner);
        check(active(owner),std::string("Enable ")+b->title+" under Features");
        mods::Host host(home,engineHome);
        host.rescan();
        auto lib=host.find(owner);
        check(lib,host.problems.empty()?std::string(b->title)+" is not installed":host.problems.front());
        return lib->command(a);
    }
    json execute(const Args& a){
        check(!a.empty(),"Choose a command");
        Params p{a};
        auto cmd=a[0];
        if(cmd=="features"){
            auto pr=store.load();
            return {{"requested",pr.requested},{"installed",pr.installed},{"disabled",pr.disabled},{"revision",pr.revision}};
        }
        if(cmd=="plan"||cmd=="apply"){
            auto pr=store.load();auto set=components();
            features::Change c;
            for(size_t i=cmd=="plan"?1:2;i<a.size();++i)c.add.insert(p.id(i));
            for(auto& name:pr.requested)if(!c.add.count(name))c.remove.insert(name);
            auto plan=features::plan(pr,set,c);
            if(cmd=="apply"){
                Builtins ops(home);features::apply(plan,p.arg(1),c,store,set,{},ops);
                return execute({"features"});
            }
            json steps=json::array();
            for(auto& s:plan.steps)steps.push_back((s.action==features::Action::Remove?"Remove ":"Enable ")+s.id);
            return {{"steps",steps},{"required",plan.required},{"permissions",plan.permissionsAdded},{"blockers",plan.blockers},{"approval",plan.digest}};
        }
        if(cmd=="login-start")return login(a);
        if(cmd=="start"||cmd=="rollback"||cmd=="status")return offline(a);
        check(cmd=="check-update"||cmd=="update","Unknown command "+cmd);
        Opened src(p.arg(1),p.file(2),home/"trust");
        return maintain(a,src.root,*src.repo,src.session,src.reader,src.targets);
    }
};
}
