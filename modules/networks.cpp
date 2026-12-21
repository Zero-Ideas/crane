// The Networks module: signed network replicas, private invitations and history exchange over a Crane tunnel.
// Owner tools (create, invite, approve, rotate) are the "admin" feature, a capability of this same library that
// the host reports through featureActive.
#include "module_impl.hpp"
#include "shared.hpp"
#include "network.hpp"
#include "ipc.hpp"
#include <ctime>

namespace console {
using namespace crane;
using crane::module::line;
namespace ui=ImGui;

struct Networks final:module::Feature {
    fs::path home=module::featureHome;
    json run(const Args& a)override{
        check(!a.empty()&&a[0].starts_with("network-"),"Unknown network command");
        Lease lease(home,"networks");
        return network(a);
    }
    json engineCall(std::string action,json params){
        ipc::Client client(module::engineHome);
        auto reply=client.call({{"v",Engine::protocol},{"request_id",std::to_string(randombytes_random())},
                                {"command",action},{"params",params}});
        if(!reply.at("ok").get<bool>())throw std::runtime_error(reply.at("error").at("message").get<std::string>());
        return reply.at("result");
    }
    static bool admin(){return module::active("admin");}
    json network(const Args& a){
        namespace n=networks;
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
            check(admin(),"Enable Administration first");
            check(!a.at(1).empty()&&a.at(1).size()<=96,"Choose a network name");
            auto backup=fs::absolute(fs::u8path(a.at(2)));
            check(!fs::exists(backup),"Choose a new recovery key path");
            n::Recovery recovery;
            auto root=release::KeyPair::generate(),owner=release::KeyPair::generate();
            recovery.root=key(root);
            auto genesis=recovery.genesis(a.at(1),key(owner).pub(),now);
            auto net=n::Recovery::networkIdOf(genesis);
            auto dir=folder(net);
            n::Replica rep(net);apply(rep,genesis);
            n::Admin signer(net,1,key(owner),genesis);
            apply(rep,signer.checkpoint(rep.heads(),604800,now));
            root.save(backup);owner.save(dir/"owner.key");save(dir/"state.json",rep.save());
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
            return summary(joined,net,now);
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
            check(admin()&&a.at(3)=="--confirm","Confirm admin key replacement");
            n::Recovery recovery;
            recovery.root=key(release::KeyPair::load(fs::u8path(a.at(2))));
            auto epoch=rep.epoch()+1;
            if(witness.is_object())check(epoch>witness.at("epoch").get<int64_t>(),"Sync a newer history before recovery");
            auto fresh=release::KeyPair::generate();
            auto rotation=recovery.rotate(net,epoch,rep.heads().seq+1,rep.heads().head,key(fresh).pub(),now);
            apply(rep,rotation);
            n::Admin signer(net,epoch,key(fresh),rotation);
            apply(rep,signer.checkpoint(rep.heads(),604800,now));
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
            check(admin()&&fs::exists(ownerFile),"Owner required");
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
        auto result=summary(rep,net,now);
        result["issuer_locked"]=stale;
        result["epoch"]=rep.epoch();
        if(!ledger.is_null())for(auto& [id,r]:ledger.at("pending").items())
            result["pending"].push_back({{"id",id},{"device",r.at("device")},{"invite",r.at("invite")}});
        result.update(extra);return result;
    }
    static json summary(const networks::Replica& rep,const std::string& net,int64_t now){
        json members=json::array(),rules=json::array(),catalog=json::array();
        for(auto& [id,m]:rep.members())if(!m.removed)members.push_back({{"id",id},{"devices",m.devices},{"role",m.role}});
        for(auto& e:rep.enrollments())if(rep.publicAccess(e.device,now))members.push_back(e.device);
        for(auto& [id,r]:rep.rules())if(!r.revoked&&r.to>now)rules.push_back(id);
        for(auto& b:rep.catalog())catalog.push_back({{"publisher",b.publisher},{"package",b.package},{"branches",b.branches}});
        return {{"network",net},{"members",members},{"announcements",rep.posts()},{"public_rules",rules},
            {"catalog",catalog},{"current",rep.checkpointFresh(now)},{"suspended",rep.suspended()}};
    }

