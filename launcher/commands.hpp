// The launcher's own commands: the feature profile, module installation, updates and recovery. Feature commands
// (packages, studio, network-*) are not implemented here: they run inside the installed module that owns them.
#include "shared.hpp"
#include "host.hpp"
#include "planner.hpp"
#include "ipc.hpp"
#include <sqlite3.h>
#include "slots.hpp"
#include "update.hpp"
#include "releases.hpp"
#include "progress.hpp"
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

// Modules install from the active release set (releases.hpp). A build without one falls back to a "modules" folder
// beside the launcher. Each component's version carries the set's version and the library's digest, so a different
// build of a module is an upgrade the planner sees.
struct ModuleSource { fs::path dir; std::string version; std::map<std::string,std::string> digests; };
static ModuleSource moduleSource(const fs::path& home){
    ModuleSource m;
    if(auto s=activeSet(home)){
        m.dir=s->dir;m.version=s->version;
        for(auto& b:mods::catalog){
            auto f=s->files.find(mods::fileName(b));
            if(f!=s->files.end())m.digests[b.id]=f->second.sha256;
        }
        return m;
    }
    m.dir=executableDir()/"modules";m.version="0";
    for(auto& b:mods::catalog){
        auto file=m.dir/mods::fileName(b);
        std::error_code ec;
        if(fs::is_regular_file(file,ec))try{m.digests[b.id]=mods::sha256File(file);}catch(const std::exception&){}
    }
    return m;
}
static features::ReleaseSet components(const ModuleSource& m){
    features::ReleaseSet set;
    auto h=release::detectHost();set.platform=h.os+"-"+h.arch;
    for(auto& b:mods::catalog){
        auto digest=m.digests.find(b.id);
        if(digest==m.digests.end())continue;
        Args deps;if(*b.requires_)deps.push_back(b.requires_);
        set.components[b.id]={b.id,m.version+"+"+digest->second.substr(0,12),digest->second,deps,{},{b.grant}};
    }
    return set;
}// Installs bundled modules into <root>/modules/<id>/<sha256>/<file> and keeps <root>/modules/<id>/active.json in
// step with the profile. Installed directories are immutable: a new build lands beside the old one, so a desktop
// that still has the old library attached keeps working until it rescans. Nothing is deleted on removal; the
// files stay for rollback and user data is never touched.
struct Builtins:features::ModuleOps {
    fs::path root;
    ModuleSource from;
    std::map<std::string,std::optional<std::string>> before;   // active records as they were, for undo
    std::vector<fs::path> created;
    Builtins(fs::path r,ModuleSource m):root(std::move(r)),from(std::move(m)){}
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
        auto source=from.dir/mods::fileName(*b);
        check(fs::is_regular_file(source)&&mods::sha256File(source)==s.digest,"Incompatible component: "+s.id);
        if(!mods::providesLibrary(*b))return {};   // a capability of another module
        auto dir=root/"modules"/s.id/s.digest,dest=dir/mods::fileName(*b);
        std::error_code ec;
        if(fs::is_regular_file(dest,ec)&&mods::sha256File(dest)==s.digest)return dest;
        bool fresh=!fs::exists(dir,ec);
        fs::create_directories(dir);
        if(fresh)created.push_back(dir);
        auto tmp=dest;tmp+=".partial";
        auto size=fs::file_size(source);
        release::reportTotal(size);release::reportDownloaded(size);   // already on this computer
        release::reportLog("Installing module "+std::string(b->title)+" ("+release::byteText(size)+")");
        fs::copy_file(source,tmp,fs::copy_options::overwrite_existing);
        check(mods::sha256File(tmp)==s.digest,"Module copy failed verification: "+s.id);
        fs::rename(tmp,dest);
        release::reportInstalled(size);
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
    bool countInstall=true;   // false while the installer downloads: its own copy into place is the install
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
           cmd=="check-update"||cmd=="update"||cmd=="login-start"||cmd=="release-check"||cmd=="release-download")return execute(a);
        if(cmd=="sync")return sync();
        if(cmd=="release-info")return releaseInfo();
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
            auto pr=store.load();auto from=moduleSource(home);auto set=components(from);
            features::Change c;
            for(size_t i=cmd=="plan"?1:2;i<a.size();++i)c.add.insert(p.id(i));
            for(auto& name:pr.requested)if(!c.add.count(name))c.remove.insert(name);
            auto plan=features::plan(pr,set,c);
            if(cmd=="apply"){
                Builtins ops(home,from);features::apply(plan,p.arg(1),c,store,set,{},ops);
                return execute({"features"});
            }
            json steps=json::array();
            for(auto& s:plan.steps)steps.push_back((s.action==features::Action::Remove?"Remove ":"Enable ")+s.id);
            return {{"steps",steps},{"required",plan.required},{"permissions",plan.permissionsAdded},{"blockers",plan.blockers},{"approval",plan.digest}};
        }
        if(cmd=="login-start")return login(a);
        if(cmd=="release-check"||cmd=="release-download")return channel(a);
        if(cmd=="start"||cmd=="rollback"||cmd=="status")return offline(a);
        check(cmd=="check-update"||cmd=="update","Unknown command "+cmd);
        Opened src(p.arg(1),p.file(2),home/"trust");
        return maintain(a,src.root,*src.repo,src.session,src.reader,src.targets);
    }
    // Brings installed modules in line with the active release set, keeping the user's selection. Quiet when
    // nothing changed or the set cannot serve the selection.
    json sync(){
        auto pr=store.load();
        if(pr.requested.empty())return json::array();
        Args plan{"plan"};plan.insert(plan.end(),pr.requested.begin(),pr.requested.end());
        auto p=execute(plan);
        if(!p["blockers"].empty()||p["steps"].empty())return json::array();
        Args apply{"apply",p["approval"].get<std::string>()};apply.insert(apply.end(),pr.requested.begin(),pr.requested.end());
        run(apply);
        return p["steps"];
    }
    json releaseInfo(){
        auto s=activeSet(home);
        auto src=updateSource();
        return {{"version",s?json(s->version):json(nullptr)},{"folder",s?json(utf8(s->dir)):json(nullptr)},
                {"downloaded",s&&s->downloaded},{"platform",platformPath()},{"channel",src?json(src->location):json(nullptr)}};
    }
    // The update channel: a signed repository whose <os>/<cpu>/release.json names the newest set, and whose
    // <os>/<cpu>/<version>/<file> targets are the files. Every byte is checked against the signed metadata.
    json channel(const Args& a){
        auto src=updateSource();
        check(src.has_value(),"This Crane build has no update channel.");
        release::reportLog("Checking "+src->location+" for the newest Crane");
        std::unique_ptr<Opened> opened;
        try{opened=std::make_unique<Opened>(src->location,src->anchor,home/"trust");}
        catch(const tuf::Error& e){
            if(std::string(e.what()).find("timestamp.json does not exist")!=std::string::npos)
                throw std::runtime_error("No updates have been published to "+src->location+" yet.");
            throw;
        }
        auto& o=*opened;
        auto base=platformPath();
        auto pointer=o.repo->lookup(o.session,base+"/release.json");
        check(pointer.found,"No Crane release has been published for "+base+" yet.");
        check(pointer.descriptor.length<=256*1024,"The published release.json is too large");
        auto text=o.targets.readRange(base+"/release.json",0,(uint64_t)pointer.descriptor.length);
        tuf::Repository::verifyBytes(pointer.descriptor,text);
        auto offered=parseSet(text,{});
        auto current=activeSet(home);
        bool newer=!current||release::compareVersions(offered.version,current->version)>0;
        json out={{"current",current?json(current->version):json(nullptr)},{"available",offered.version},{"update",newer},{"platform",base}};
        if(a[0]=="release-check")return out;
        if(!newer){out["status"]="up to date";release::reportLog("Crane "+offered.version+" is already the newest");return out;}
        release::reportLog("Crane "+offered.version+" is available"+(current?" (this computer has "+current->version+")":""));
        auto dest=downloadRoot(home)/fs::u8path(offered.version);
        uint64_t fetched=0;
        if(fs::exists(dest/"complete"))release::reportLog("Crane "+offered.version+" was already downloaded");
        else{
            uint64_t size=0;for(auto& [n,f]:offered.files)size+=f.length;
            release::reportTotal(size);
            if(!countInstall)release::reportInstallTotal(size);   // the installer measures its own copy, not this one
            fs::create_directories(dest);
            release::Stager stager(*o.repo,o.targets,home/"staging"/"releases");
            for(auto& [name,f]:offered.files){
                auto target=base+"/"+offered.version+"/"+name;
                auto d=o.repo->lookup(o.session,target);
                check(d.found,"The channel does not sign "+target);
                check(d.descriptor.sha256==f.sha256,"release.json and the signed metadata disagree about "+name);
                release::reportLog("Downloading "+name+" ("+release::byteText((uint64_t)d.descriptor.length)+")");
                auto staged=stager.stage(d.descriptor);
                fetched+=staged.fetchedBytes;
                release::reportLog("Verified "+name+" against the signed release");
                auto file=dest/fs::u8path(name),tmp=file;tmp+=".partial";
                fs::copy_file(staged.file,tmp,fs::copy_options::overwrite_existing);
                o.repo->verify(d.descriptor,tmp);
                fs::rename(tmp,file);
#ifndef _WIN32
                fs::permissions(file,fs::perms::owner_exec,fs::perm_options::add);
#endif
                stager.discard(d.descriptor);
                if(countInstall)release::reportInstalled((uint64_t)d.descriptor.length);
            }
            {std::ofstream(dest/"release.json",std::ios::binary)<<text;}
            {std::ofstream(dest/"complete")<<"1";}
        }
        // Keep the two newest downloads: the one Crane may still be running from, and the new one.
        std::vector<ReleaseSet> downloads;
        for(auto& s:releaseSets(home))if(s.downloaded)downloads.push_back(s);
        std::sort(downloads.begin(),downloads.end(),[](auto& x,auto& y){return release::compareVersions(x.version,y.version)>0;});
        for(size_t i=2;i<downloads.size();++i){std::error_code ec;fs::remove_all(downloads[i].dir,ec);}
        out["downloaded"]=fetched;out["status"]="downloaded";
        out["modules"]=countInstall?sync():json::array();   // the installer leaves this to the installed launcher
        return out;
    }
};
}
