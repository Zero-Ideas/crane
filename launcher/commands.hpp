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
#include <functional>
#include <set>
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
// A release set holds Crane itself and one library per module. Crane itself is always downloaded; a module's
// library only when that module is chosen, so nobody downloads modules they never use.
static bool isModuleFile(const std::string& name){
    for(auto& b:mods::catalog)if(name==mods::fileName(b))return true;
    return false;
}
// The chosen modules plus everything they need, e.g. Studio brings Packages.
static std::set<std::string> withDependencies(std::set<std::string> ids){
    for(bool grew=true;grew;){
        grew=false;
        for(auto& id:std::set<std::string>(ids))
            if(auto b=mods::bundled(id);b&&*b->requires_&&ids.insert(b->requires_).second)grew=true;
    }
    return ids;
}
static std::set<std::string> libraryFiles(const std::set<std::string>& ids){
    std::set<std::string> out;
    for(auto& id:withDependencies(ids))if(auto b=mods::bundled(id))out.insert(mods::fileName(*b));
    return out;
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
    // Finds a module library on this computer, or downloads it from the update channel: (file name, sha256) ->
    // a verified file, and whether it was downloaded just now.
    std::function<std::pair<fs::path,bool>(const std::string&,const std::string&)> obtain;
    bool count=true;   // false inside the installer, whose bar already counts these bytes
    std::map<std::string,std::optional<std::string>> before;   // active records as they were, for undo
    std::vector<fs::path> created;
    Builtins(fs::path r,ModuleSource m,decltype(obtain) get,bool counting)
        :root(std::move(r)),from(std::move(m)),obtain(std::move(get)),count(counting){}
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
        if(!mods::providesLibrary(*b))return {};   // a capability of another module, which is placed on its own
        auto dir=root/"modules"/s.id/s.digest,dest=dir/mods::fileName(*b);
        std::error_code ec;
        if(fs::is_regular_file(dest,ec)&&mods::sha256File(dest)==s.digest)return dest;   // installed before
        auto [source,fetched]=obtain(mods::fileName(*b),s.digest);
        bool fresh=!fs::exists(dir,ec);
        fs::create_directories(dir);
        if(fresh)created.push_back(dir);
        auto tmp=dest;tmp+=".partial";
        auto size=fs::file_size(source);
        if(count&&!fetched){release::reportTotal(size);release::reportDownloaded(size);}   // already on this computer
        release::reportLog("Installing module "+std::string(b->title)+" ("+release::byteText(size)+")");
        fs::copy_file(source,tmp,fs::copy_options::overwrite_existing);
        check(mods::sha256File(tmp)==s.digest,"Module copy failed verification: "+s.id);
        fs::rename(tmp,dest);
        if(count)release::reportInstalled(size);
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
                Builtins ops(home,from,[this,from](auto& name,auto& sha){return obtain(from,name,sha);},countInstall);
                features::apply(plan,p.arg(1),c,store,set,{},ops);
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
    struct Channel { std::unique_ptr<Opened> o; std::string base,text; ReleaseSet offered; };
    Channel openChannel(){
        auto src=updateSource();
        check(src.has_value(),"This Crane build has no update channel.");
        release::reportLog("Checking "+src->location+" for the newest Crane");
        Channel ch;
        try{ch.o=std::make_unique<Opened>(src->location,src->anchor,home/"trust");}
        catch(const tuf::Error& e){
            if(std::string(e.what()).find("timestamp.json does not exist")!=std::string::npos)
                throw std::runtime_error("No updates have been published to "+src->location+" yet.");
            throw;
        }
        auto& o=*ch.o;
        ch.base=platformPath();
        auto pointer=o.repo->lookup(o.session,ch.base+"/release.json");
        check(pointer.found,"No Crane release has been published for "+ch.base+" yet.");
        check(pointer.descriptor.length<=256*1024,"The published release.json is too large");
        ch.text=o.targets.readRange(ch.base+"/release.json",0,(uint64_t)pointer.descriptor.length);
        tuf::Repository::verifyBytes(pointer.descriptor,ch.text);
        ch.offered=parseSet(ch.text,{});
        return ch;
    }
    // An identical copy of a release file that is already on this computer, or nothing.
    fs::path sameFile(const std::string& name,const std::string& sha){
        std::error_code ec;
        std::vector<fs::path> places;
        for(auto& s:releaseSets(home))if(auto f=s.files.find(name);f!=s.files.end()&&f->second.sha256==sha)places.push_back(s.file(name));
        for(auto& b:mods::catalog)if(mods::providesLibrary(b)&&name==mods::fileName(b))places.push_back(home/"modules"/b.id/sha/name);
        for(auto& f:places)if(fs::is_regular_file(f,ec))try{if(mods::sha256File(f)==sha)return f;}catch(const std::exception&){}
        return {};
    }
    // The newest version of it on this computer, whose unchanged pieces needn't be downloaded again.
    fs::path olderFile(const std::string& name){
        std::error_code ec;const ReleaseSet* best=nullptr;auto sets=releaseSets(home);
        for(auto& s:sets)if(s.has(name)&&fs::is_regular_file(s.file(name),ec)&&(!best||release::compareVersions(s.version,best->version)>0))best=&s;
        if(best)return best->file(name);
        for(auto& b:mods::catalog)if(mods::providesLibrary(b)&&name==mods::fileName(b))try{
            if(auto r=record(b.id))if(auto f=home/"modules"/b.id/json::parse(*r).value("sha256","")/name;fs::is_regular_file(f,ec))return f;
        }catch(const std::exception&){}
        return {};
    }
    std::optional<std::string> record(const std::string& id){
        std::error_code ec;auto f=mods::recordFile(home,id);
        if(!fs::exists(f,ec))return std::nullopt;
        return read(f,4096);
    }
    // Downloads one file of a published version into `dir`, checked against the signed metadata. Returns the bytes
    // actually fetched (a resumed download fetches less).
    uint64_t fetch(Channel& ch,release::Stager& stager,const std::string& version,const std::string& name,
                   const std::string& sha,const fs::path& dir,bool addTotal){
        auto target=ch.base+"/"+version+"/"+name;
        auto d=ch.o->repo->lookup(ch.o->session,target);
        check(d.found,"The update channel no longer offers "+name+" for Crane "+version+". Update Crane first.");
        check(d.descriptor.sha256==sha,"release.json and the signed metadata disagree about "+name);
        if(addTotal)release::reportTotal((uint64_t)d.descriptor.length);
        auto older=olderFile(name);
        auto length=(uint64_t)d.descriptor.length,missing=older.empty()?length:release::missingBytes(d.descriptor,older);
        if(missing<length)stager.seed(d.descriptor,older);
        release::reportLog("Downloading "+name+" ("+(missing<length?release::byteText(missing)+" changed of ":"")+release::byteText(length)+")");
        auto staged=stager.stage(d.descriptor);
        release::reportLog("Verified "+name+" against the signed release");
        fs::create_directories(dir);
        auto file=dir/fs::u8path(name),tmp=file;tmp+=".partial";
        fs::copy_file(staged.file,tmp,fs::copy_options::overwrite_existing);
        ch.o->repo->verify(d.descriptor,tmp);
        fs::rename(tmp,file);
#ifndef _WIN32
        fs::permissions(file,fs::perms::owner_exec,fs::perm_options::add);
#endif
        stager.discard(d.descriptor);
        return staged.fetchedBytes;
    }
    // A module library for the set `m`: from the set's folder, from an earlier download of that version, or
    // downloaded now. Returns the verified file and whether it was downloaded just now.
    std::pair<fs::path,bool> obtain(const ModuleSource& m,const std::string& name,const std::string& sha){
        std::error_code ec;
        for(auto& dir:{m.dir,downloadRoot(home)/fs::u8path(m.version)}){
            auto f=dir/fs::u8path(name);
            if(fs::is_regular_file(f,ec)&&mods::sha256File(f)==sha)return {f,false};
        }
        check(m.version!="0"&&updateSource().has_value(),
              name+" is not on this computer and there is no update channel to download it from.");
        auto ch=openChannel();
        release::Stager stager(*ch.o->repo,ch.o->targets,home/"staging"/"releases");
        auto dir=downloadRoot(home)/fs::u8path(m.version);
        fetch(ch,stager,m.version,name,sha,dir,true);
        return {dir/fs::u8path(name),true};
    }
    // release-check also says what a download costs: Crane itself, and each module's library.
    static json sizes(const ReleaseSet& s){
        uint64_t crane=0;
        for(auto& [n,f]:s.files)if(!isModuleFile(n))crane+=f.length;
        json mod=json::object();
        for(auto& b:mods::catalog){   // its own library only, so sizes add up: Administration uses Networks' library
            auto it=s.files.find(mods::fileName(b));
            mod[b.id]=mods::providesLibrary(b)&&it!=s.files.end()?it->second.length:uint64_t(0);
        }
        return {{"crane",crane},{"modules",mod}};
    }
    // release-download [module...]: Crane itself, plus the libraries of the modules named and of those already
    // chosen on this computer. Files already downloaded and intact are kept.
    json channel(const Args& a){
        auto ch=openChannel();
        auto& offered=ch.offered;
        auto current=activeSet(home);
        bool newer=!current||release::compareVersions(offered.version,current->version)>0;
        json out={{"current",current?json(current->version):json(nullptr)},{"available",offered.version},{"update",newer},
                  {"platform",ch.base},{"sizes",sizes(offered)}};
        std::set<std::string> ids(a.begin()+1,a.end());
        for(auto& id:ids)check(mods::bundled(id)!=nullptr,"Unknown module "+id);
        auto pr=store.load();
        ids.insert(pr.requested.begin(),pr.requested.end());
        for(auto& [id,v]:pr.installed)ids.insert(id);
        auto libraries=libraryFiles(ids);
        if(a[0]=="release-check"){
            // What updating this computer really costs: unchanged files and unchanged pieces are taken from what is here.
            if(newer&&current){
                uint64_t cost=0;
                for(auto& [name,f]:offered.files){
                    if((isModuleFile(name)&&!libraries.count(name))||!sameFile(name,f.sha256).empty())continue;
                    auto d=ch.o->repo->lookup(ch.o->session,ch.base+"/"+offered.version+"/"+name);
                    auto older=olderFile(name);
                    cost+=d.found&&!older.empty()?release::missingBytes(d.descriptor,older):f.length;
                }
                out["download"]=cost;
            }
            return out;
        }
        if(!newer){out["status"]="up to date";release::reportLog("Crane "+offered.version+" is already the newest");return out;}
        release::reportLog("Crane "+offered.version+" is available"+(current?" (this computer has "+current->version+")":""));
        auto dest=downloadRoot(home)/fs::u8path(offered.version);
        std::vector<std::string> wanted,kept;
        if(!offered.files.empty()){std::error_code e;fs::remove(dest/"complete",e);}   // until every wanted file is here
        uint64_t size=0;
        std::error_code ec;
        for(auto& [name,f]:offered.files){
            if(isModuleFile(name)&&!libraries.count(name))continue;   // a module nobody here chose
            auto file=dest/fs::u8path(name);
            if(fs::is_regular_file(file,ec)&&fs::file_size(file,ec)==f.length&&mods::sha256File(file)==f.sha256)continue;
            if(auto same=sameFile(name,f.sha256);!same.empty()){
                fs::create_directories(dest);
                auto tmp=file;tmp+=".partial";
                fs::copy_file(same,tmp,fs::copy_options::overwrite_existing);
                check(mods::sha256File(tmp)==f.sha256,"Copy failed verification: "+name);
                fs::rename(tmp,file);
                kept.push_back(name);
                continue;
            }
            wanted.push_back(name);size+=f.length;
        }
        uint64_t fetched=0;
        if(!kept.empty())release::reportLog(std::to_string(kept.size())+" of "+std::to_string(kept.size()+wanted.size())+" files haven't changed");
        if(wanted.empty())release::reportLog("Nothing to download for Crane "+offered.version);
        else{
            release::reportTotal(size);   // the installer sets its own install total: its copy is the install
            release::Stager stager(*ch.o->repo,ch.o->targets,home/"staging"/"releases");
            for(auto& name:wanted){
                auto& f=offered.files.at(name);
                fetched+=fetch(ch,stager,offered.version,name,f.sha256,dest,false);
                if(countInstall)release::reportInstalled(f.length);
            }
        }
        {std::ofstream(dest/"release.json",std::ios::binary)<<ch.text;}
        {std::ofstream(dest/"complete")<<"1";}
        out["files"]=wanted;out["unchanged"]=kept;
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