    // The Networks window.
    module::Runner runner;
    bool open=false,listed=false;
    json current,list;
    char net[128]{},name[128]{},archive[1024]{},rule[100]="public",backup[1024]{},post[8192]{};
    char codeFile[1024]{},requestFile[1024]{},uses[8]="1",inviteId[96]{},publisher[128]{},pkg[128]{},branch[100]="stable";
    void button(const char* label,Args args){if(ui::Button(label))runner.send(std::move(args));}
    static std::string text(const json& j,const char* key){return j.contains(key)&&j[key].is_string()?j[key].get<std::string>():std::string();}
    void menu()override{
        ui::MenuItem("Networks",nullptr,&open);
        if(ui::MenuItem("List local replicas",nullptr,false,!runner.busy())){open=true;runner.send({"network-list"});}
    }
    void draw()override{
        if((open||visible)&&!listed&&!runner.busy()){listed=true;runner.send({"network-list"});}
        json result;
        if(runner.poll(result)){
            auto& cmd=runner.sent.front();
            if(cmd=="network-list")list=result;
            else{
                current=result;
                if(auto id=text(result,"network");!id.empty())snprintf(net,sizeof net,"%s",id.c_str());
                if(auto id=text(result,"invitation");!id.empty())snprintf(inviteId,sizeof inviteId,"%s",id.c_str());
                runner.status=result.value("decision","Network saved.")+" "+result.value("reason","");
                if(cmd=="network-create"||cmd=="network-join"||cmd=="network-accept")listed=false;
            }
        }
        visible=false;
        if(!open)return;   // a host without tabs: the floating window
        float em=ui::GetFontSize();
        ui::SetNextWindowSize({48*em,36*em},ImGuiCond_FirstUseEver);
        if(ui::Begin("Networks",&open,ImGuiWindowFlags_NoSavedSettings))body();
        ui::End();
    }
    bool visible=false;   // its tab was drawn this frame
    void page()override{visible=true;body();}
    void body(){
        float em=ui::GetFontSize();
        ui::BeginDisabled(runner.busy());
        ui::SeparatorText("Local replicas");
        if(list.is_array()&&!list.empty())for(auto& n:list){
            auto id=n.get<std::string>();ui::PushID(id.c_str());
            if(ui::SmallButton("Open"))runner.send({"network-show",id});
            ui::SameLine();ui::TextUnformatted(id.c_str());ui::PopID();
        }else ui::TextDisabled("No networks on this device yet");
        if(module::beginSection("Exchange")){
            ui::TableNextColumn();
            ui::TextUnformatted("Signed history by file");ui::Spacing();
            if(module::field("Network fingerprint",net,sizeof net))current=nullptr;
            module::field("Exchange file",archive,sizeof archive);
            module::field("Public rule",rule,sizeof rule);
            button("Open",{"network-show",net});ui::SameLine();
            button("Join",{"network-join",net,archive,rule});ui::SameLine();
            button("Import",{"network-sync",net,archive});ui::SameLine();
            button("Export",{"network-export",net,archive});
            module::note("Confirm the fingerprint with the owner before joining.");
            ui::TableNextColumn();
            ui::TextUnformatted("Over the connected tunnel");ui::Spacing();
            ui::TextWrapped("Send this network's signed history to your connected peer. They review the delivery in Crane.");
            button("Send history",{"network-send",net});ui::SameLine();
            button("Merge received",{"network-receive",net});
            module::endSection();
        }
        if(ui::CollapsingHeader("Private invitations")){
            module::note("Keep the code file private. Send only the request to the owner.");
            module::field("Private code file",codeFile,sizeof codeFile);
            module::field("Request file",requestFile,sizeof requestFile);
            button("Create request",{"network-request",net,codeFile,requestFile});ui::SameLine();
            button("Accept grant",{"network-accept",net,archive});
            if(admin()){
                ui::SetNextItemWidth(5*em);ui::InputText("Uses",uses,sizeof uses);ui::SameLine();
                button("Issue seven-day code",{"network-code",net,uses,codeFile});ui::SameLine();
                button("Review request",{"network-review",net,requestFile});
                module::field("Invitation ID",inviteId,sizeof inviteId);
                button("Revoke invitation",{"network-cancel-code",net,inviteId});
                if(current.contains("pending"))for(auto& item:current["pending"]){
                    ui::PushID(&item);
                    ui::TextDisabled("Device %s   /   invitation %s",text(item,"device").c_str(),text(item,"invite").c_str());
                    button("Approve",{"network-approve",net,item["id"]});ui::SameLine();
                    button("Deny",{"network-deny",net,item["id"]});ui::PopID();
                }
            }
        }
        if(admin()&&ui::CollapsingHeader("Administration")){
            if(module::beginSection("Owner")){
                ui::TableNextColumn();
                module::field("Network name",name,sizeof name);
                module::field("Offline recovery key path",backup,sizeof backup);
                button("Create network",{"network-create",name,backup});
                ui::SameLine();if(ui::Button("Rotate admin key..."))ui::OpenPopup("Replace admin key?");
                if(ui::BeginPopupModal("Replace admin key?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                    ui::PushTextWrapPos(ui::GetCursorPosX()+em*28);
                    ui::TextWrapped("Use the offline recovery key to trust this history and invalidate outstanding private invitations.");
                    ui::TextDisabled("%s",net);ui::PopTextWrapPos();
                    if(ui::Button("Replace key",{9*em,0})){runner.send({"network-rotate",net,backup,"--confirm"});ui::CloseCurrentPopup();}
                    ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
                    ui::EndPopup();
                }
                button("Open public rule",{"network-invite",net,rule});ui::SameLine();
                button("Revoke rule",{"network-revoke",net,rule});ui::SameLine();
                button("Refresh checkpoint",{"network-refresh",net});
                ui::TableNextColumn();
                ui::TextDisabled("Announcement");
                ui::InputTextMultiline("##post",post,sizeof post,{-1,5*em});
                button("Sign announcement",{"network-post",net,"announcements",post});
                ui::TextDisabled("Catalog binding");
                ui::SetNextItemWidth(-1);ui::InputTextWithHint("##publisher","Publisher",publisher,sizeof publisher);
                ui::SetNextItemWidth(-1);ui::InputTextWithHint("##package","Package",pkg,sizeof pkg);
                ui::SetNextItemWidth(-1);ui::InputTextWithHint("##branch","Branch",branch,sizeof branch);
                button("Bind package",{"network-bind",net,publisher,pkg,branch});
                module::endSection();
            }
        }
        ui::EndDisabled();
        if(current.is_object()){
            ui::SeparatorText("Network");
            if(current.value("issuer_locked",false))line("Issuing is locked. Sync the latest history before rotating the admin key.");
            if(current.value("suspended",false))line("Conflicting signed histories detected. Protected access is suspended.");
            if(current.contains("current")&&!current.value("current",true))line("Checkpoint expired. Ask the owner for current history.");
            using Label=std::pair<const char*,const char*>;
            for(auto [key,label]:std::initializer_list<Label>{{"members","Members"},{"public_rules","Public rules"},{"catalog","Catalog"},{"announcements","Announcements"}})
                if(current.contains(key)&&!current[key].empty()){
                    ui::TextDisabled("%s",label);
                    for(auto& x:current[key])line(x.is_string()?x.get<std::string>():x.contains("markdown")?x["markdown"].get<std::string>():x.dump());
                }
        }
        if(!runner.status.empty()){ui::Spacing();line(runner.status);}
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Networks>();}
CRANE_DEFINE_MODULE("networks","Networks")
