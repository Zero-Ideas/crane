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
#include "project.hpp"
#include "archive.hpp"
#include "share.hpp"
#include <atomic>
#include <ctime>
#include <mutex>
#include <thread>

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

// A repository on somebody else's computer, read with a package code.
struct SharedRepository final:release::Remote {
    crane::ShareGuest guest;
    explicit SharedRepository(const std::string& code):guest(code){}
    static crane::tuf::Error lost(const std::exception& e){return {tuf::Err::Transport,e.what()};}
    tuf::Fetch fetch(const std::string& name,size_t limit)override{
        std::string out;
        try{if(!guest.read("metadata/"+name,{{0,uint64_t(limit)+1}},1<<20,[&](size_t,uint64_t,std::string b){out+=b;}))return {tuf::Fetch::Missing,{}};}
        catch(const std::exception& e){throw lost(e);}
        return {tuf::Fetch::Ok,std::move(out)};
    }
    std::string readRange(const std::string& path,uint64_t at,uint64_t length)override{
        std::string out;
        readRanges(path,{{at,length}},length,[&](uint64_t,std::string b){out+=b;});
        return out;
    }
    void readRanges(const std::string& path,const std::vector<Range>& ranges,uint64_t piece,const std::function<void(uint64_t,std::string)>& got)override{
        std::vector<crane::ShareGuest::Range> want;
        for(auto& r:ranges)want.push_back({r.offset,r.length,{}});
        bool found=false,theirs=false;
        try{found=guest.read("targets/"+path,want,piece,[&](size_t i,uint64_t at,std::string b){theirs=true;got(ranges[i].offset+at,std::move(b));theirs=false;});}
        catch(const std::exception& e){if(theirs)throw;throw lost(e);}
        if(!found)throw tuf::Error(tuf::Err::Transport,"The other computer no longer has this version. Check the code again.");
    }
};
// Opened once for the review and handed to the first command that opens the same place.
static std::unique_ptr<SharedRepository> arrived;
static std::string arrivedCode;
static std::unique_ptr<release::Remote> openShared(const std::string& code){
    if(arrived&&arrivedCode==code)return std::move(arrived);
    return std::make_unique<SharedRepository>(code);
}

// Something only the computer at the other end can be blamed for: another one that shares the package may do better.
struct Suspect:std::runtime_error{using runtime_error::runtime_error;};
static void trust(bool ok,const char* why){if(!ok)throw Suspect(why);}

// A copy of one installed release that can be handed on: the publisher's signed listings, the release's own small files
// and the download, laid out as the publisher's repository is. Making one is done by being a newcomer who trusts nothing
// but the publisher's root, and writing down every file that newcomer reads. Opened without a source, the newcomer reads
// what was kept, which proves that a stranger can install from it and that nothing in it differs from what was signed.
struct Kept {
    struct Files final:release::Remote {
        fs::path dir,cache;release::DirSource listings;release::DirTargets blobs;tuf::Source* metadata=nullptr;release::TargetSource* targets=nullptr;
        explicit Files(const fs::path& d):dir(d),listings(d/"metadata"),blobs(d/"targets"){}
        static void write(const fs::path& p,const std::string& bytes){
            fs::create_directories(p.parent_path());
            std::ofstream out(p,std::ios::binary|std::ios::trunc);out.write(bytes.data(),std::streamsize(bytes.size()));out.flush();
            check(bool(out),"Cannot keep a copy to share. Is the disk full?");
        }
        // The listings this computer just checked are still in its trust store. Only the older roots have to be fetched.
        std::string known(const std::string& name) const {
            auto dot=name.find('.');
            auto file=name=="timestamp.json"?name:name.ends_with(".json")&&dot+1<name.size()-4?name.substr(dot+1):std::string();
            if(file.empty()||file=="root.json"||cache.empty())return {};
            try{
                auto bytes=read(cache/file,64u<<20);
                if(file==name||std::to_string(json::parse(bytes).at("signed").at("version").get<int64_t>())==name.substr(0,dot))return bytes;
            }catch(const std::exception&){}
            return {};
        }
        tuf::Fetch fetch(const std::string& name,size_t limit)override{
            if(!metadata)return listings.fetch(name,limit);
            tuf::Fetch f{tuf::Fetch::Ok,known(name)};
            if(f.bytes.empty())f=metadata->fetch(name,limit);
            if(f.status==tuf::Fetch::Ok&&f.bytes.size()<=limit&&name.find_first_of("/\\:")==name.npos)write(dir/"metadata"/fs::u8path(name),f.bytes);
            return f;
        }
        std::string readRange(const std::string& path,uint64_t at,uint64_t length)override{
            if(!targets)return blobs.readRange(path,at,length);
            auto bytes=targets->readRange(path,at,length);
            check(at==0&&tuf::validLogicalPath(path),"Unexpected read");write(dir/"targets"/fs::u8path(path),bytes);
            return bytes;
        }
    } files;
    struct Trust{fs::path dir;~Trust(){std::error_code e;fs::remove_all(dir,e);}} trust;   // after the repository that uses it
    std::unique_ptr<tuf::Repository> repo;
    packages::BranchPointer pointer;
    release::Resolved found;
    static constexpr const char* Newcomer="check";
    Kept(const fs::path& dir,const std::string& root,const std::string& package,const std::string& branch,Opened* from=nullptr,const fs::path& cache={})
        :files(dir),trust{dir/Newcomer}{
        std::error_code e;fs::remove_all(trust.dir,e);
        if(from){files.metadata=&from->metadata;files.targets=&from->targets;files.cache=cache;Files::write(dir/"metadata"/"1.root.json",root);}
        repo=release::openRepository({release::Domain::Test,trust.dir,{root},{}},files);
        auto session=repo->refresh();
        release::ReleaseReader reader(*repo,files,release::detectHost());
        pointer=packages::readPointer(*repo,session,files,package,branch);
        check(token(pointer.version),"The publisher has withdrawn this version");
        packages::reviewRelease(*repo,session,reader,files,package,pointer.version);
        found=reader.resolve(session,studio::releasePath(package,pointer.version,"manifest.json"));
        check(tuf::validLogicalPath(found.build.path),"Unsafe file name");
    }
    fs::path archive() const {return files.dir/"targets"/fs::u8path(found.build.path);}
    bool complete() const {
        std::error_code e;
        if(!fs::is_regular_file(archive(),e))return false;
        try{repo->verify(found.build,archive());return true;}catch(const tuf::Error&){return false;}
    }
    // Packing the installed files again gives the very same download when Crane packed it in the first place.
    bool rebuild(const packages::PackageStore& apps,const packages::PackageId& k){
        auto r=apps.receipt(k);
        if(!r||r->version!=pointer.version)return false;
        std::error_code e;
        try{
            fs::create_directories(archive().parent_path());
            auto folder=apps.versionDir(k,r->version);
            if(packages::formatOf(found.artifact.file)!=packages::Format::Single)studio::packZip(folder,archive());
            else if(r->files.size()==1)fs::copy_file(folder/fs::u8path(r->files.begin()->first),archive(),fs::copy_options::overwrite_existing);
            if(complete())return true;
        }catch(const std::exception&){}
        fs::remove(archive(),e);
        return false;
    }
};

