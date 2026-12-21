#include "studio.hpp"
#include "library.hpp"
#include "https.hpp"
#include "planner.hpp"
#include "network.hpp"
#include "ipc.hpp"
#include <sqlite3.h>
#include "slots.hpp"
#include "update.hpp"
#include <SDL3/SDL.h>
#include <fstream>
#include <sodium.h>
#include <ctime>
namespace console {
using namespace crane;
using json=nlohmann::json;
namespace fs=std::filesystem;
using Args=std::vector<std::string>;
static void check(bool ok,const std::string& why){if(!ok)throw std::runtime_error(why);}
static std::string read(const fs::path& p,size_t limit=512000){
    std::ifstream in(p,std::ios::binary);
    check(bool(in),"Cannot open "+p.string());
    std::string out(limit+1,'\0');
    in.read(out.data(),out.size());
    check(!in.bad()&&size_t(in.gcount())<=limit,"File unreadable or too large");
    out.resize(in.gcount());return out;
}
static void save(const fs::path& p,const json& j){
    fs::create_directories(p.parent_path());
    auto tmp=p;tmp+="."+std::to_string(randombytes_random())+".tmp";
    release::createPrivate(tmp,j.dump(2));
    fs::rename(tmp,p);
}
static bool token(const std::string& s){
    return !s.empty()&&s.size()<=96&&s.front()!='.'&&s.find("..")==s.npos&&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")==s.npos;
}
static features::ReleaseSet components(){
    features::ReleaseSet set;
    auto h=release::detectHost();set.platform=h.os+"-"+h.arch;
    auto add=[&](std::string id,Args deps,std::string grant){
        set.components[id]={id,"1",tuf::sha256Hex("builtin/1/"+id),deps,{}, {grant}};
    };
    add("packages",{},"Manage per-user applications");
    add("studio",{"packages"},"Build and sign releases");
    add("networks",{},"Keep network replicas");
    add("admin",{"networks"},"Manage owned networks");
    return set;
}
struct Builtins:features::ModuleOps {
    // Built-in handlers become visible only after the feature profile commits.
    void install(const features::Step& s)override{
        check(components().components.at(s.id).digest==s.digest,"Incompatible component");
    }
    void activate(const features::Step& s)override{check(components().components.count(s.id),"Unavailable feature");}
    void deactivate(const std::string&)override{}
    void remove(const std::string&,bool data)override{check(!data,"Remove data separately");}
    void undo(const features::Step&)override{}
};
struct Console {
    fs::path home;
    fs::path engineHome;
    features::Store store;
#include "maintenance.inl"
    explicit Console(fs::path dir,fs::path engine):home(dir),engineHome(engine),store(home/"features.json"){fs::create_directories(home);}
    json engineCall(std::string action,json params){
        ipc::Client client(engineHome);
        auto reply=client.call({{"v",Engine::protocol},{"request_id",std::to_string(randombytes_random())},
                                {"command",action},{"params",params}});
        if(!reply.at("ok").get<bool>())throw std::runtime_error(reply.at("error").at("message").get<std::string>());
        return reply.at("result");
    }
    bool active(const std::string& id){
        auto p=store.load();return p.installed.count(id)&&!p.disabled.count(id);
    }
    json run(const Args& a){
        check(!a.empty(),"Choose a command");
        const auto& cmd=a.front();
        if(cmd=="features"||cmd=="plan"||cmd=="start"||cmd=="status"||cmd=="rollback"||
           cmd=="check-update"||cmd=="update")return execute(a);
        std::vector<std::unique_ptr<tuf::Store>> reservations;
        auto reserve=[&](const std::string& capability){
            auto lock=std::make_unique<tuf::Store>(home/"leases"/capability);
            try{lock->lock();}catch(const tuf::Error&){throw std::runtime_error(capability+" is busy or unavailable. Retry after the current operation finishes.");}
            reservations.push_back(std::move(lock));
        };
        if(cmd=="apply"){
            reserve("features");reserve("packages");reserve("networks");
        }else reserve(cmd.starts_with("network-")?"networks":"packages");
        return execute(a);
    }
    json execute(const Args& a){
        check(!a.empty(),"Choose a command");
        auto cmd=a[0];
        auto arg=[&](size_t i)->std::string{check(i<a.size()&&!a[i].empty(),"Missing argument "+std::to_string(i));return a[i];};
        auto file=[&](size_t i){return fs::absolute(fs::u8path(arg(i)));};
        auto id=[&](size_t i){auto s=arg(i);check(token(s),"Invalid identifier");return s;};
        auto now=std::time(nullptr);
        if(cmd=="features"){
            auto p=store.load();
            return {{"requested",p.requested},{"installed",p.installed},{"disabled",p.disabled},{"revision",p.revision}};
        }
        if(cmd=="plan"||cmd=="apply"){
            auto p=store.load();auto set=components();
            features::Change c;
            for(size_t i=cmd=="plan"?1:2;i<a.size();++i)c.add.insert(id(i));
            for(auto& name:p.requested)if(!c.add.count(name))c.remove.insert(name);
            auto plan=features::plan(p,set,c);
            if(cmd=="apply"){
                Builtins ops;features::apply(plan,arg(1),c,store,set,{},ops);
                return run({"features"});
            }
            json steps=json::array();
            for(auto& s:plan.steps)steps.push_back((s.action==features::Action::Remove?"Remove ":"Enable ")+s.id);
            return {{"steps",steps},{"required",plan.required},{"permissions",plan.permissionsAdded},{"blockers",plan.blockers},{"approval",plan.digest}};
        }
        if(cmd.starts_with("network-"))return network(a);
        if(cmd=="github-export"){
            check(active("studio"),"Enable Studio first");
            auto src=file(1),dest=file(2);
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
            check(active("studio"),"Enable Studio under Features");
            release::requireOutside(file(2),file(1));
            release::Author author(file(1),release::loadKeys(file(2)),now);
            auto kind=id(3),entry=entryFor(kind),version=id(4);
            check(file(5).filename()==entry,"Unexpected executable name");
            auto host=release::detectHost();
            auto folder="apps/"+kind+"/";
            auto name=version+"-"+host.os+"-"+host.arch+"-"+entry;
            check(!author.get(folder+name),"Build already published");
            auto bytes=read(file(5),128u<<20);
            constexpr size_t chunk=1u<<20;
            json sums=json::array();
            for(size_t i=0;i<bytes.size();i+=chunk)sums.push_back(tuf::sha256Hex(std::string_view(bytes).substr(i,chunk)));
            json artifact={{"os",host.os},{"arch",host.arch},{"entry",entry},{"file",name}};
            if(!host.libc.empty())artifact["libc"]=host.libc;
            json manifest={{"schema",1},{"package","crane."+kind},{"version",version},{"artifacts",json::array({artifact})}};
            author.put(folder+name,bytes,json{{"chunks",{{"size",chunk},{"sha256",sums}}},{"profile_schema_max",Journal::latestSchema()}}.dump());
            author.put(folder+"manifest.json",manifest.dump());author.commit();
            return manifest;
        }
        if(cmd=="validate"||cmd=="build"||cmd=="publish"||cmd=="test"||cmd=="preview"||cmd=="init"||cmd=="promote"||cmd=="withdraw"){
            check(active("studio"),"Enable Studio under Features");
            if(cmd=="init"){
                auto repo=file(1),keys=file(2);
                release::requireOutside(keys,repo);
                check(!fs::exists(repo/"metadata"),"Repository already initialized");
                release::generateKeys(keys);release::Author::init(repo,release::loadKeys(keys),now);
                return {{"root",(repo/"metadata"/"1.root.json").string()}};
            }
            if(cmd=="promote"||cmd=="withdraw"){
                release::requireOutside(file(2),file(1));
                release::Author author(file(1),release::loadKeys(file(2)),now);
                if(cmd=="withdraw"){studio::withdraw(author,id(3),id(4));return {{"withdrawn",id(4)}};}
                return {{"revision",studio::promote(author,id(3),id(4),id(5),std::stoll(arg(6))).branchRevision}};
            }
            auto text=read(file(1),262144);
            auto errors=studio::validateProject(text);
            if(!errors.empty())throw std::runtime_error(studio::toJson(errors.front()).dump());
            if(cmd=="validate")return {{"valid",true}};
            if(cmd=="preview")return studio::previewPage(text);
            auto lock=studio::buildRelease(text,file(2));
            if(cmd=="build")return json::parse(lock);
            if(cmd=="test"){
                auto r=studio::testRelease(lock,file(2),release::detectHost(),home/("scratch-"+std::to_string(randombytes_random())));
                check(r.ok,r.problems.empty()?"Test failed":r.problems.front().message);
                return {{"steps",r.steps}};
            }
            for(auto p:{file(1).parent_path(),file(2),file(3)})release::requireOutside(file(4),p);
            release::Author author(file(3),release::loadKeys(file(4)),now);
            auto r=studio::publish(author,lock,file(2),std::stoll(arg(5)));
            return {{"revision",r.branchRevision},{"digest",r.releaseDigest}};
        }
        if(cmd=="start"||cmd=="rollback"||cmd=="status")return offline(a);
        bool maintenance=cmd=="check-update"||cmd=="update";
        check(maintenance||active("packages"),"Enable Packages under Features");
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
                    if(automatic){
                        auto path=anchor.u8string();
                        auto result=execute({"updates",source.at("location"),std::string(path.begin(),path.end())});
                        for(auto& row:result)reports.push_back(row);
                    }
                }catch(const std::exception& e){reports.push_back({{"error",e.what()}});}
            }
            return reports;
        }
        if(cmd=="unsubscribe"){
            packages::Library library(home/"subscriptions"/(id(1)+".json"));
            library.unsubscribe(id(2),id(3),id(4));
            return {{"unsubscribed",id(3)}};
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
                    entries.push_back({{"root",root.path().filename().string()},{"publisher",k.publisher},{"package",k.package},{"branch",k.slot},{"version",r->version},{"launch",r->launch},{"page",page},{"pending",bool(apps.pending(k))}});
                }
            }
            return entries;
        }
        if(cmd=="launch"||cmd=="verify"||cmd=="uninstall"||cmd=="activate"){
            packages::PackageStore apps(home/"apps"/id(1));
            packages::PackageId k{id(2),id(3),id(4)};
            if(cmd=="verify"){apps.verify(k);return {{"verified",true}};}
            if(cmd=="uninstall"){check(arg(5)=="--confirm","Confirm removal");apps.uninstall(k);return {{"removed",k.package}};}
            if(cmd=="activate"){
                check(bool(apps.pending(k)),"No pending update");
                auto pending=json::parse(read(apps.slotPath(k)/"approved-update.json"));
                auto anchor=apps.slotPath(k)/"pinned-root.json";
                check(tuf::identityOf({read(anchor)})==id(1),"Unexpected repository identity");
                return execute({"install",pending.at("location"),utf8(anchor),k.package,k.slot,pending.at("approval")});
            }
            packages::Launcher start(apps);
            auto proc=start.start({k,a.size()>5?a[5]:"",packages::Origin::Local});
            proc.lease.detach();
            return {{"pid",proc.pid}};
        }

        auto location=arg(1);
        tuf::Anchor anchor{read(file(2))};
        auto root=tuf::identityOf(anchor);
        bool online=location.starts_with("https://")||location.starts_with("github:");
        auto directory=online?fs::path{}:file(1);
        release::DirSource local(directory/"metadata");
        release::DirTargets blobs(directory/"targets");
        std::unique_ptr<release::Https> remote;
        if(online)remote=std::make_unique<release::Https>(location);
        tuf::Source& metadata=remote?static_cast<tuf::Source&>(*remote):local;
        release::TargetSource& targets=remote?static_cast<release::TargetSource&>(*remote):blobs;
        auto repo=release::openRepository({release::Domain::Test,home/"trust",anchor,{}},metadata);
        auto session=repo->refresh();
        release::ReleaseReader reader(*repo,targets,release::detectHost());
        if(maintenance)return maintain(a,root,*repo,session,reader,targets);
        packages::PackageStore apps(home/"apps"/root);
        packages::Library library(home/"subscriptions"/(root+".json"));
        if(cmd=="updates"){
            json updates=json::array();
            for(auto& u:library.updates(*repo,session,targets,apps)){
                bool automatic=u.subscription.policy=="auto";
                if(automatic)packages::downloadUpdate(u,*repo,session,reader,targets,home/"staging"/root);
                updates.push_back({{"package",u.subscription.package},{"branch",u.subscription.branch},{"version",u.available},{"downloaded",automatic}});
            }
            return updates;
        }
        auto package=id(3),branch=id(4);
        auto ptr=packages::readPointer(*repo,session,targets,package,branch);
        check(token(ptr.version),"Branch has no available version");
        auto r=packages::reviewRelease(*repo,session,reader,targets,package,ptr.version);
        check(token(r.publisher),"Invalid publisher");
        auto path=studio::releasePath(package,ptr.version,"lock.json");
        auto hit=repo->lookup(session,path);
        check(hit.found&&hit.descriptor.length<=262144,"Missing release lock");
        auto data=targets.readRange(path,0,hit.descriptor.length);
        tuf::Repository::verifyBytes(hit.descriptor,data);
        auto lock=json::parse(data);
        check(studio::lockIsIntact(lock)&&lock.at("digest")==ptr.release,"Branch and lock disagree");
        auto digest=tuf::sha256Hex(json::array({root,package,branch,ptr.revision,r.digest}).dump());
        if(cmd=="review")return {{"package",package},{"publisher",r.publisher},{"root",root},{"branch",branch},
            {"version",ptr.version},{"artifact",r.artifact},{"permissions",r.permissions},{"approval",digest},
            {"page",lock.value("page",json::object())}};
        check(arg(5)==digest,"Review changed. Review this branch again.");
        if(cmd=="subscribe"){
            auto policy=a.size()>6?id(6):"notify";
            if(policy=="auto"){
                auto path=directory.u8string();
                auto dest=home/"sources"/root;
                save(dest/"root.json",json::parse(anchor.rootBytes));
                save(dest/"source.json",{{"location",remote?location:std::string(path.begin(),path.end())}});
            }
            library.subscribe({r.publisher,package,branch,policy,policy=="pin"?ptr.version:"",ptr.revision});
            return {{"subscribed",package}};
        }
        check(cmd=="install","Unknown package command");
        auto result=packages::installRelease(apps,*repo,session,reader,targets,package,branch,ptr.version,home/"staging"/root,false,r.digest);
        packages::PackageId installed{r.publisher,package,branch};
        auto slot=apps.slotPath(installed);
        if(result==packages::Activation::Active){
            packages::Launcher(apps).acknowledge(installed,ptr.version,r.permissions);
            if(auto receipt=apps.receipt(installed);receipt&&receipt->version==ptr.version){
                save(slot/"page.json",{{"version",ptr.version},{"digest",receipt->digest},{"page",lock.value("page",json::object())}});
            }
        }else{
            save(slot/"pinned-root.json",json::parse(anchor.rootBytes));
            save(slot/"approved-update.json",{{"location",remote?location:utf8(directory)},{"approval",digest}});
        }
        return {{"status",result==packages::Activation::Active?"Installed":"Waiting for application exit"},{"version",ptr.version}};
    }
    json network(const Args& a){
        namespace n=networks;
        check(active("networks"),"Enable Networks first");
        auto cmd=a.at(0);
        auto now=std::time(nullptr);
        auto base=home/"networks";
        auto marker=[&](const n::Replica& r,const json& ledger){
            return json{{"epoch",r.heads().epoch},{"head",r.heads().head},{"ledger",tuf::sha256Hex(ledger.dump())}};
        };
        auto headFile=[&](const std::string& fingerprint){return home/"issuer-heads"/(fingerprint+".json");};
        auto key=[](const release::KeyPair& k){
            n::KeyPair v;
            std::copy_n(k.pk,32,v.pk);std::copy_n(k.sk,64,v.sk);return v;
        };
        auto folder=[&](const std::string& net){
            check(net.size()==64&&net.find_first_not_of("0123456789abcdef")==net.npos,"Check network fingerprint");
            return base/net;
        };
        auto apply=[](n::Replica& rep,const n::Record& record){
            auto r=rep.offer(record);check(r.outcome==n::Outcome::Applied,"Cannot apply network change: "+r.reason);
        };
        if(cmd=="network-list"){
            json list=json::array();
            if(fs::exists(base))for(auto& d:fs::directory_iterator(base))
                if(fs::exists(d.path()/"state.json"))list.push_back(d.path().filename().string());
            return list;
        }
        if(cmd=="network-create"){
            check(active("admin"),"Enable Administration first");
            check(!a.at(1).empty()&&a.at(1).size()<=96,"Choose a network name");
            auto backup=fs::absolute(fs::u8path(a.at(2)));
            check(!fs::exists(backup),"Choose a new recovery key path");
            n::Recovery recovery;
            auto root=release::KeyPair::generate(),admin=release::KeyPair::generate();
            recovery.root=key(root);
            auto genesis=recovery.genesis(a.at(1),key(admin).pub(),now);
            auto net=n::Recovery::networkIdOf(genesis);
            auto dir=folder(net);
            n::Replica rep(net);apply(rep,genesis);
            n::Admin owner(net,1,key(admin),genesis);
            apply(rep,owner.checkpoint(rep.heads(),604800,now));
            root.save(backup);admin.save(dir/"owner.key");save(dir/"state.json",rep.save());
            save(headFile(net),marker(rep,nullptr));
            return {{"network",net}};
        }
        auto net=a.at(1);
        auto dir=folder(net),state=dir/"state.json";
        tuf::Store writer(dir/"changes");writer.lock();
        if(cmd=="network-request"){
            auto code=json::parse(read(fs::u8path(a.at(2)),4096));
            check(code.at("network")==net,"Invitation belongs to a different network");
            auto output=fs::absolute(fs::u8path(a.at(3)));
            check(!fs::exists(output),"Choose a new request file");
            auto deviceFile=dir/"device.key";
            if(!fs::exists(deviceFile))release::KeyPair::generate().save(deviceFile);
            auto device=key(release::KeyPair::load(deviceFile));
            unsigned char nonce[16];randombytes_buf(nonce,sizeof nonce);
            auto request=n::JoinEnvelope::make(code.at("id"),code.at("secret"),device,tuf::toHex(nonce,sizeof nonce));
            save(output,request.toJson());
            return {{"network",net},{"request",request.requestId},{"device",request.device}};
        }
        auto load=[&](const fs::path& p){
            auto doc=json::parse(read(p,16<<20));
            check(doc.contains("chain")&&doc.at("chain").is_array()&&!doc.at("chain").empty(),"Empty network");
            auto rep=n::Replica::load(net,doc,now);check(rep.has_value(),"Invalid signed network history");
            return *rep;
        };
        if(cmd=="network-accept"){
            check(!fs::exists(state),"Already joined");
            auto joined=load(fs::u8path(a.at(2)));
            auto device=key(release::KeyPair::load(dir/"device.key"));
            check(joined.privateAccess(device.pub(),now),"Missing fresh grant for this device");
            save(state,joined.save());
            return networkSummary(joined,net,now);
        }
        if(cmd=="network-join"){
            check(!fs::exists(state),"Already joined");
            auto rep=load(fs::u8path(a.at(2)));
            auto device=release::KeyPair::generate();
            auto r=rep.offerEnrollment(n::Enrollment::make(net,a.at(3),key(device)),now);
            check(r.outcome==n::Outcome::Applied,"Join failed: "+r.reason);
            device.save(dir/"device.key");save(state,rep.save());
        }
        auto rep=load(state);
        auto ledger=json::parse(read(state,16<<20)).value("issuer",json(nullptr));
        auto ownerFile=dir/(rep.epoch()==1?std::string("owner.key"):"owner-"+std::to_string(rep.epoch())+".key");
        auto witness=fs::exists(headFile(net))?json::parse(read(headFile(net),4096)):json(nullptr);
        bool stale=fs::exists(ownerFile)&&witness!=marker(rep,ledger);
        auto commit=[&]{
            auto doc=rep.save();
            if(!ledger.is_null())doc["issuer"]=ledger;
            check(doc.dump(2).size()<=16u<<20,"Replica size limit reached");
            save(state,doc);
        };
        json extra=json::object();
        if(cmd=="network-rotate"){
            check(active("admin")&&a.at(3)=="--confirm","Confirm admin key replacement");
            n::Recovery recovery;
            recovery.root=key(release::KeyPair::load(fs::u8path(a.at(2))));
            auto epoch=rep.epoch()+1;
            if(witness.is_object())check(epoch>witness.at("epoch").get<int64_t>(),"Sync a newer history before recovery");
            auto fresh=release::KeyPair::generate();
            auto rotation=recovery.rotate(net,epoch,rep.heads().seq+1,rep.heads().head,key(fresh).pub(),now);
            apply(rep,rotation);
            n::Admin admin(net,epoch,key(fresh),rotation);
            apply(rep,admin.checkpoint(rep.heads(),604800,now));
            fresh.save(dir/("owner-"+std::to_string(epoch)+".key"));
            ledger=nullptr;commit();save(headFile(net),marker(rep,ledger));stale=false;
        }else if(cmd=="network-send"){
            auto doc=rep.save();
            auto out=home/"exchange"/tuf::sha256Hex(doc.dump())/(net.substr(0,20)+".crane-net.json");
            save(out,doc);
            json offer={{"paths",json::array({utf8(out)})}};
            if(a.size()>2){
                offer["sessions"]=Args(a.begin()+2,a.end());
                extra["delivery"]=engineCall("group-offer",offer).at("delivery");
            }else engineCall("offer",offer);
            extra["decision"]="Offered signed history. The recipient must accept it in Crane.";
        }else if(cmd=="network-receive"){
            auto jobs=engineCall("jobs",{{"state","completed"},{"limit",200}}).at("jobs");
            size_t imported=0;
            for(auto& job:jobs){
                if(job.at("direction")!="in"||job.at("location")=="")continue;
                auto incoming=crane::path(job.at("location").get<std::string>())/(net.substr(0,20)+".crane-net.json");
                if(!fs::is_regular_file(incoming)||fs::is_symlink(incoming))continue;
                auto other=load(incoming);
                n::Replica::sync(rep,other,now);++imported;
            }
            check(imported!=0,"Accept a signed history delivery for this network in Crane first");
            commit();extra["decision"]="Received network history verified and merged.";
        }else if(cmd=="network-sync"){
            auto other=load(fs::u8path(a.at(2)));
            n::Replica::sync(rep,other,now);commit();
        }else if(cmd=="network-export"){
            auto p=fs::absolute(fs::u8path(a.at(2)));
            check(!fs::exists(p),"Choose a new file");
            save(p,rep.save());
        }else if(cmd!="network-show"&&cmd!="network-join"){
            check(active("admin")&&fs::exists(ownerFile),"Owner required");
            check(!stale,"Issuer history changed. Sync the latest history and rotate the admin key with the offline recovery key.");
            auto genesis=n::Record::fromJson(rep.save().at("chain").at(0));
            n::Admin owner(net,rep.epoch(),key(release::KeyPair::load(ownerFile)),genesis);
            owner.resume(rep.heads());
            check(!rep.suspended(),"Resolve the network fork first");
            n::Issuer issuer(owner,rep);
            if(!ledger.is_null())issuer.restore(ledger);
            if(cmd=="network-code"){
                auto uses=std::stoll(a.at(2));
                check(uses>=1&&uses<=10000,"Choose between 1 and 10000 uses");
                auto output=fs::absolute(fs::u8path(a.at(3)));
                check(!fs::exists(output),"Choose a new private file");
                auto invite=issuer.issue(uses,now+604800,true,now);
                apply(rep,invite.record);
                extra["invitation"]=invite.id;
                release::createPrivate(output,json{{"network",net},{"id",invite.id},{"secret",invite.secret},{"expires",invite.expires}}.dump());
            }else if(cmd=="network-review"||cmd=="network-approve"||cmd=="network-deny"){
                n::Decision decision;
                if(cmd=="network-review"){
                    auto r=json::parse(read(fs::u8path(a.at(2)),4096));
                    decision=issuer.redeem({r.at("request"),r.at("invite"),r.at("device"),r.at("proof"),r.at("sig")},now);
                }else decision=issuer.decide(a.at(2),cmd=="network-approve",now);
                extra["decision"]=decision.state;extra["reason"]=decision.reason;
                if(decision.grant){
                    auto result=rep.offer(*decision.grant);
                    check(result.outcome==n::Outcome::Applied||result.outcome==n::Outcome::Duplicate,"Grant rejected");
                }
            }else if(cmd=="network-cancel-code")apply(rep,owner.revokeInvite(a.at(2),now));
            else if(cmd=="network-remove")apply(rep,owner.tombstone(a.at(2),now));
            else if(cmd=="network-invite")apply(rep,owner.admissionRule(a.at(2),"public",{"announcements","catalog"},now,now+2592000,1,now));
            else if(cmd=="network-revoke")apply(rep,owner.revokeAdmission(a.at(2),now));
            else if(cmd=="network-post")apply(rep,owner.post(a.at(2),owner.nextSeq(),a.at(3),now));
            else if(cmd=="network-bind")apply(rep,owner.bind({a.at(2),a.at(3),"public",{a.at(4)},{},false},now));
            else check(cmd=="network-refresh","Unknown network command");
            ledger=issuer.ledger();
            apply(rep,owner.checkpoint(rep.heads(),604800,now));commit();
            save(headFile(net),marker(rep,ledger));
        }
        auto result=networkSummary(rep,net,now);
        result["issuer_locked"]=stale;
        result["epoch"]=rep.epoch();
        if(!ledger.is_null())for(auto& [id,r]:ledger.at("pending").items())
            result["pending"].push_back({{"id",id},{"device",r.at("device")},{"invite",r.at("invite")}});
        result.update(extra);return result;
    }
    json networkSummary(const networks::Replica& rep,const std::string& net,int64_t now){
        json members=json::array(),rules=json::array(),catalog=json::array();
        for(auto& [id,m]:rep.members())if(!m.removed)members.push_back({{"id",id},{"devices",m.devices},{"role",m.role}});
        for(auto& e:rep.enrollments())if(rep.publicAccess(e.device,now))members.push_back(e.device);
        for(auto& [id,r]:rep.rules())if(!r.revoked&&r.to>now)rules.push_back(id);
        for(auto& b:rep.catalog())catalog.push_back({{"publisher",b.publisher},{"package",b.package},{"branches",b.branches}});
        return {{"network",net},{"members",members},{"announcements",rep.posts()},{"public_rules",rules},
            {"catalog",catalog},{"current",rep.checkpointFresh(now)},{"suspended",rep.suspended()}};
    }
};
}