struct Packages final:module::Feature {
    struct Cleanup{~Cleanup(){arrived.reset();crane::shareCleanup();}} cleanup;   // first in, last out: after every thread below
    fs::path home=module::featureHome;
    // ---- package codes: what this computer shares, in <home>/studio/shares.json as {"<package>/<branch>": "<code>"} ----
    fs::path sharesFile() const {return home/"studio"/"shares.json";}
    fs::path repository() const {return home/"studio"/"repository";}
    json shares() const {
        try{auto j=json::parse(read(sharesFile(),1<<20));if(j.is_object())return j;}catch(const std::exception&){}
        return json::object();
    }
    // ---- installed packages that are shared on under the code they came with. Each has a folder in <home>/reshare, and
    // index.json there says {"<key>": {code, package, branch, revision, folder, archive, on}} ----
    // The small signed files are kept for everything installed with a code, so sharing can start even when nobody else is
    // there any more. The download itself, which takes the space, is kept only while it is shared.
    fs::path reshareHome() const {return home/"reshare";}
    static std::string reshareKey(const std::string& root,const packages::PackageId& k){
        return tuf::sha256Hex(json::array({root,k.publisher,k.package,k.slot}).dump()).substr(0,24);
    }
    json reshares() const {
        try{auto j=json::parse(read(reshareHome()/"index.json",4u<<20));if(j.is_object())return j;}catch(const std::exception&){}
        return json::object();
    }
    void saveReshares(const json& all) const {
        save(reshareHome()/"index.json",all);
        std::set<std::string> used;for(auto& e:all)used.insert(e.value("folder",""));
        std::error_code e;
        for(auto& d:fs::directory_iterator(reshareHome(),e))                  // copies that were replaced or are no longer wanted
            if(!d.is_symlink()&&d.is_directory()&&!used.contains(d.path().filename().string())){std::error_code busy;fs::remove_all(d.path(),busy);}
    }
    fs::path newReshareFolder(const std::string& key) const {
        unsigned char r[4];randombytes_buf(r,sizeof r);return reshareHome()/(key.substr(0,12)+"-"+tuf::toHex(r,sizeof r));
    }
    static json reshareEntry(const std::string& code,const packages::PackageId& k,const Kept& kept,bool on){
        return {{"code",code},{"package",k.package},{"branch",k.slot},{"revision",kept.pointer.revision},{"folder",kept.files.dir.filename().string()},
                {"archive",kept.found.build.path},{"on",on}};
    }
    fs::path trustFor(const std::string& where) const {   // what one package's sharers have doesn't say how new another's must be
        return isCode(where)?home/"trust"/("code-"+tuf::sha256Hex(where).substr(0,16)):home/"trust";
    }
    static fs::path trustStore(const fs::path& trust,const std::string& root){return trust/"test"/root.substr(0,16);}
    // After an installation: keeps what sharing needs, and carries on sharing with the new version.
    void keepCopy(Opened& src,const packages::PackageStore& apps,const packages::PackageId& k,const fs::path& dir,bool on){
        std::optional<Kept> kept;
        kept.emplace(dir,src.anchor.rootBytes,k.package,k.slot,&src,trustStore(trustFor(src.location),src.root));
        if(on)check(kept->complete()||kept->rebuild(apps,k),"The download could not be kept");
        auto entry=reshareEntry(src.location.substr(6),k,*kept,on);kept.reset();
        auto all=reshares();all[reshareKey(src.root,k)]=entry;saveReshares(all);
    }
    // Starts sharing something installed earlier: from what was kept and the installed files when they still are what was
    // signed, else with the help of whoever shares it now.
    json reshare(const packages::PackageStore& apps,const std::string& root,const packages::PackageId& k){
        auto source=json::parse(read(apps.slotPath(k)/"source.json",1<<20));
        auto where=source.at("location").get<std::string>(),rootText=std::string();
        check(isCode(where),"Only packages installed with a package code can be shared on. For this one, share where you got it");
        auto code=where.substr(6),key=reshareKey(root,k);
        auto all=reshares();
        auto folder=all.contains(key)?all[key].value("folder",std::string()):std::string();
        std::string problem;
        if(token(folder))try{
            auto dir=reshareHome()/folder;
            rootText=read(dir/"metadata"/"1.root.json",512000);
            check(tuf::identityOf({rootText})==root,"Unexpected publisher");
            std::optional<Kept> kept;kept.emplace(dir,rootText,k.package,k.slot);
            if(kept->complete()||kept->rebuild(apps,k)){
                auto entry=reshareEntry(code,k,*kept,true);kept.reset();
                all[key]=entry;saveReshares(all);
                return {{"shared",k.package},{"code",code}};
            }
        }catch(const std::exception&){}
        auto anchor=source.at("root").dump();
        check(tuf::identityOf({anchor})==root,"Unexpected publisher");
        Opened src(where,tuf::Anchor{anchor},trustFor(where));
        auto dir=newReshareFolder(key);
        struct Undo{fs::path dir;bool done=false;~Undo(){std::error_code e;if(!done)fs::remove_all(dir,e);}} undo{dir};
        std::optional<Kept> kept;
        kept.emplace(dir,anchor,k.package,k.slot,&src,trustStore(trustFor(where),root));
        if(!kept->rebuild(apps,k)){
            release::reportTotal(uint64_t(kept->found.build.length));
            release::reportLog("Downloading a copy of "+k.package+" to share");
            release::Stager stager(*kept->repo,src.targets,home/"staging"/root);
            auto staged=stager.stage(kept->found.build);
            fs::create_directories(kept->archive().parent_path());
            fs::rename(staged.file,kept->archive());
            stager.discard(kept->found.build);
            trust(kept->complete(),"The download differs from what the publisher signed");
        }
        auto entry=reshareEntry(code,k,*kept,true);kept.reset();undo.done=true;
        all[key]=entry;saveReshares(all);
        return {{"shared",k.package},{"code",code}};
    }
    void dropReshare(const std::string& root,const packages::PackageId& k,bool forget){
        auto all=reshares();auto key=reshareKey(root,k);
        if(!all.contains(key))return;
        auto e=all[key];
        if(forget)all.erase(key);else all[key]["on"]=false;
        saveReshares(all);
        auto folder=e.value("folder",std::string()),archive=e.value("archive",std::string());
        std::error_code gone;
        if(!forget&&token(folder)&&tuf::validLogicalPath(archive))fs::remove(reshareHome()/folder/"targets"/fs::u8path(archive),gone);
    }

    // Everything this computer shares: what it published, then what it passes on.
    std::vector<crane::ShareHost::Item> shareItems() const {
        std::vector<crane::ShareHost::Item> out;
        std::set<std::string> mine;
        auto all=shares();
        for(auto& [key,code]:all.items()){
            auto cut=key.rfind('/');
            if(cut==key.npos||!code.is_string())continue;
            auto package=key.substr(0,cut),branch=key.substr(cut+1);
            if(!token(package)||!token(branch))continue;
            uint64_t revision=1;
            try{revision=json::parse(read(repository()/"targets"/package/"branches"/(branch+".json"),1<<20)).at("revision").get<uint64_t>();}catch(const std::exception&){}
            mine.insert(code.get<std::string>());
            shareItem(out,code,package,branch,revision,repository());
        }
        for(auto& e:reshares())try{
            auto code=e.at("code").get<std::string>(),package=e.at("package").get<std::string>(),branch=e.at("branch").get<std::string>(),folder=e.at("folder").get<std::string>();
            if(e.at("on")==true&&!mine.contains(code)&&token(package)&&token(branch)&&token(folder))
                shareItem(out,code,package,branch,e.at("revision").get<uint64_t>(),reshareHome()/folder);
        }catch(const std::exception&){}
        return out;
    }
    // Only this package's files and the signed listings can be read, whatever is asked for.
    static void shareItem(std::vector<crane::ShareHost::Item>& out,const std::string& code,const std::string& package,const std::string& branch,uint64_t revision,const fs::path& from){
        if(crane::cleanPackageCode(code)!=code)return;
        out.push_back({code,{{"package",package},{"branch",branch}},[repo=from,package](const std::string& path,uint64_t at,uint64_t n)->std::optional<std::string>{
                fs::path file;
                if(path.starts_with("metadata/")){
                    auto name=path.substr(9);
                    if(!name.ends_with(".json")||name.find_first_of("/\\:")!=name.npos||name.find("..")!=name.npos)return std::nullopt;
                    file=repo/"metadata"/fs::u8path(name);
                }else if(path.starts_with("targets/"+package+"/")&&tuf::validLogicalPath(path.substr(8)))file=repo/"targets"/fs::u8path(path.substr(8));
                else return std::nullopt;
                std::error_code e;
                if(!fs::is_regular_file(fs::symlink_status(file,e)))return std::nullopt;
                std::ifstream in(file,std::ios::binary);
                if(!in)return std::nullopt;
                in.seekg(0,std::ios::end);auto size=uint64_t(in.tellg());
                if(at>=size)return std::string();
                in.seekg(std::streamoff(at));
                std::string bytes(size_t(std::min(n,size-at)),'\0');
                in.read(bytes.data(),std::streamsize(bytes.size()));
                check(uint64_t(in.gcount())==bytes.size(),"Cannot read a shared file");
                return bytes;
            },std::max<uint64_t>(1,revision)});
    }
    static std::string signature(const std::vector<crane::ShareHost::Item>& items,const json& reshared){
        std::string s=reshared.dump();for(auto& i:items)s+="\n"+i.code+" "+std::to_string(i.revision);return s;
    }
    std::unique_ptr<crane::ShareHost> sharing;
    std::string sharedAs;
    // Follows the two lists, which any command may have changed, and new versions of what is shared.
    void share(){
        auto items=shareItems();
        if(items.empty()){sharing.reset();sharedAs.clear();return;}
        auto now=signature(items,reshares());
        if(sharing&&now==sharedAs)return;
        sharedAs=now;
        if(!sharing)sharing=std::make_unique<crane::ShareHost>();
        sharing->set(std::move(items));
    }
    // Runs a command, and when it reads through a package code and the computer that answered turns out to have something
    // wrong, old or unfinished, runs it again with the next one that shares the same code.
    json attempt(const Args& a){
        std::string code;
        if(a.size()>1)code=crane::cleanPackageCode(a[0]=="review-code"?a[1]:isCode(a[1])?a[1].substr(6):"");
        if(code.empty())return execute(a);
        crane::ShareGuest::forgive(code);
        std::exception_ptr first;
        auto told=[&]{
            try{std::rethrow_exception(first?first:std::current_exception());}
            catch(const tuf::Error& e){
                if(e.code==tuf::Err::BadVersion&&(a[0]!="install"||first))throw std::runtime_error("The people sharing this package right now have an older copy than one you've already seen. Try again when its publisher has Crane open");
                if(e.code==tuf::Err::Expired)throw std::runtime_error("The signatures on this package have run out. Its publisher has to publish again before anyone can install it");
                throw;
            }
        };
        for(;;)try{return execute(a);}
        catch(const tuf::Error& e){
            if(e.code==tuf::Err::Storage||e.code==tuf::Err::Unsupported||e.code==tuf::Err::Budget||!crane::ShareGuest::refuse(code))told();
            if(!first)first=std::current_exception();
        }
        catch(const Suspect&){if(!crane::ShareGuest::refuse(code))told();if(!first)first=std::current_exception();}
        catch(const crane::ShareGuest::NobodyElse&){told();}
    }
    // Installs and update downloads are jobs: their bytes and steps go to the window's progress (or, from the
    // command line, a local one) and to <feature home>/logs/packages.log.
    json run(const Args& a)override{
        check(!a.empty(),"Choose a command");
        auto cmd=a[0];
        if(cmd=="share-serve"){   // shares without a window, for this many seconds. The window does it by itself
            check(a.size()>1,"For how many seconds?");
            auto until=std::chrono::steady_clock::now()+std::chrono::seconds(std::stoi(a[1]));
            crane::ShareHost host;std::string as;
            while(std::chrono::steady_clock::now()<until){
                auto items=shareItems();
                if(auto now=signature(items,reshares());now!=as){as=now;host.set(std::move(items));}
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            return {{"served",true}};
        }
        Lease lease(home,"packages");
        if(cmd!="install"&&cmd!="activate"&&cmd!="updates"&&cmd!="refresh-subscriptions"&&cmd!="reshare"&&cmd!="repair")return attempt(a);
        auto what=cmd=="install"&&a.size()>3?"Installing "+a[3]:cmd=="activate"&&a.size()>3?"Applying the update to "+a[3]:
                  cmd=="repair"&&a.size()>3?"Fixing "+a[3]:cmd=="reshare"&&a.size()>3?"Getting "+a[3]+" ready to share":
                  std::string("Checking subscriptions");
        release::Progress local;
        auto* p=release::current?release::current:&local;
        p->begin(what,home/"logs"/"packages.log");
        release::Reporting reporting(p);
        try{auto r=attempt(a);p->end("Finished");return r;}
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
    // Where an installed package came from: {"location", "root"}, or null when that wasn't kept.
    static json sourceOf(const packages::PackageStore& apps,const packages::PackageId& k){
        try{auto j=json::parse(read(apps.slotPath(k)/"source.json",1<<20));if(j.at("location").is_string()&&j.at("root").is_object())return j;}catch(const std::exception&){}
        return nullptr;
    }
    // The root to check it against, as the file other commands ask for.
    fs::path anchorOf(const json& source,const std::string& root) const {
        auto text=source.at("root").dump();check(tuf::identityOf({text})==root,"Unexpected publisher");
        auto file=home/"codes"/(root+".root.json");save(file,source.at("root"));return file;
    }
    static json namesOf(const std::vector<std::string>& all){json out=json::array();for(size_t i=0;i<all.size()&&i<200;++i)out.push_back(all[i]);return out;}
    json execute(const Args& a){
        Params p{a};
        auto cmd=a[0];
        if(cmd=="refresh-subscriptions"){
            json reports=json::array();
            auto sources=home/"sources";
            if(fs::exists(sources))for(auto& d:fs::directory_iterator(sources)){
                if(d.is_symlink()||!d.is_directory())continue;
                auto root=d.path().filename().string();
                try{
                    auto anchor=d.path()/"root.json";
                    check(tuf::identityOf({read(anchor)})==root,"Pinned root changed");
                    packages::PackageStore apps(home/"apps"/root);
                    // Each from where it was installed from: two packages of one publisher can have different codes.
                    auto followed=packages::Library(home/"subscriptions"/(root+".json")).list();
                    for(auto& s:followed)if(s.policy!="pin")try{
                        auto source=sourceOf(apps,{s.publisher,s.package,s.branch});
                        if(source.is_null())source=json::parse(read(d.path()/"source.json"));
                        for(auto row:attempt({"updates",source.at("location"),utf8(anchor),s.package,s.branch})){row["root"]=root;reports.push_back(row);}
                    }catch(const std::exception& e){reports.push_back({{"package",s.package},{"error",e.what()}});}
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
            json entries=json::array(),kept=reshares();
            std::set<std::string> mine;for(auto& c:shares())if(c.is_string())mine.insert(c.get<std::string>());
            if(fs::exists(home/"apps"))for(auto& root:fs::directory_iterator(home/"apps")){
                if(!root.is_directory()||root.is_symlink())continue;
                packages::PackageStore apps(root.path());
                std::vector<packages::Subscription> followed;
                try{followed=packages::Library(home/"subscriptions"/(root.path().filename().string()+".json")).list();}catch(const std::exception&){}
                for(auto& k:apps.installed())if(auto r=apps.receipt(k)){
                    json page=nullptr;
                    try{
                        auto saved=json::parse(read(apps.slotPath(k)/"page.json",1<<20));
                        if(saved.at("version")==r->version&&saved.at("digest")==r->digest)page=saved.at("page");
                    }catch(const std::exception&){} // local applications still work without the optional page
                    json source=nullptr;
                    try{source=json::parse(read(apps.slotPath(k)/"source.json",1<<20));}catch(const std::exception&){}
                    // Installed with somebody's code: this computer can pass it on under the same one.
                    json reshared=nullptr;
                    if(auto from=source.is_object()?source.value("location",std::string()):std::string();isCode(from)&&!mine.contains(from.substr(6))){
                        auto key=reshareKey(root.path().filename().string(),k);
                        reshared={{"code",from.substr(6)},{"on",kept.contains(key)&&kept[key].value("on",false)}};
                    }
                    std::string policy="off";
                    for(auto& s:followed)if(s.publisher==k.publisher&&s.package==k.package&&s.branch==k.slot)policy=s.policy;
                    entries.push_back({{"policy",policy},{"reshare",reshared},{"source",source},{"folder",utf8(apps.versionDir(k,r->version))},{"kind",r->kind},{"shortcuts",shortcuts::kept(apps.slotPath(k))},{"root",root.path().filename().string()},{"publisher",k.publisher},{"package",k.package},{"branch",k.slot},{"version",r->version},{"launch",r->launch},{"page",page},{"pending",bool(apps.pending(k))}});
                }
            }
            return entries;
        }
        if(cmd=="shares")return shares();
        if(cmd=="share"||cmd=="unshare"){
            auto package=p.id(1),branch=p.id(2),key=package+"/"+branch;
            auto all=shares();
            if(cmd=="unshare"){all.erase(key);save(sharesFile(),all);return {{"stopped",package}};}
            bool have=false;
            for(auto& x:execute({"published"}))have|=x["package"]==package&&x["branch"]==branch;
            check(have,"Publish "+package+" on this computer with Studio first. Only its publisher can share it with a code");
            auto root=read(repository()/"metadata"/"1.root.json");
            if(!all.contains(key)){all[key]=crane::newPackageCode(tuf::identityOf({root}),key);save(sharesFile(),all);}
            return {{"code",all[key]},{"package",package},{"branch",branch},{"root",json::parse(root)}};
        }
        if(cmd=="review-code"){
            auto code=crane::cleanPackageCode(p.arg(1));
            check(!code.empty(),"Check the package code. It starts with pkg- and has 32 more characters");
            auto source=std::make_unique<SharedRepository>(code);
            auto about=source->guest.details();
            auto package=about.value("package",""),branch=about.value("branch","");
            trust(token(package)&&token(branch),"The other computer sent an invalid package name");
            auto root=source->fetch("1.root.json",512000);
            trust(root.status==tuf::Fetch::Ok,"The other computer has no signed package behind this code");
            auto identity=tuf::identityOf({root.bytes});
            trust(crane::codeMatches(code,identity,package+"/"+branch),"This package is not signed by the person who made the code, so it was refused");
            auto anchor=home/"codes"/(identity+".root.json");
            save(anchor,json::parse(root.bytes));
            arrived=std::move(source);arrivedCode=code;
            struct Drop{~Drop(){arrived.reset();}}drop;
            auto r=execute({"review","crane:"+code,utf8(anchor),package,branch});
            r["location"]="crane:"+code;r["anchor"]=utf8(anchor);
            return r;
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
        if(cmd=="launch"||cmd=="verify"||cmd=="uninstall"||cmd=="activate"||cmd=="shortcuts"||cmd=="reshare"||cmd=="unreshare"||cmd=="newest"||cmd=="follow"||cmd=="repair"){
            packages::PackageStore apps(home/"apps"/p.id(1));
            packages::PackageId k{p.id(2),p.id(3),p.id(4)};
            if(cmd=="verify"){
                auto d=apps.inspect(k);
                std::string names;for(size_t i=0;i<d.programs.size()&&i<5;++i)names+=(i?", ":"")+d.programs[i];
                check(d.programs.empty(),"These program files are not what the publisher signed: "+names+(d.programs.size()>5?" and more":"")+". Fix the installation to put them right");
                return {{"verified",true},{"changed",namesOf(d.changed)},{"missing",namesOf(d.missing)},{"added",namesOf(d.added)}};
            }
            if(cmd=="newest"){
                auto source=sourceOf(apps,k);check(source.is_object(),"Crane doesn't know where this came from. Install it again to get updates");
                auto anchor=utf8(anchorOf(source,p.id(1)));auto where=source.at("location").get<std::string>();
                auto r=attempt({"review",where,anchor,k.package,k.slot});r["location"]=where;r["anchor"]=anchor;
                return r;
            }
            if(cmd=="follow"){
                auto policy=p.arg(5);check(policy=="off"||policy=="notify"||policy=="auto"||policy=="pin","Choose off, notify, auto or pin");
                packages::Library library(home/"subscriptions"/(p.id(1)+".json"));
                if(policy=="off"){library.unsubscribe(k.publisher,k.package,k.slot);return {{"policy",policy}};}
                auto r=apps.receipt(k);check(bool(r),"Install it first");
                auto source=sourceOf(apps,k);check(source.is_object(),"Crane doesn't know where this came from. Install it again to get updates");
                check(tuf::identityOf({source.at("root").dump()})==p.id(1),"Unexpected publisher");
                save(home/"sources"/p.id(1)/"root.json",source.at("root"));save(home/"sources"/p.id(1)/"source.json",{{"location",source.at("location")}});
                library.subscribe({k.publisher,k.package,k.slot,policy,policy=="pin"?r->version:"",0});
                return {{"policy",policy}};
            }
            if(cmd=="repair"){
                bool all=a.size()>5&&a[5]=="everything";
                check(a.size()<6||a[5].empty()||all,"The only option is everything");
                auto r=apps.receipt(k);check(bool(r),"Install it first");
                check(apps.liveLeases(k)==0,"Close the application first");
                auto d=apps.inspect(k);
                if(d.programs.empty()&&d.missing.empty()&&(!all||d.none()))
                    return {{"restored",json::array()},{"kept",namesOf(d.changed)},{"added",namesOf(d.added)},{"set_aside",json::array()}};
                // A copy kept for sharing saves the download.
                if(auto e=reshares().value(reshareKey(p.id(1),k),json::object());token(e.value("folder","")))try{
                    auto dir=reshareHome()/e["folder"].get<std::string>();
                    auto rootText=read(dir/"metadata"/"1.root.json",512000);
                    check(tuf::identityOf({rootText})==p.id(1),"Unexpected publisher");
                    Kept kept(dir,rootText,k.package,k.slot);
                    if(kept.pointer.version==r->version&&kept.complete()){
                        auto session=kept.repo->refresh();release::ReleaseReader reader(*kept.repo,kept.files,release::detectHost());
                        return repaired(packages::repairRelease(apps,*kept.repo,session,reader,kept.files,k,home/"staging"/p.id(1),all));
                    }
                }catch(const tuf::Error& x){if(x.code==tuf::Err::Storage)throw;}
                 catch(const std::runtime_error&){}
                auto source=sourceOf(apps,k);check(source.is_object(),"Crane doesn't know where this came from. Remove it and install it again");
                return attempt({"repair-from",source.at("location"),utf8(anchorOf(source,p.id(1))),k.publisher,k.package,k.slot,all?"everything":""});
            }
            if(cmd=="reshare"){check(bool(apps.receipt(k)),"Install it first");return reshare(apps,p.id(1),k);}
            if(cmd=="unreshare"){dropReshare(p.id(1),k,false);return {{"stopped",k.package}};}
            if(cmd=="uninstall"){
                check(p.arg(5)=="--confirm","Confirm removal");
                check(apps.liveLeases(k)==0,"Close the application before removing it");
                try{shortcuts::clear(apps,k);}catch(const std::exception& e){release::reportLog(std::string("A shortcut could not be removed: ")+e.what());}
                apps.uninstall(k);dropReshare(p.id(1),k,true);return {{"removed",k.package}};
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
                return attempt({"install",pending.at("location"),utf8(anchor),k.package,k.slot,pending.at("approval"),"",
                                pending.value("shortcuts",shortcuts::text(shortcuts::kept(apps.slotPath(k))))});
            }
            packages::Launcher start(apps);
            auto proc=start.start({k,a.size()>5?a[5]:"",packages::Origin::Local});
            proc.lease.detach();
            return {{"pid",proc.pid}};
        }
        check(cmd=="updates"||cmd=="review"||cmd=="subscribe"||cmd=="install"||cmd=="repair-from","Unknown package command");
        Opened src(p.arg(1),p.file(2),trustFor(p.arg(1)));
        auto& root=src.root;
        packages::PackageStore apps(home/"apps"/root);
        packages::Library library(home/"subscriptions"/(root+".json"));
        if(cmd=="repair-from")
            return repaired(packages::repairRelease(apps,*src.repo,src.session,src.reader,src.targets,{p.id(3),p.id(4),p.id(5)},home/"staging"/root,a.size()>6&&a[6]=="everything"));
        if(cmd=="updates"){
            json updates=json::array();
            for(auto& u:library.updates(*src.repo,src.session,src.targets,apps,a.size()>4?p.id(3):"",a.size()>4?p.id(4):"")){
                bool automatic=u.subscription.policy=="auto";
                if(automatic)packages::downloadUpdate(u,*src.repo,src.session,src.reader,src.targets,home/"staging"/root);
                updates.push_back({{"package",u.subscription.package},{"branch",u.subscription.branch},{"publisher",u.subscription.publisher},{"version",u.available},{"downloaded",automatic}});
            }
            return updates;
        }
        auto package=p.id(3),branch=p.id(4);
        auto ptr=packages::readPointer(*src.repo,src.session,src.targets,package,branch);
        trust(token(ptr.version),"Branch has no available version");
        auto r=packages::reviewRelease(*src.repo,src.session,src.reader,src.targets,package,ptr.version);
        check(token(r.publisher),"Invalid publisher");
        auto path=studio::releasePath(package,ptr.version,"lock.json");
        auto hit=src.repo->lookup(src.session,path);
        check(hit.found&&hit.descriptor.length<=int64_t(studio::MaxLock),"Missing release lock");
        auto data=src.targets.readRange(path,0,hit.descriptor.length);
        tuf::Repository::verifyBytes(hit.descriptor,data);
        auto lock=json::parse(data);
        packages::PackageId target{r.publisher,package,branch};
        trust(studio::lockIsIntact(lock)&&lock.at("digest")==ptr.release,"Branch and lock disagree");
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
        trust(p.arg(5)==digest,"Review changed. Review this branch again.");
        auto origin=src.remote?src.location:utf8(src.directory);
        if(cmd=="subscribe"){
            auto policy=a.size()>6?p.id(6):"notify";
            {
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
        auto key=reshareKey(root,target);
        bool passOn=isCode(origin)&&((a.size()>8&&a[8]=="share")||reshares().value(key,json::object()).value("on",false));
        auto copy=newReshareFolder(key);
        auto result=packages::installRelease(apps,*src.repo,src.session,src.reader,src.targets,package,branch,ptr.version,home/"staging"/root,false,r.digest,
                                             chosen,passOn?copy/"targets":fs::path());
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
        std::string shareProblem;
        if(isCode(origin))try{
            keepCopy(src,apps,installed,copy,passOn);
            if(passOn)release::reportLog("Sharing "+package+" "+ptr.version+" with the code it came with");
        }catch(const std::exception& e){
            std::error_code gone;fs::remove_all(copy,gone);
            if(passOn){shareProblem=e.what();release::reportLog("Installed, but it can't be shared on: "+shareProblem);}
        }
        // Shortcuts are extra: a problem with one never undoes the installation.
        std::string shortcutProblem;
        if(result==packages::Activation::Active&&r.kind=="portable"&&shortcuts::supported())try{
            auto want=a.size()>7?shortcuts::parse(a[7]):shortcuts::kept(slot);
            if(!want.empty()||fs::exists(slot/"shortcuts.json"))shortcuts::apply(apps,installed,shortcutTarget(apps,installed),want);
            for(auto& w:want)release::reportLog(w=="desktop"?"Added the desktop shortcut":"Added the Start menu shortcut");
        }catch(const std::exception& e){shortcutProblem=e.what();release::reportLog("Installed, but without a shortcut: "+shortcutProblem);}
        return {{"shortcut_problem",shortcutProblem},{"share_problem",shareProblem},{"status",result==packages::Activation::Active?"Installed":"Waiting for application exit"},{"version",ptr.version}};
    }

    static json repaired(const packages::RepairReport& r){
        return {{"restored",namesOf(r.restored)},{"kept",namesOf(r.keptModified)},{"added",json::array()},{"set_aside",namesOf(r.setAside)}};
    }

    // The library window.
    release::Progress progress;   // declared before the runner, which may still be reporting to it as it closes
    module::Runner runner;
    Packages(){runner.progress=&progress;openCode=openShared;}
    static constexpr const char* PassOnNote="Others with the code can then get it from here while Crane is open, even when the publisher is offline. "
        "Every copy is checked against the publisher's signature. It uses your upload, keeps the download on your disk, and the people who get it from you can see this computer's internet address.";
    char codeText[64]{};
    std::string stopping,copied;                    // the package whose sharing is about to end; the code just copied
    json codes=json::object();                      // shares.json, reread now and then
    std::chrono::steady_clock::time_point nextShare{};
    bool open=false,listed=false;
    json apps,review,published=json::array();
    char installFolder[1024]{};
    bool passOn=false;                              // share what is about to be installed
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
        // Sharing runs for as long as Crane does, whichever tab is open.
        if(auto t=std::chrono::steady_clock::now();t>=nextShare){
            nextShare=t+std::chrono::seconds(1);codes=shares();
            try{share();}catch(const std::exception& e){runner.status=e.what();}
        }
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
            else if(cmd=="share"||cmd=="unshare"){nextShare={};runner.status.clear();}
            else if(cmd=="newest"&&result.value("version","")==result.value("installed_version","")){
                offers.erase(offerKey);runner.status="You have the newest version, "+result.value("version","")+".";
            }
            else if(cmd=="review"||cmd=="review-code"||cmd=="newest"){
                review=result;passOn=false;
                if(cmd=="newest"){runner.status="Version "+result.value("version","")+" is available. Look it over, then press Update.";closing=!details.empty();}
                if(cmd!="review"){
                    auto put=[&](char* to,size_t n,const char* k){snprintf(to,n,"%s",result.at(k).get<std::string>().c_str());};
                    put(repo,sizeof repo,"location");put(anchor,sizeof anchor,"anchor");put(pkg,sizeof pkg,"package");put(branch,sizeof branch,"branch");
                }
                snprintf(installFolder,sizeof installFolder,"%s",result.value("install_folder",std::string()).c_str());
            }
            else{
                runner.status=cmd=="install"||cmd=="activate"?module::installedText(result):cmd=="refresh-subscriptions"?"Subscriptions checked.":
                    cmd=="reshare"?"Shared. Others can now get it from this computer with the same code.":cmd=="unreshare"?"No longer shared from this computer.":"Done.";
                if(auto why=result.is_object()?result.value("share_problem",std::string()):std::string();!why.empty())runner.status+=" It couldn't be shared on: "+why;
                if(cmd=="verify")runner.status=verifiedText(result);
                if(cmd=="repair")runner.status=repairedText(result);
                if(cmd=="follow"){listed=false;runner.status=result.value("policy","")=="auto"||result.value("policy","")=="notify"?"Saved. Checking for updates now.":"Saved.";if(runner.status!="Saved.")nextRefresh=0;}
                if(cmd=="refresh-subscriptions"){
                    offers=json::object();std::string trouble;
                    for(auto& row:result){
                        if(row.contains("version"))offers[row.value("root","")+"/"+row.value("package","")+"/"+row.value("branch","")]=row["version"];
                        else if(row.contains("error"))trouble+=(trouble.empty()?" ":", ")+row.value("package",std::string("a package"));
                    }
                    if(!trouble.empty())runner.status="Checked. These couldn't be reached right now:"+trouble+".";
                }
                if(cmd=="install")offers.erase(offerKey);
                if(cmd=="install"||cmd=="uninstall"||cmd=="activate"||cmd=="shortcuts"||cmd=="reshare"||cmd=="unreshare"){listed=mineListed=false;if(cmd!="reshare"&&cmd!="unreshare")review=nullptr;}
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
    // ---- "More...": everything about one installed package that isn't launching or removing it ----
    Args details;                                   // {root, publisher, package, branch} of the one shown, or empty
    std::string offerKey;                           // the update being looked at, as in `offers`
    json offers=json::object();                     // "<root>/<package>/<branch>" -> the newer version found
    bool everything=false;
    static std::string names(const json& list){
        std::string out;size_t n=list.size();
        for(size_t i=0;i<n&&i<4;++i)out+=(i?", ":"")+list[i].get<std::string>();
        return n>4?out+" and "+std::to_string(n-4)+" more":out;
    }
    static std::string verifiedText(const json& r){
        std::string s="Verified. Every program file is exactly what the publisher signed.";
        if(auto& x=r["added"];!x.empty())s+="\nMade by the program itself: "+names(x)+".";
        if(auto& x=r["changed"];!x.empty())s+="\nChanged since it was installed, such as settings: "+names(x)+".";
        if(auto& x=r["missing"];!x.empty())s+="\nMissing: "+names(x)+". Fix installation puts that back.";
        return s;
    }
    static std::string repairedText(const json& r){
        if(r["restored"].empty()&&r["set_aside"].empty())return r["kept"].empty()&&r["added"].empty()?"Nothing needed fixing.":"Nothing needed fixing. Only the program's own settings or data files differ, and that's fine.";
        std::string s="Fixed.";
        if(!r["restored"].empty())s+=" Put back: "+names(r["restored"])+".";
        if(!r["set_aside"].empty())s+=" Moved away, because the publisher didn't sign them: "+names(r["set_aside"])+".";
        if(!r["kept"].empty())s+=" Left as they are: "+names(r["kept"])+".";
        return s;
    }
    static constexpr const char* DetailsPopup="###package details";
    bool detailsAsked=false,closing=false;
    void detailsWindow(){
        if(details.empty()||!apps.is_array())return;
        json* found=nullptr;
        for(auto& x:apps)if(x["root"]==details[0]&&x["publisher"]==details[1]&&x["package"]==details[2]&&x["branch"]==details[3])found=&x;
        if(!found)closing=true;
        if(!crane::stillOpen(DetailsPopup,detailsAsked)){details.clear();closing=false;return;}
        json none;auto& app=found?*found:none;
        float em=ui::GetFontSize();
        auto command=[&](const char* name,Args more={}){Args a={name};a.insert(a.end(),details.begin(),details.end());a.insert(a.end(),more.begin(),more.end());runner.send(std::move(a));};
        auto title=found?module::pageTitle(app["page"]):std::string();if(title.empty())title=details[2];
        bool shown=true;
        if(crane::beginPopup((title+DetailsPopup).c_str(),&shown,44)){
            if(closing)ui::CloseCurrentPopup();else{
            ui::TextDisabled("%s   %s   %s",details[2].c_str(),app.value("version","").c_str(),details[3].c_str());
            if(app["page"].is_object()&&ui::CollapsingHeader("About this package")){module::page(app["page"]);ui::TextDisabled("Publisher   %s",details[1].c_str());ui::TextDisabled("Signed with key   %.16s...",details[0].c_str());}
            ui::BeginDisabled(runner.busy());

            ui::SeparatorText("Updates");
            bool known=app["source"].is_object();
            if(!known)module::note("Crane doesn't know where this came from, so it can't look for updates. Installing it again fixes that.");
            ui::BeginDisabled(!known);
            auto policy=app.value("policy",std::string("off"));
            static constexpr std::pair<const char*,const char*> Choices[]={{"off","Only when I look"},{"notify","Tell me about new versions"},{"auto","Download new versions by themselves"},{"pin","Stay on this version"}};
            const char* now=Choices[0].second;for(auto& [id,label]:Choices)if(policy==id)now=label;
            ui::SetNextItemWidth(20*em);
            if(ui::BeginCombo("##updates",now)){
                for(auto& [id,label]:Choices)if(ui::Selectable(label,policy==id)&&policy!=id)command("follow",{id});
                ui::EndCombo();
            }
            offerKey=details[0]+"/"+details[2]+"/"+details[3];
            auto offer=offers.value(offerKey,std::string());
            ui::SameLine();if(ui::Button(offer.empty()?"Check now":("Get "+offer+"...").c_str()))command("newest");
            ui::EndDisabled();
            if(policy=="auto")module::note("Installing still waits for you.");

            if(app["reshare"].is_object()){
                ui::SeparatorText("Redistribution");
                bool on=app["reshare"]["on"];auto code=app["reshare"]["code"].get<std::string>();
                char text[64];snprintf(text,sizeof text,"%s",code.c_str());
                ui::SetNextItemWidth(26*em);ui::InputText("##code",text,sizeof text,ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
                ui::SameLine();if(ui::Button(copied==code?"Copied":"Copy")){ui::SetClipboardText(code.c_str());copied=code;}
                bool want=on;
                if(ui::Checkbox("Share it from this computer, with the same code",&want))command(want?"reshare":"unreshare");
                if(on){
                    auto s=sharing?sharing->status(code):crane::ShareHost::Status{};
                    if(s.guests)ui::Text("%d %s connected",s.guests,s.guests==1?"person":"people");
                    else module::note(s.ready?"Ready. Anyone with this code can get it from this computer while Crane is open.":s.trouble.empty()?"Connecting...":s.trouble);
                }else module::note(PassOnNote);
            }

            if(app.value("kind","")=="portable"&&shortcuts::supported()){
                ui::SeparatorText("Shortcuts");
                std::set<std::string> have;for(auto& x:app["shortcuts"])have.insert(x);
                bool changed=false;
                for(auto [which,label]:{std::pair{"desktop","Desktop"},{"applications",module::MenuName}}){
                    bool on=have.contains(which);
                    if(ui::Checkbox(label,&on)){changed=true;if(on)have.insert(which);else have.erase(which);}
                    if(std::string(which)=="desktop")ui::SameLine();
                }
                if(changed)command("shortcuts",{shortcuts::text(have)});
            }

            ui::SeparatorText("Installation");
            module::note(app.value("folder",std::string()));
            if(ui::Button("Open install folder"))openFolder(app.value("folder",std::string()));
            ui::SameLine();if(ui::Button("Verify"))command("verify");
            ui::SameLine();if(ui::Button("Fix installation")){if(everything)ui::OpenPopup("Reset to how it was installed?");else command("repair");}
            ui::Checkbox("Also reset settings and everything else in this folder",&everything);
            module::note(everything?"The folder becomes exactly what the publisher signed. Settings, saves and other files the program put there are deleted."
                                   :"Puts back program files that changed and files that are missing. Settings and other files the program changed or made stay as they are.");
            if(crane::beginPopup("Reset to how it was installed?")){
                ui::TextUnformatted("Settings, saves and other files the program put in its folder are deleted for good.");
                if(ui::Button("Reset",{9*em,0})){command("repair",{"everything"});everything=false;ui::CloseCurrentPopup();}
                ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
                ui::EndPopup();
            }
            ui::EndDisabled();
            if(runner.busy()&&progress.lineCount()){if(auto p=progress.snapshot();p.active){ui::Separator();progress_ui::bar(p);}}
            if(!runner.status.empty()&&runner.status!="Ready"){ui::Separator();line(runner.status);}
            }
            ui::EndPopup();
        }
        if(!shown||closing){details.clear();closing=detailsAsked=false;}
    }
    void openFolder(const std::string& folder){
        auto& io=ui::GetPlatformIO();
        if(folder.empty()||!io.Platform_OpenInShellFn||!io.Platform_OpenInShellFn(ui::GetCurrentContext(),folder.c_str()))runner.status="Could not open "+folder;
    }
    void body(){
        float em=ui::GetFontSize();
        ui::BeginDisabled(runner.busy());
        ui::SeparatorText("Install with a package code");
        ui::SetNextItemWidth(std::min(26*em,ui::GetContentRegionAvail().x-9*em));
        bool go=ui::InputTextWithHint("##code","pkg-...",codeText,sizeof codeText,ImGuiInputTextFlags_EnterReturnsTrue);
        ui::SameLine();ui::BeginDisabled(!*codeText);go|=ui::Button("Get package");ui::EndDisabled();
        if(go&&*codeText){review=nullptr;runner.send({"review-code",codeText});}
        if(runner.busy()&&runner.sent.front()=="review-code")module::note("Connecting to the computer that shares it...");
        else module::note("Somebody's code gets their package straight from their computer. You'll see what it is before anything is installed.");
        if(review.is_object()&&isCode(repo))reviewPart();
        ui::SeparatorText("Installed applications");
        if(ui::Button("Refresh")){listed=mineListed=false;}
        ui::SameLine();ui::SetNextItemWidth(std::min(14*em,ui::GetContentRegionAvail().x));
        ui::InputTextWithHint("##profile","Launch profile (optional)",launchProfile,sizeof launchProfile);
        if(ui::BeginTable("Applications",4,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable)){
            ui::TableSetupColumn("Application",ImGuiTableColumnFlags_WidthStretch);
            ui::TableSetupColumn("Version",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Branch",ImGuiTableColumnFlags_WidthFixed,6*em);
            ui::TableSetupColumn("Actions",ImGuiTableColumnFlags_WidthFixed,22*em);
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
                if(app.value("pending",false)){ui::SameLine();a[0]="activate";if(ui::SmallButton("Apply update"))runner.send(a);}
                ui::SameLine();if(ui::SmallButton("Remove..."))ui::OpenPopup("Remove application?");
                ui::SameLine();
                if(ui::SmallButton("More...")){Args which(a.begin()+1,a.begin()+5);if(details!=which)everything=false;details=std::move(which);}
                if(auto o=offers.value(a[1]+"/"+a[3]+"/"+a[4],std::string());!o.empty()&&!app.value("pending",false)){ui::SameLine();ui::TextDisabled("%s is out",o.c_str());}
                if(crane::beginPopup("Remove application?")){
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
                auto code=codes.value(p["package"].get<std::string>()+"/"+p["branch"].get<std::string>(),std::string());
                ui::SameLine();
                if(code.empty()){if(ui::SmallButton("Share with a code"))runner.send({"share",p["package"],p["branch"]});}
                else{
                    if(ui::SmallButton("Stop sharing..."))ui::OpenPopup("Stop sharing?");
                    char shown[64];snprintf(shown,sizeof shown,"%s",code.c_str());
                    ui::SetNextItemWidth(26*em);ui::InputText("##shared",shown,sizeof shown,ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
                    ui::SameLine();if(ui::Button(copied==code?"Copied":"Copy")){ui::SetClipboardText(code.c_str());copied=code;}
                    auto s=sharing?sharing->status(code):crane::ShareHost::Status{};
                    ui::SameLine();
                    if(s.guests)ui::Text("%d %s connected",s.guests,s.guests==1?"person":"people");
                    else ui::TextDisabled("%s",s.ready?"Ready":s.trouble.empty()?"Connecting...":s.trouble.c_str());
                    if(crane::beginPopup("Stop sharing?")){
                        ui::TextUnformatted("This computer will stop answering this code for good, so nobody gets updates through it.\nCopies people already installed stay as they are, and anyone who shares theirs can still pass that version on.");
                        if(ui::Button("Stop sharing",{9*em,0})){runner.send({"unshare",p["package"],p["branch"]});ui::CloseCurrentPopup();}
                        ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
                        ui::EndPopup();
                    }
                }
                ui::PopID();
            }
            module::note("A code works for anyone you give it to, and for later versions too, while Crane is open on this computer or on the computer of someone who shares their copy.");
        }
        if(review.is_object()&&!isCode(repo))reviewPart();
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
        detailsWindow();
    }
    void reviewPart(){
        {
            ui::SeparatorText(review.value("installed",false)?"Update":"Before you install");
            Args a={"install",repo,anchor,pkg,branch,review["approval"]};
            module::packageSummary(review);
            ui::Spacing();
            module::installFolderField(review,installFolder,sizeof installFolder,folderPick);
            module::shortcutBoxes(review);
            ui::Spacing();
            if(isCode(repo)){ui::Checkbox("Share it from this computer too, with the same code",&passOn);if(passOn)module::note(PassOnNote);ui::Spacing();}
            a.push_back(installFolder);a.push_back(module::shortcutChoice(review));if(isCode(repo)&&passOn)a.push_back("share");
            button(review.value("installed",false)?"Update":"Install",a);a.resize(6);
            ui::SameLine();if(ui::Button("Cancel"))review=nullptr;
            if(review.is_object()&&ui::CollapsingHeader("Follow updates")){
                a[0]="subscribe";button("Subscribe",a);
                ui::SameLine();a.push_back("auto");button("Auto-download",a);
                ui::SameLine();a.back()="pin";button("Pin version",a);
                ui::SameLine();button("Unsubscribe",{"unsubscribe",review["root"],review["publisher"],review["package"],review["branch"]});
            }
        }
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Packages>();}
CRANE_DEFINE_MODULE("packages","Packages")
