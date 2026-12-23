// The Networks module: signed network replicas, private invitations and history exchange over a Crane tunnel.
// Owner tools (create, invite, approve, rotate) are the "admin" feature, a capability of this same library that
// the host reports through featureActive.
#include "module_impl.hpp"
#include "pick.hpp"
#include "shared.hpp"
#include "network.hpp"
#include "ipc.hpp"
#include "mailbox.hpp"
#include "people.hpp"
#include "cache.hpp"
#include <array>
#include <atomic>
#include <ctime>
#include <map>
#include <set>
#include <optional>
#include <thread>

namespace console {
using namespace crane;
using crane::module::line;
using crane::module::note;
namespace ui=ImGui;

// Invites by code. The owner's private invitation, the joiner's request and the owner's signed history travel
// sealed through Crane's meeting point (rendezvous/), so nobody handles files. The code is a UUID: 16 random bytes
// that name the mailboxes (by hash) and seal what goes through them. Mailboxes are write-once and expire after
// 24 hours, so a code works once, for a day.
namespace invites {
using Secret=std::array<unsigned char,16>;
inline std::atomic<bool> quitting{false};   // set while the module unloads: waits give up at once
constexpr size_t Part=12000;                 // history bytes per mailbox (the meeting point takes 16 KiB)
constexpr size_t MaxParts=80;
inline std::string uuid(const Secret& s){
    static const char* hex="0123456789abcdef";
    std::string out;
    for(int i=0;i<16;++i){
        if(i==4||i==6||i==8||i==10)out+='-';
        out+=hex[s[i]>>4];out+=hex[s[i]&15];
    }
    return out;
}
inline bool parse(const std::string& text,Secret& out){
    std::string digits;
    for(char c:text){
        if(c=='-'||c==' '||c=='\n'||c=='\r'||c=='\t')continue;
        if(!isxdigit((unsigned char)c))return false;
        digits+=(char)tolower((unsigned char)c);
    }
    if(digits.size()!=32)return false;
    for(int i=0;i<16;++i)out[i]=(unsigned char)std::stoi(digits.substr(i*2,2),nullptr,16);
    return true;
}
inline std::string boxFor(const Secret& s,const std::string& purpose){
    unsigned char id[32];
    crypto_generichash(id,32,(const unsigned char*)purpose.data(),purpose.size(),s.data(),s.size());
    return tuf::toHex(id,32);
}
inline std::string grantBox(const Secret& s,size_t i){return boxFor(s,"Crane v2 network grant "+std::to_string(i));}
inline std::string seal(const std::string& plain,const Secret& s){
    unsigned char key[32];const char* purpose="Crane v2 network seal";
    crypto_generichash(key,32,(const unsigned char*)purpose,strlen(purpose),s.data(),s.size());
    std::string out(crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES+plain.size(),'\0');
    auto b=(unsigned char*)out.data();
    randombytes_buf(b,crypto_secretbox_NONCEBYTES);
    crypto_secretbox_easy(b+crypto_secretbox_NONCEBYTES,(const unsigned char*)plain.data(),plain.size(),b,key);
    sodium_memzero(key,sizeof key);
    return out;
}
inline std::string open(const std::string& msg,const Secret& s){
    constexpr size_t head=crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES;
    check(msg.size()>=head,"This code does not match its invitation.");
    unsigned char key[32];const char* purpose="Crane v2 network seal";
    crypto_generichash(key,32,(const unsigned char*)purpose,strlen(purpose),s.data(),s.size());
    std::string plain(msg.size()-head,'\0');
    auto b=(const unsigned char*)msg.data();
    bool ok=crypto_secretbox_open_easy((unsigned char*)plain.data(),b+crypto_secretbox_NONCEBYTES,msg.size()-crypto_secretbox_NONCEBYTES,b,key)==0;
    sodium_memzero(key,sizeof key);
    check(ok,"This code does not match its invitation.");
    return plain;
}
inline std::string point(){
    auto url=crane::meetingPoint();
    check(!url.empty(),"Invite codes need Crane's meeting point, which is turned off here. Use Advanced instead.");
    return url;
}
// Stores one sealed message. `again`: a slot that is already filled is fine (a resend after a restart).
inline void put(const std::string& box,const std::string& slot,const std::string& data,bool again=false){
    crane::Mailbox m(point(),box);
    m.put(slot,data);
    for(;;){
        if(m.posted())return;
        if(m.conflict()){if(again)return;throw std::runtime_error("This code was already used. Ask for a new one.");}
        if(auto f=m.failure();!f.empty())throw std::runtime_error(f);
        check(!quitting,"Crane is closing");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
// Waits up to `seconds` for a message. Nothing yet: nullopt.
inline std::optional<std::string> get(const std::string& box,const std::string& slot,int seconds){
    crane::Mailbox m(point(),box);
    m.watch(slot,std::max(1,seconds));
    for(;;){
        if(auto r=m.received())return r;
        if(auto f=m.failure();!f.empty()){if(f=="timeout")return std::nullopt;throw std::runtime_error(f);}
        if(quitting)return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
inline void close(const std::string& box){try{crane::Mailbox(point(),box).remove(true);}catch(const std::exception&){}}
}
inline std::string sizeText(double bytes){
    const char* units[]={"bytes","KB","MB","GB","TB"};int u=0;
    while(bytes>=1000&&u<4){bytes/=1000;++u;}
    char b[32];snprintf(b,sizeof b,u?"%.1f %s":"%.0f %s",bytes,units[u]);return b;
}

// Temporary files the invite steps hand to the file-based commands. Removed whatever happens.
struct Scratch {
    fs::path path;
    Scratch(const fs::path& dir,const char* ext){
        unsigned char r[8];randombytes_buf(r,sizeof r);
        fs::create_directories(dir);path=dir/(tuf::toHex(r,sizeof r)+ext);
    }
    ~Scratch(){std::error_code e;fs::remove(path,e);}
    std::string text() const {return utf8(path);}
};

struct Networks final:module::Feature {
    fs::path home=module::featureHome;
    struct Cleanup{~Cleanup(){crane::shareCleanup();}} cleanup;   // first in, last out: after every thread below
    std::unique_ptr<social::People> folks;
    Networks(){
        invites::quitting=false;
        folks=std::make_unique<social::People>(home,module::engineHome,social::Hooks{
            [this](const Args& a){return local(a);},
            [this](const std::string& net)->std::unique_ptr<social::Key>{
                auto id=identity(net);if(!id)return nullptr;
                auto k=std::make_unique<social::Key>();k->pub=id->pub;k->sk=id->sk;sodium_memzero(id->sk.data(),id->sk.size());return k;
            },
            [this](const std::string& net){return speakers(net);},[this](const std::string& net){return roomKey(net);},
            [this]{return me();},[this](const std::string& net){return owns(net);}},invites::quitting);
    }
    ~Networks()override{invites::quitting=true;folks->finish();}
    json run(const Args& a)override{
        check(!a.empty()&&a[0].starts_with("network-"),"Unknown network command");
        if(auto r=byCode(a))return *r;
        if(auto r=social(a))return *r;
        return local(a);
    }
    // One local command under the networks lease. Invite steps run beside the window's own commands, so a busy
    // lease is waited for instead of refused.
    json local(const Args& a){
        for(int tries=0;;++tries){
            std::optional<Lease> lease;
            try{lease.emplace(home,"networks");}
            catch(const std::runtime_error&){
                if(tries>=200)throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));continue;
            }
            return network(a);
        }
    }
    std::string nameOf(const std::string& net){
        try{
            auto doc=json::parse(read(home/"networks"/net/"state.json",16<<20));
            return doc.at("chain").at(0).at("signed").at("payload").value("name","");
        }catch(const std::exception&){return "";}
    }
    bool owns(const std::string& net){
        std::error_code e;
        for(auto& f:fs::directory_iterator(home/"networks"/net,e))
            if(f.path().filename().string().starts_with("owner"))return true;
        return false;
    }

    // Invites by code (see namespace invites). Each open invite is a private file in <home>/invites, so a
    // restart picks up where it was.
    fs::path inviteDir() const {return home/"invites";}
    json loadInvite(const std::string& id){
        check(id.size()==64&&id.find_first_not_of("0123456789abcdef")==id.npos,"Unknown invite");
        auto p=inviteDir()/(id+".json");
        check(fs::exists(p),"That invite is no longer open");
        return json::parse(read(p,65536));
    }
    void saveInvite(const json& r){save(inviteDir()/(r.at("invite").get<std::string>()+".json"),r);}
    void dropInvite(const std::string& id){std::error_code e;fs::remove(inviteDir()/(id+".json"),e);}
    static json view(json r){
        if(r.value("role","")!="owner"||r.value("stage","")!="waiting")r.erase("code");   // the code is only shown while it is useful
        return r;
    }
    static invites::Secret secretOf(const json& r){
        invites::Secret s{};check(invites::parse(r.at("code").get<std::string>(),s),"Damaged invite");return s;
    }
    // Sends the signed history that admits the joiner: in parts, the first one last, so a joiner who sees the
    // first part finds every other one already there.
    void sendGrant(const json& r){
        auto s=secretOf(r);
        Scratch file(inviteDir(),".history");
        local({"network-export",r.at("network"),file.text()});
        auto data=read(file.path,16<<20);
        size_t n=std::max<size_t>(1,(data.size()+invites::Part-1)/invites::Part);
        check(n<=invites::MaxParts,"This network's history is too large to send by code. Use Advanced instead.");
        for(size_t i=n;i-->0;){
            auto plain=data.substr(i*invites::Part,invites::Part);
            if(i==0)plain=json{{"n",n},{"sha",tuf::sha256Hex(data)}}.dump()+"\n"+plain;
            invites::put(invites::grantBox(s,i),"offer",invites::seal(plain,s),true);
        }
    }
    // Moves an open invite forward, waiting up to `wait` seconds for the other side.
    json step(json r,int wait){
        auto s=secretOf(r);
        std::string net=r.at("network"),id=r.at("invite"),stage=r.at("stage");
        if(r.at("role")=="owner"){
            if(stage=="waiting"){
                auto got=invites::get(id,"answer",wait);
                if(!got)return view(r);
                auto msg=json::parse(invites::open(*got,s));
                Scratch request(inviteDir(),".request");
                release::createPrivate(request.path,msg.at("request").dump());
                auto res=local({"network-review",net,request.text()});
                invites::close(id);
                r["request"]=msg.at("request").at("request");
                auto decision=res.value("decision","");
                if(decision=="pending"){r["stage"]="approve";saveInvite(r);}
                else if(decision=="granted"){r["stage"]="sending";saveInvite(r);sendGrant(r);dropInvite(id);r["stage"]="admitted";}
                else{dropInvite(id);r["stage"]="failed";r["reason"]="The request was refused. "+res.value("reason","");}
            }else if(stage=="sending"){sendGrant(r);dropInvite(id);r["stage"]="admitted";}
            return view(r);
        }
        auto first=invites::get(invites::grantBox(s,0),"offer",wait);
        if(!first)return view(r);
        auto plain=invites::open(*first,s);
        auto cut=plain.find('\n');
        check(cut!=plain.npos,"The owner's reply was damaged");
        auto head=json::parse(plain.substr(0,cut));
        if(head.value("denied",false)){dropInvite(id);r["stage"]="denied";return view(r);}
        size_t n=head.at("n");
        check(n>=1&&n<=invites::MaxParts,"The owner's reply was damaged");
        auto data=plain.substr(cut+1);
        for(size_t i=1;i<n;++i){
            auto part=invites::get(invites::grantBox(s,i),"offer",25);
            check(part.has_value(),"Part of the network did not arrive. Ask the owner for a new code.");
            data+=invites::open(*part,s);
        }
        check(tuf::sha256Hex(data)==head.at("sha").get<std::string>(),"The network was damaged on the way. Ask the owner for a new code.");
        Scratch file(inviteDir(),".history");
        release::createPrivate(file.path,data);
        local({"network-accept",net,file.text()});
        for(size_t i=0;i<n;++i)invites::close(invites::grantBox(s,i));
        dropInvite(id);r["stage"]="joined";
        return view(r);
    }
    // ---- People and packages: who you are in each network, friends (people.hpp), the catalog ----
    fs::path mePath() const {return home/"networks-me.json";}
    json me(){
        json j;
        try{j=json::parse(read(mePath(),1<<20));}catch(const std::exception&){}
        if(!j.is_object())j=json::object();
        if(!j.contains("name")||!j["name"].is_string())j["name"]="";
        if(!j.contains("visible")||!j["visible"].is_object())j["visible"]=json::object();
        return j;
    }
    json chainOf(const std::string& net){return json::parse(read(home/"networks"/net/"state.json",16<<20)).at("chain");}
    static std::string adminOf(const json& chain){
        std::string admin;
        for(auto& r:chain){
            auto t=r.at("signed").value("type","");
            if(t=="genesis"||t=="admin-rotate")admin=r.at("signed").at("payload").value("admin","");
        }
        return admin;
    }
    // This device in a network: the newest owner key for its owner, else the device key it joined with.
    struct Identity{std::string pub;std::array<unsigned char,64> sk{};};
    std::optional<Identity> identity(const std::string& net){
        auto dir=home/"networks"/net;
        fs::path file;int best=0;std::error_code e;
        for(auto& f:fs::directory_iterator(dir,e)){
            auto n=f.path().filename().string();
            int epoch=n=="owner.key"?1:n.starts_with("owner-")&&n.ends_with(".key")?std::atoi(n.c_str()+6):0;
            if(epoch>best){best=epoch;file=f.path();}
        }
        if(file.empty()&&fs::exists(dir/"device.key"))file=dir/"device.key";
        if(file.empty())return std::nullopt;
        auto k=release::KeyPair::load(file);
        networks::KeyPair v;std::copy_n(k.pk,32,v.pk);std::copy_n(k.sk,64,v.sk);
        Identity id{v.pub()};std::copy_n(k.sk,64,id.sk.begin());
        sodium_memzero(v.sk,sizeof v.sk);
        return id;
    }
    // Every key that may speak for a member: member devices, public enrollments and the current owner key.
    std::set<std::string> speakers(const std::string& net){
        auto shown=local({"network-show",net});
        std::set<std::string> out;
        for(auto& m:shown.value("members",json::array())){
            if(m.is_string())out.insert(m.get<std::string>());
            else for(auto& d:m.value("devices",json::array()))if(d.is_string())out.insert(d.get<std::string>());
        }
        out.insert(adminOf(chainOf(net)));
        return out;
    }
    // A key only holders of the network's history can make, so rooms are unreadable to anyone else.
    std::array<unsigned char,32> roomKey(const std::string& net){
        auto chain=chainOf(net);
        auto m="Crane v2 room key\n"+net+"\n"+chain.at(0).at("signed").at("payload").value("nonce","");
        std::array<unsigned char,32> k{};
        crypto_generichash(k.data(),k.size(),(const unsigned char*)m.data(),m.size(),nullptr,0);
        return k;
    }
    // The newest catalog entry for each package, with the fields replicas keep but do not interpret.
    std::vector<json> bindings(const std::string& net){
        std::vector<json> out;
        for(auto& r:chainOf(net)){
            if(r.at("signed").value("type","")!="catalog-bind")continue;
            auto p=r.at("signed").at("payload");
            out.erase(std::remove_if(out.begin(),out.end(),[&](const json& x){return x["publisher"]==p["publisher"]&&x["package"]==p["package"];}),out.end());
            out.push_back(p);
        }
        return out;
    }
    std::optional<json> social(const Args& a){
        auto& cmd=a[0];
        auto now=std::time(nullptr);
        auto net=[&]{check(a.size()>=2,"Choose a network");check(fs::exists(home/"networks"/a[1]/"state.json"),"You're not in that network");return a[1];};
        if(cmd=="network-me")return me();
        if(cmd=="network-set-name"){
            check(a.size()>=2,"Choose a name");
            auto name=a[1];
            check(name.size()<=48&&name.find_first_of("\r\n\t")==name.npos,"Choose a name of up to 48 characters");
            auto m=me();m["name"]=name;save(mePath(),m);return m;
        }
        if(cmd=="network-visibility"){
            auto n=net();check(a.size()>=3&&(a[2]=="on"||a[2]=="off"),"Choose on or off");
            auto m=me();m["visible"][n]=a[2]=="on";save(mePath(),m);return m;   // the live connection notices
        }
        // Friends, messages and files between them. These work without the window; "network-live" keeps the live part
        // running for some seconds, which the window does by itself.
        auto arg=[&](size_t i,const char* what){check(a.size()>i&&!a[i].empty(),what);return a[i];};
        if(cmd=="network-people")return folks->view();
        if(cmd=="network-friend-add"){
            if(a.size()>2)return folks->request(arg(2,"Choose a member"),net(),a.size()>3?a[3]:"");
            return folks->request(social::People::keyOf(arg(1,"Enter a friend code")));
        }
        if(cmd=="network-friend-answer")return folks->answer(arg(1,"Choose a request"),arg(2,"Choose yes or no")=="yes");
        if(cmd=="network-friend-cancel")return folks->cancel(arg(1,"Choose a request"));
        if(cmd=="network-friend-remove")return folks->remove(arg(1,"Choose a friend"));
        if(cmd=="network-message")return folks->say(arg(1,"Choose a friend"),arg(2,"Write a message first"));
        if(cmd=="network-messages")return folks->chat(arg(1,"Choose a friend"));
        if(cmd=="network-send-files"){
            std::vector<fs::path> paths;for(size_t i=2;i<a.size();++i)paths.push_back(fs::u8path(a[i]));
            return folks->sendFiles(arg(1,"Choose a friend"),paths);
        }
        if(cmd=="network-take-files"){folks->take(arg(1,"Choose a friend"),arg(2,"Choose a message"));return json{{"started",true}};}
        if(cmd=="network-stop-files"){folks->stop(arg(1,"Choose a friend"),arg(2,"Choose a message"));return json{{"stopped",true}};}
        if(cmd=="network-live"){
            folks->start();
            for(auto until=Clock::now()+std::chrono::seconds(std::stoi(arg(1,"For how many seconds?")));Clock::now()<until&&!invites::quitting;)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            json online=json::object();for(auto& [n,v]:folks->glance()->nets)online[n]=v.online;
            return json{{"online",online},{"here",folks->glance()->here}};
        }
        if(cmd=="network-packages"){
            auto n=net();
            json installed=json::array();
            try{installed=module::callFeature({"list"});}catch(const std::exception&){}
            json list=json::array();
            for(auto& p:bindings(n)){
                bool have=false;
                for(auto& i:installed)if(i.value("publisher","")==p.value("publisher","")&&i.value("package","")==p.value("package",""))have=true;
                auto branches=p.value("branches",json::array());
                list.push_back({{"publisher",p["publisher"]},{"package",p["package"]},{"title",p.value("title","")},
                    {"category",p.value("category","")},{"branch",branches.empty()?"stable":branches[0]},
                    {"available",p.contains("location")&&p.contains("root")},{"installed",have}});
            }
            return list;
        }
        if(cmd=="network-library"){
            json list=json::array();
            for(auto& e:module::callFeature({"list"}))if(e.contains("source")&&e["source"].is_object())
                list.push_back({{"publisher",e["publisher"]},{"package",e["package"]},{"branch",e["branch"]},
                    {"title",e["page"].is_object()?e["page"].value("title",""):""}});
            // What this person published themselves doesn't need installing here first.
            try{for(auto& e:module::callFeature({"published"})){
                std::string id=e["package"];bool have=false;
                for(auto& x:list)have|=x["package"]==id&&x["branch"]==e["branch"];
                if(!have)list.push_back({{"publisher",id.substr(0,id.find('.'))},{"package",id},{"branch",e["branch"]},{"title",e["name"]}});
            }}catch(const std::exception&){}
            return list;
        }
        if(cmd=="network-package-review"||cmd=="network-package-install"){
            auto n=net();check(a.size()>=4,"Choose a package");
            std::optional<json> found;
            for(auto& p:bindings(n))if(p.value("publisher","")==a[2]&&p.value("package","")==a[3])found=p;
            check(found.has_value(),"That package is not in this network");
            check(found->contains("location")&&found->contains("root"),"The owner hasn't said where to get this package yet");
            auto branches=found->value("branches",json::array());
            std::string branch=branches.empty()?"stable":branches[0].get<std::string>();
            Scratch root(home/"networks"/n/"tmp",".root.json");
            release::createPrivate(root.path,(*found)["root"].dump());
            if(cmd=="network-package-review")
                return module::callFeature({"review",(*found)["location"],root.text(),a[3],branch});
            check(a.size()>=5,"Review the package first");
            Args to={"install",(*found)["location"],root.text(),a[3],branch,a[4],a.size()>5?a[5]:""};
            if(a.size()>6)to.push_back(a[6]);
            return module::callFeature(to);
        }
        return std::nullopt;
    }

    std::optional<json> byCode(const Args& a){
        auto& cmd=a[0];
        auto now=std::time(nullptr);
        if(cmd=="network-overview"){
            json list=json::array();
            std::error_code e;
            for(auto& d:fs::directory_iterator(home/"networks",e))
                if(fs::exists(d.path()/"state.json")){
                    auto net=d.path().filename().string();
                    list.push_back({{"network",net},{"name",nameOf(net)},{"owner",owns(net)}});
                }
            std::sort(list.begin(),list.end(),[](const json& x,const json& y){return x["name"]<y["name"];});
            return list;
        }
        if(cmd=="network-invites"){
            json list=json::array();
            std::error_code e;
            for(auto& f:fs::directory_iterator(inviteDir(),e)){
                if(f.path().extension()!=".json")continue;
                try{list.push_back(view(json::parse(read(f.path(),65536))));}catch(const std::exception&){}
            }
            return list;
        }
        if(cmd=="network-share"){
            check(a.size()>=2,"Choose a network");
            auto net=a[1];
            Scratch codeFile(inviteDir(),".code");
            auto issued=local({"network-code",net,"1",codeFile.text()});
            auto code=json::parse(read(codeFile.path,4096));
            invites::Secret s;randombytes_buf(s.data(),s.size());
            s[6]=(s[6]&0x0f)|0x40;s[8]=(s[8]&0x3f)|0x80;   // a version 4 UUID
            auto id=invites::boxFor(s,"Crane v2 network invite");
            auto name=nameOf(net);
            try{invites::put(id,"offer",invites::seal(json{{"v",1},{"network",net},{"name",name},{"code",code}}.dump(),s));}
            catch(const std::exception&){
                try{local({"network-cancel-code",net,issued.at("invitation")});}catch(const std::exception&){}
                throw;
            }
            json r{{"invite",id},{"role","owner"},{"stage","waiting"},{"network",net},{"name",name},{"code",invites::uuid(s)},
                   {"invitation",issued.at("invitation")},{"created",now}};
            saveInvite(r);return view(r);
        }
        if(cmd=="network-redeem"){
            check(a.size()>=2&&!a[1].empty(),"Paste the invite code");
            invites::Secret s;
            check(invites::parse(a[1],s),"That doesn't look like a network invite code.");
            auto id=invites::boxFor(s,"Crane v2 network invite");
            auto sealed=invites::get(id,"offer",45);
            check(sealed.has_value(),"No network invite was found for this code. Check it, or ask for a new one.");
            auto offer=json::parse(invites::open(*sealed,s));
            std::string net=offer.at("network"),name=offer.value("name","");
            check(net.size()==64&&net.find_first_not_of("0123456789abcdef")==net.npos,"The invite was damaged");
            check(!fs::exists(home/"networks"/net/"state.json"),"You're already in "+(name.empty()?std::string("this network"):name)+".");
            Scratch codeFile(inviteDir(),".code"),requestFile(inviteDir(),".request");
            release::createPrivate(codeFile.path,offer.at("code").dump());
            local({"network-request",net,codeFile.text(),requestFile.text()});
            auto request=json::parse(read(requestFile.path,4096));
            invites::put(id,"answer",invites::seal(json{{"v",1},{"request",request}}.dump(),s));
            json r{{"invite",id},{"role","joiner"},{"stage","waiting"},{"network",net},{"name",name},{"code",invites::uuid(s)},{"created",now}};
            saveInvite(r);return view(r);
        }
        if(cmd=="network-check"){
            check(a.size()>=2,"Choose an invite");
            int wait=a.size()>2?std::clamp(std::stoi(a[2]),0,600):1;
            return step(loadInvite(a[1]),wait);
        }
        if(cmd=="network-let-in"){
            check(a.size()>=3,"Choose an invite");
            auto r=loadInvite(a[1]);
            check(r.at("role")=="owner"&&r.at("stage")=="approve","Nobody is waiting on that invite");
            std::string net=r.at("network"),request=r.at("request");
            if(a[2]=="yes"){
                local({"network-approve",net,request});
                r["stage"]="sending";saveInvite(r);
                sendGrant(r);dropInvite(a[1]);r["stage"]="admitted";
            }else{
                local({"network-deny",net,request});
                auto s=secretOf(r);
                try{invites::put(invites::grantBox(s,0),"offer",invites::seal(json{{"denied",true}}.dump()+"\n",s),true);}
                catch(const std::exception&){}   // they will see the code expire instead
                dropInvite(a[1]);r["stage"]="denied";
            }
            return view(r);
        }
        if(cmd=="network-cancel-invite"){
            check(a.size()>=2,"Choose an invite");
            auto r=loadInvite(a[1]);
            if(r.at("role")=="owner"){
                if(r.contains("invitation"))try{local({"network-cancel-code",r.at("network"),r.at("invitation")});}catch(const std::exception&){}
                invites::close(a[1]);
            }
            dropInvite(a[1]);r["stage"]="cancelled";
            return view(r);
        }
        return std::nullopt;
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
            n::Recovery recovery;
            auto root=release::KeyPair::generate(),owner=release::KeyPair::generate();
            recovery.root=key(root);
            auto genesis=recovery.genesis(a.at(1),key(owner).pub(),now);
            auto net=n::Recovery::networkIdOf(genesis);
            // The recovery key goes where the owner said, or beside Crane's data by default: nothing to choose.
            auto backup=a.size()>2&&!a.at(2).empty()?fs::absolute(fs::u8path(a.at(2))):home/"recovery"/(net+".key");
            check(!fs::exists(backup),"Choose a new recovery key path");
            fs::create_directories(backup.parent_path());
            auto dir=folder(net);
            n::Replica rep(net);apply(rep,genesis);
            n::Admin signer(net,1,key(owner),genesis);
            apply(rep,signer.checkpoint(rep.heads(),604800,now));
            root.save(backup);owner.save(dir/"owner.key");save(dir/"state.json",rep.save());
            save(headFile(net),marker(rep,nullptr));
            return {{"network",net},{"name",a.at(1)},{"recovery",utf8(backup)}};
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
            recovery.root=key(release::KeyPair::load(a.at(2).empty()?home/"recovery"/(net+".key"):fs::u8path(a.at(2))));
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
        }else if(cmd=="network-merge"){   // what the live connection brought. "same": the other side lacks nothing we have
            auto other=load(fs::u8path(a.at(2)));
            auto before=rep.save(),theirs=other.save();
            n::Replica::sync(rep,other,now);
            auto after=rep.save();
            if(after!=before)commit();
            return {{"changed",after!=before},{"same",after==theirs}};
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
            else if(cmd=="network-bind"){
                // Extra fields members use: a category, and where to fetch it (given, or the owner's installed copy).
                json extra=json::object();
                if(a.size()>5&&!a[5].empty())extra["category"]=a[5].substr(0,40);
                if(a.size()>7&&!a[6].empty()){extra["location"]=a[6];extra["root"]=json::parse(read(fs::u8path(a[7]),1<<20));}
                else try{
                    for(auto& e:module::callFeature({"list"}))
                        if(e.value("publisher","")==a.at(2)&&e.value("package","")==a.at(3)&&e.contains("source")&&e["source"].is_object()){
                            extra["location"]=e["source"]["location"];extra["root"]=e["source"]["root"];
                            if(e["page"].is_object())extra["title"]=e["page"].value("title","");
                            break;
                        }
                    // A folder on this computer is no use to anyone else: their Crane reads it through a package code.
                    if(!extra.contains("location")||!isRemote(extra["location"])){
                        auto shared=module::callFeature({"share",a.at(3),a.at(4)});
                        if(!extra.contains("root")||extra["root"]==shared["root"]){
                            extra["location"]="crane:"+shared["code"].get<std::string>();extra["root"]=shared["root"];
                            for(auto& e:module::callFeature({"published"}))if(e["package"]==a.at(3)&&!extra.contains("title"))extra["title"]=e["name"];
                        }
                    }
                }catch(const std::exception&){}
                apply(rep,owner.bind({a.at(2),a.at(3),"public",{a.at(4)},{},false},now,extra));
            }
            else check(cmd=="network-refresh","Unknown network command");
            ledger=issuer.ledger();
            apply(rep,owner.checkpoint(rep.heads(),604800,now));commit();
            save(headFile(net),marker(rep,ledger));
        }
        auto result=summary(rep,net,now);
        result["issuer_locked"]=stale;
        result["name"]=nameOf(net);
        result["admin"]=adminOf(rep.save().at("chain"));
        result["owner"]=fs::exists(ownerFile);
        if(fs::exists(dir/"device.key"))result["you"]=key(release::KeyPair::load(dir/"device.key")).pub();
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
            {"catalog",catalog},{"current",rep.checkpointFresh(now)},{"aging",!rep.checkpointFresh(now+4*86400)},{"suspended",rep.suspended()}};
    }

    // The Networks window: a sidebar of the networks on this device, like a chat app's server list, and the chosen
    // network's page. Creating and joining are their own pages. Invites move along in the background.
    module::Runner runner;
    using Clock=std::chrono::steady_clock;
    enum class Page{Network,Create,Join,Friends,Chat};
    struct Check{std::future<json> task;Clock::time_point next{};std::string error;};
    Page shown=Page::Join;
    std::string selected,wantTab,notice;
    json networks=json::array(),current;
    std::map<std::string,json> open_;          // open invites, by invite id
    std::map<std::string,Check> checks;
    std::future<json> listing;
    bool relist=true,chosen=false,reshow=false;
    int pageFrame=-10;                        // the last frame the tab was drawn
    // People: your name and settings, and what the live connection knows right now (people.hpp).
    json mine=json{{"name",""},{"visible",json::object()}};
    std::shared_ptr<const social::People::Glance> now_=std::make_shared<social::People::Glance>();
    std::map<std::string,int64_t> sawChanges;  // per network, the changes already on screen
    std::set<std::string> fresh;               // networks with something new since they were last looked at
    std::future<json> meTask;
    bool reme=true;
    module::Runner talk;                       // friends and messages, so a long package command never holds them up
    std::string friendOpen,talkNote;           // the open chat, and what went wrong last
    json chatLog=json::array();int64_t chatSeen=-1;std::string chatFor;bool toBottom=false,focusText=false;
    char friendCode[96]{},messageText[social::MaxText+1]{};
    std::set<std::string> hushed;              // requests and chats whose small window was closed
    std::vector<std::pair<std::string,std::future<std::vector<fs::path>>>> picks;   // file dialogs, by friend
    // Packages: the network's catalog, a review waiting for Install, and the owner's library for adding.
    json pkgs=json::array(),library=json::array(),pkgReview;
    std::string pkgFor,pkgCategory="All",reviewPublisher,reviewPackage;
    char installFolder[1024]{};module::FolderPick folderPick;
    char search[96]{},pkgSearch[96]{},nameBuf[49]{},categoryBuf[41]{},channelBuf[65]="announcements";
    char net[128]{},newName[97]{},joinCode[96]{},archive[1024]{},rule[100]="public",backup[1024]{},post[8192]{};
    char codeFile[1024]{},requestFile[1024]{},uses[8]="1",inviteId[96]{},publisher[128]{},pkg[128]{},branch[100]="stable";
    bool open=false;

    static std::string text(const json& j,const char* key){return j.contains(key)&&j[key].is_string()?j[key].get<std::string>():std::string();}
    void button(const char* label,Args args){if(ui::Button(label))runner.send(std::move(args));}
    void select(const std::string& id){
        fresh.erase(id);
        selected=id;shown=Page::Network;current=nullptr;reshow=true;
        snprintf(net,sizeof net,"%s",id.c_str());
    }
    std::string nameFor(const std::string& id){
        for(auto& n:networks)if(n["network"]==id){auto s=text(n,"name");if(!s.empty())return s;}
        return "Network "+id.substr(0,8);
    }
    bool waitingOn(const std::string& id){
        for(auto& [k,r]:open_)if(r["network"]==id&&r["stage"]=="approve")return true;
        return false;
    }
    void menu()override{
        ui::MenuItem("Networks",nullptr,&open);
    }

    // Background work, every frame whether or not the tab is showing.
    void pump(){
        if(relist&&!listing.valid()){
            relist=false;
            listing=std::async(std::launch::async,[this]{return json{{"networks",run({"network-overview"})},{"invites",run({"network-invites"})}};});
        }
        if(listing.valid()&&listing.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            try{
                auto r=listing.get();
                networks=r["networks"];
                for(auto& i:r["invites"])if(!open_.contains(text(i,"invite")))open_[text(i,"invite")]=i;
                if(!chosen){
                    chosen=true;
                    if(!networks.empty())select(text(networks[0],"network"));
                    else shown=admin()?Page::Create:Page::Join;
                }
            }catch(const std::exception& e){notice=e.what();}
        }
        // Each open invite that waits on the other side keeps one long wait running.
        auto now=Clock::now();
        for(auto& [id,r]:open_){
            auto stage=text(r,"stage");
            if(stage!="waiting"&&stage!="sending")continue;
            auto& c=checks[id];
            if(!c.task.valid()&&now>=c.next)
                c.task=std::async(std::launch::async,[this,id=id]{return run({"network-check",id,"20"});});
        }
        for(auto it=checks.begin();it!=checks.end();){
            auto& c=it->second;
            bool ready=c.task.valid()&&c.task.wait_for(std::chrono::seconds(0))==std::future_status::ready;
            if(c.task.valid()&&!ready){++it;continue;}   // still waiting on the other side
            if(!open_.contains(it->first)){              // cancelled or finished meanwhile: drop whatever came back
                if(ready)try{c.task.get();}catch(const std::exception&){}
                it=checks.erase(it);continue;
            }
            if(ready){
                try{
                    auto r=c.task.get();c.error.clear();
                    finished(r);
                }catch(const std::exception& e){
                    c.error=e.what();c.next=now+std::chrono::seconds(10);
                    if(c.error=="That invite is no longer open")open_.erase(it->first);
                }
            }
            ++it;
        }
        if(reshow&&!runner.busy()&&!selected.empty()){reshow=false;runner.send({"network-show",selected});}
        people(now);
        json result;
        if(runner.poll(result)){
            auto cmd=runner.sent.front();
            if(cmd=="network-create"){
                relist=true;wantTab="Invite";newName[0]='\0';
                notice="Created "+text(result,"name")+". Its recovery key is saved at "+text(result,"recovery")+
                       ". Copy it somewhere safe, like a USB drive: it lets you take the network back if this computer is lost.";
                select(text(result,"network"));
            }else if(cmd=="network-share"||cmd=="network-redeem"){
                open_[text(result,"invite")]=result;
                if(cmd=="network-redeem"){joinCode[0]='\0';notice="";}
                runner.status.clear();
            }else if(cmd=="network-me"||cmd=="network-set-name"||cmd=="network-visibility"){
                mine=result;runner.status.clear();
            }else if(cmd=="network-packages"){
                pkgs=result;runner.status.clear();
            }else if(cmd=="network-library"){
                library=result;runner.status.clear();
            }else if(cmd=="network-package-review"){
                pkgReview=result;runner.status.clear();
                snprintf(installFolder,sizeof installFolder,"%s",text(result,"install_folder").c_str());
            }else if(cmd=="network-package-install"){
                notice=text(result,"status")=="Installed"?reviewPackage+" is installed. Find it on the Packages tab.":text(result,"status");
                if(auto why=text(result,"shortcut_problem");!why.empty())notice+=" The shortcut couldn't be made: "+why;
                pkgReview=nullptr;pkgFor.clear();runner.status.clear();
            }else if(cmd=="network-bind"){
                current=result;pkgFor.clear();categoryBuf[0]='\0';runner.status.clear();
            }else if(cmd=="network-let-in"||cmd=="network-cancel-invite"){
                finished(result);runner.status.clear();
            }else{
                current=result;
                runner.status=result.contains("decision")?result.value("decision","")+" "+result.value("reason",""):"";
                if(cmd!="network-show"){relist=true;pkgFor.clear();}
                if(cmd=="network-join"||cmd=="network-accept"){relist=true;select(text(result,"network"));}
            }
        }
    }
    template<class T> static bool ready(std::future<T>& f){return f.valid()&&f.wait_for(std::chrono::seconds(0))==std::future_status::ready;}
    std::string myName(){auto n=text(mine,"name");return n.empty()?"Crane user":n;}
    bool visibleIn(const std::string& net){return mine["visible"].is_object()&&mine["visible"].value(net,false);}
    const json& friends(){static const json none=json::array();return now_->people.is_object()?now_->people["friends"]:none;}
    const json* friendOf(const std::string& net,const std::string& device){
        for(auto& f:friends())if(f.contains("devices")&&social::str(f["devices"],net.c_str())==device)return &f;
        return nullptr;
    }
    const json* friendById(const std::string& id){for(auto& f:friends())if(text(f,"id")==id)return &f;return nullptr;}
    static std::string friendName(const json& f){auto n=text(f,"name");return n.empty()?"Friend "+text(f,"id").substr(0,6):n;}
    bool asked(const std::string& device){if(now_->people.is_object())for(auto& o:now_->people["out"])if(text(o,"to")==device)return true;return false;}
    const json& onlineIn(const std::string& net){static const json none=json::array();auto it=now_->nets.find(net);return it==now_->nets.end()?none:it->second.online;}
    bool isOnline(const std::string& net,const std::string& device){
        for(auto& p:onlineIn(net))if(text(p,"device")==device)return true;
        auto* f=friendOf(net,device);return f&&now_->here.contains(text(*f,"id"));
    }
    std::string nameOfPerson(const std::string& net,const std::string& device){
        for(auto& p:onlineIn(net))if(text(p,"device")==device&&!text(p,"name").empty())return text(p,"name");
        if(auto* f=friendOf(net,device))return friendName(*f);
        if(now_->people.is_object())for(auto& i:now_->people["in"])if(text(i,"device")==device)return text(i,"name");
        return "";
    }
    void openChat(const std::string& id){
        if(!friendById(id))return;
        shown=Page::Chat;if(friendOpen!=id){friendOpen=id;messageText[0]='\0';talkNote.clear();}
        chatFor.clear();toBottom=focusText=true;
    }
    // Everything the live connection brought, every frame.
    void people(Clock::time_point){
        folks->start();now_=folks->glance();
        if(reme&&!meTask.valid()){reme=false;meTask=std::async(std::launch::async,[this]{return run({"network-me"});});}
        if(ready(meTask))try{mine=meTask.get();snprintf(nameBuf,sizeof nameBuf,"%s",text(mine,"name").c_str());}catch(const std::exception&){}
        for(auto& [net,v]:now_->nets){
            auto& saw=sawChanges[net];
            if(v.changes==saw)continue;
            saw=v.changes;relist=true;
            if(net==selected){reshow=true;pkgFor.clear();}
            if(net!=selected||shown!=Page::Network||ui::GetFrameCount()-pageFrame>2)fresh.insert(net);
        }
        json result;
        if(talk.poll(result)){
            auto& cmd=talk.sent.front();
            talkNote=text(result,"trouble");
            if(cmd=="network-friend-add"){
                friendCode[0]='\0';
                notice=result.value("friends",false)?"You're friends now.":"Request sent. They become a friend once they accept.";
                if(!talkNote.empty())notice+=" "+talkNote;
                talkNote.clear();
            }
        }else if(!talk.busy()&&talk.status!="Ready"&&talk.status!="Working..."&&!talk.status.empty()){
            if(shown==Page::Chat)talkNote=talk.status;else notice=talk.status;
            if(!talk.sent.empty()&&talk.sent[0]=="network-message"&&!messageText[0])snprintf(messageText,sizeof messageText,"%s",talk.sent[2].c_str());   // not lost
            talk.status.clear();
        }
        for(size_t i=0;i<picks.size();){
            auto& [who,f]=picks[i];
            if(!ready(f)||talk.busy()){++i;continue;}
            Args c{"network-send-files",who};
            try{for(auto& p:f.get())c.push_back(utf8(p));}catch(const std::exception&){}
            picks.erase(picks.begin()+ptrdiff_t(i));
            if(c.size()>2)talk.send(c);
        }
        if(!friendOpen.empty()&&!friendById(friendOpen)&&now_->people.is_object()){if(shown==Page::Chat)shown=Page::Friends;friendOpen.clear();}
        // The package list for the open network.
        if(!selected.empty()&&!runner.busy()&&pkgFor!=selected&&shown==Page::Network){pkgFor=selected;runner.send({"network-packages",selected});}
    }
    void pickFor(const std::string& who,bool folder){
        for(auto& p:picks)if(p.first==who)return;
        picks.emplace_back(who,std::async(std::launch::async,[folder]{return module::pickPaths(folder,folder?"Choose a folder to send":"Choose files to send");}));
    }
    // The right-click menu on a person, wherever they appear.
    void personMenu(const std::string& net,const std::string& device,const std::string& who,bool me){
        if(!ui::BeginPopupContextItem(("person"+net+device).c_str()))return;
        ui::TextDisabled("%s",who.empty()?("Member "+device.substr(0,8)).c_str():who.c_str());
        ui::Separator();
        if(auto* f=friendOf(net,device)){
            auto id=text(*f,"id");
            if(ui::MenuItem("Message"))openChat(id);
            if(ui::MenuItem("Send files...",nullptr,false,module::canPick())){openChat(id);pickFor(id,false);}
            if(ui::MenuItem("Send a folder...",nullptr,false,module::canPick())){openChat(id);pickFor(id,true);}
        }else if(asked(device))ui::MenuItem("Friend request sent",nullptr,false,false);
        else if(ui::MenuItem("Add friend",nullptr,false,!me&&!talk.busy()))talk.send({"network-friend-add",net,device,who});
        if(ui::MenuItem("Copy device ID"))ui::SetClipboardText(device.c_str());
        ui::EndPopup();
    }
    // A person's row: status dot, name, a tag, and the right-click menu.
    void personRow(const std::string& net,const std::string& device,std::string who,const char* tag,bool me){
        float em=ui::GetFontSize(),h=1.9f*em;
        bool on=me?visibleIn(net):isOnline(net,device);
        auto label=who.empty()?(me?myName():"Member "+device.substr(0,8)):who;
        auto pos=ui::GetCursorScreenPos();
        ui::PushID((net+device).c_str());
        if(ui::Selectable("##person",false,ImGuiSelectableFlags_AllowDoubleClick|ImGuiSelectableFlags_AllowOverlap,{0,h})&&ui::IsMouseDoubleClicked(0)&&!me)
            if(auto* f=friendOf(net,device))openChat(text(*f,"id"));
        if(ui::IsItemHovered()&&!me)ui::SetTooltip(friendOf(net,device)?"Double-click to message, right-click for more":"Right-click for more");
        personMenu(net,device,who,me);
        ui::PopID();
        auto* dl=ui::GetWindowDrawList();
        badge({pos.x+h/2,pos.y+h/2},h*.42f,device,label);
        dl->AddCircleFilled({pos.x+h*.85f,pos.y+h*.85f},h*.17f,ui::GetColorU32(ImGuiCol_WindowBg));
        dl->AddCircleFilled({pos.x+h*.85f,pos.y+h*.85f},h*.12f,on?IM_COL32(35,165,90,255):IM_COL32(128,132,142,255));
        if(me)label+=" (you)";
        dl->AddText({pos.x+h+.5f*em,pos.y+(h-em)/2},ui::GetColorU32(ImGuiCol_Text),label.c_str());
        float x=pos.x+h+.5f*em+ui::CalcTextSize(label.c_str()).x+.6f*em;
        std::string extra=std::string(tag)+(friendOf(net,device)?(*tag?"  friend":"friend"):asked(device)?(*tag?"  request sent":"request sent"):"");
        if(!extra.empty())dl->AddText({x,pos.y+(h-em)/2},ui::GetColorU32(ImGuiCol_TextDisabled),extra.c_str());
    }

    // An invite reached a new stage.
    void finished(const json& r){
        auto id=text(r,"invite"),stage=text(r,"stage"),name=text(r,"name");
        if(name.empty())name="the network";
        if(stage=="waiting"||stage=="approve"||stage=="sending"){open_[id]=r;return;}
        open_.erase(id);relist=true;
        if(stage=="joined"){notice="You joined "+name+".";select(text(r,"network"));}
        else if(stage=="admitted"){notice="They're in. "+name+" now includes them.";if(selected==text(r,"network"))reshow=true;}
        else if(stage=="denied")notice=text(r,"role")=="owner"?"You turned them away.":"The owner of "+name+" didn't let you in.";
        else if(stage=="failed")notice=text(r,"reason");
    }
    void draw()override{
        pump();
        // Someone is waiting to be let in while the tab is hidden: ask in a small window.
        if(ui::GetFrameCount()-pageFrame>2)for(auto& [id,r]:open_){
            if(text(r,"stage")!="approve")continue;
            auto* vp=ui::GetMainViewport();
            ui::SetNextWindowPos({vp->WorkPos.x+vp->WorkSize.x-12,vp->WorkPos.y+vp->WorkSize.y-12},ImGuiCond_Always,{1,1});
            if(ui::Begin("Network invite",nullptr,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings)){
                ui::Text("Someone used your code to join %s.",nameFor(text(r,"network")).c_str());
                letIn(id);
            }
            ui::End();
            break;
        }
        corner();
        if(!open)return;   // a host without tabs: the floating window
        float em=ui::GetFontSize();
        ui::SetNextWindowSize({60*em,38*em},ImGuiCond_FirstUseEver);
        if(ui::Begin("Networks",&open,ImGuiWindowFlags_NoSavedSettings))body();
        ui::End();
    }
    // Friend requests and new messages while something else is on screen: a small window in the corner.
    void corner(){
        bool hidden=ui::GetFrameCount()-pageFrame>2&&!open;
        if(!hidden||!now_->people.is_object())return;
        const json* ask=nullptr;const json* wrote=nullptr;
        for(auto& i:now_->people["in"])if(!ask&&!hushed.contains(text(i,"rid")))ask=&i;
        for(auto& f:friends())if(!wrote&&social::num(f,"unread")&&!hushed.contains(text(f,"id")+std::to_string(social::num(f,"unread"))))wrote=&f;
        if(!ask&&!wrote)return;
        auto* vp=ui::GetMainViewport();float em=ui::GetFontSize();
        ui::SetNextWindowPos({vp->WorkPos.x+vp->WorkSize.x-12,vp->WorkPos.y+vp->WorkSize.y-12-(waitingAny()?6*em:0)},ImGuiCond_Always,{1,1});
        ui::SetNextWindowSizeConstraints({20*em,0},{30*em,20*em});
        if(ui::Begin("Friends##corner",nullptr,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoFocusOnAppearing)){
            if(ask){requestLine(*ask);ui::SameLine();if(ui::Button("Later"))hushed.insert(text(*ask,"rid"));}
            else{
                auto n=social::num(*wrote,"unread");
                ui::TextWrapped("%lld new message%s from %s",(long long)n,n==1?"":"s",friendName(*wrote).c_str());
                note("Open the Networks tab to read and answer.");
                bool ok=ui::Button("OK");
                if(ok)hushed.insert(text(*wrote,"id")+std::to_string(n));
                if(ok||hushed.size()>500)openChat(text(*wrote,"id"));   // the chat is there when they get to the tab
            }
        }
        ui::End();
    }
    void requestLine(const json& i){
        auto who=text(i,"name");if(who.empty())who="Somebody";
        auto net=text(i,"net");
        ui::TextWrapped("%s wants to be your friend%s",who.c_str(),net.empty()?".":(" (from "+nameFor(net)+").").c_str());
        ui::BeginDisabled(talk.busy());ui::PushID(text(i,"rid").c_str());
        if(ui::Button("Accept"))talk.send({"network-friend-answer",text(i,"rid"),"yes"});
        ui::SameLine();if(ui::Button("Decline"))talk.send({"network-friend-answer",text(i,"rid"),"no"});
        ui::PopID();ui::EndDisabled();
    }
    void page()override{pageFrame=ui::GetFrameCount();body();}
    bool waitingAny(){for(auto& [k,r]:open_)if(text(r,"stage")=="approve")return true;return false;}
    void letIn(const std::string& id){
        ui::BeginDisabled(runner.busy());
        if(ui::Button(("Let them in##"+id).c_str()))runner.send({"network-let-in",id,"yes"});
        ui::SameLine();if(ui::Button(("Turn away##"+id).c_str()))runner.send({"network-let-in",id,"no"});
        ui::EndDisabled();
    }

    // A round badge with the network's initials, coloured by its fingerprint.
    static void badge(ImVec2 centre,float radius,const std::string& id,const std::string& name){
        unsigned hash=0;for(char c:id)hash=hash*31+(unsigned char)c;
        auto* dl=ui::GetWindowDrawList();
        dl->AddCircleFilled(centre,radius,ImColor::HSV((hash%360)/360.f,.45f,.62f));
        std::string ini;
        bool next=true;
        for(char c:name){
            if(c==' '){next=true;continue;}
            if(next&&ini.size()<2&&isalnum((unsigned char)c))ini+=(char)toupper((unsigned char)c);
            next=false;
        }
        if(ini.empty())ini="#";
        auto size=ui::CalcTextSize(ini.c_str());
        dl->AddText({centre.x-size.x/2,centre.y-size.y/2},IM_COL32(255,255,255,255),ini.c_str());
    }
    bool sideItem(const char* label,const std::string& id,const std::string& name,bool active,bool dot){
        float em=ui::GetFontSize(),h=2.3f*em;
        auto pos=ui::GetCursorScreenPos();
        ui::PushID(label);
        bool hit=ui::Selectable("##item",active,0,{0,h});
        ui::PopID();
        float w=ui::GetItemRectSize().x;
        auto* dl=ui::GetWindowDrawList();
        if(!id.empty())badge({pos.x+h/2,pos.y+h/2},h*.4f,id,name);
        else{
            dl->AddCircle({pos.x+h/2,pos.y+h/2},h*.4f,ui::GetColorU32(ImGuiCol_TextDisabled),0,1.5f);
            auto size=ui::CalcTextSize(label,label+1);
            dl->AddText({pos.x+h/2-size.x/2,pos.y+h/2-size.y/2},ui::GetColorU32(ImGuiCol_Text),label,label+1);
            label+=2;
        }
        dl->PushClipRect(pos,{pos.x+w-(dot?1.2f*em:0),pos.y+h},true);
        dl->AddText({pos.x+h+.5f*em,pos.y+(h-em)/2},ui::GetColorU32(ImGuiCol_Text),id.empty()?label:name.c_str());
        dl->PopClipRect();
        if(dot)dl->AddCircleFilled({pos.x+w-.6f*em,pos.y+h/2},.3f*em,IM_COL32(237,66,69,255));
        return hit;
    }
    void body(){
        float em=ui::GetFontSize();
        ui::BeginChild("sidebar",{15*em,0},ImGuiChildFlags_Borders);
        ui::TextDisabled("YOUR NETWORKS");ui::Spacing();
        for(auto& n:networks){
            auto id=text(n,"network"),name=text(n,"name");
            if(name.empty())name="Network "+id.substr(0,8);
            if(sideItem(id.c_str(),id,name,shown==Page::Network&&selected==id,waitingOn(id)||fresh.contains(id)))select(id);
            if(ui::IsItemHovered())ui::SetTooltip("%s\n%s",name.c_str(),n.value("owner",false)?"You own this network":"Member");
        }
        if(networks.empty())ui::TextDisabled("None yet");
        ui::Spacing();ui::Separator();ui::Spacing();
        if(sideItem("+ Create a network","","",shown==Page::Create,false))shown=Page::Create;
        bool joining=false;for(auto& [k,r]:open_)if(text(r,"role")=="joiner")joining=true;
        if(sideItem("> Join with a code","","",shown==Page::Join,joining))shown=Page::Join;
        ui::Spacing();ui::Separator();ui::Spacing();
        ui::TextDisabled("FRIENDS");ui::Spacing();
        for(auto& f:friends()){
            auto id=text(f,"id"),who=friendName(f);auto n=social::num(f,"unread");
            if(sideItem(id.c_str(),id,who+(n?" ("+std::to_string(n)+")":""),shown==Page::Chat&&friendOpen==id,n>0))openChat(id);
            bool on=now_->here.contains(id);
            auto lo=ui::GetItemRectMin();float h=2.3f*em;
            auto* dl=ui::GetWindowDrawList();
            dl->AddCircleFilled({lo.x+h*.78f,lo.y+h*.82f},h*.15f,ui::GetColorU32(ImGuiCol_WindowBg));
            dl->AddCircleFilled({lo.x+h*.78f,lo.y+h*.82f},h*.11f,on?IM_COL32(35,165,90,255):IM_COL32(128,132,142,255));
            if(ui::IsItemHovered())ui::SetTooltip(on?"Online":"Offline. Messages reach them when they open Crane");
        }
        bool asks=now_->people.is_object()&&!now_->people["in"].empty();
        if(sideItem("+ Add a friend","","",shown==Page::Friends,asks))shown=Page::Friends;
        // You, at the bottom: the name members see.
        float em2=ui::GetFontSize();
        ui::SetCursorPosY(std::max(ui::GetCursorPosY(),ui::GetWindowHeight()-3.2f*em2));
        ui::Separator();
        {
            auto pos=ui::GetCursorScreenPos();float h=2*em2;
            if(ui::Selectable("##you",false,0,{0,h}))ui::OpenPopup("Your name");
            if(ui::IsItemHovered())ui::SetTooltip("The name friends and members see");
            badge({pos.x+h/2,pos.y+h/2},h*.42f,"you"+myName(),myName());
            ui::GetWindowDrawList()->AddText({pos.x+h+.5f*em2,pos.y+(h-em2)/2},ui::GetColorU32(text(mine,"name").empty()?ImGuiCol_TextDisabled:ImGuiCol_Text),
                text(mine,"name").empty()?"Choose your name":text(mine,"name").c_str());
        }
        if(ui::BeginPopup("Your name")){
            ui::TextUnformatted("Your name in networks");
            ui::SetNextItemWidth(14*em2);
            if(ui::IsWindowAppearing())ui::SetKeyboardFocusHere();
            bool enter=ui::InputText("##myname",nameBuf,sizeof nameBuf,ImGuiInputTextFlags_EnterReturnsTrue);
            if((ui::Button("Save")||enter)&&!runner.busy()){runner.send({"network-set-name",nameBuf});ui::CloseCurrentPopup();}
            ui::EndPopup();
        }
        ui::EndChild();
        ui::SameLine();
        ui::BeginChild("main",{0,0});
        if(!notice.empty()){
            ui::PushStyleColor(ImGuiCol_ChildBg,ui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ui::BeginChild("notice",{0,0},ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding);
            ui::PushTextWrapPos(ui::GetContentRegionAvail().x-4*em);line(notice);ui::PopTextWrapPos();
            ui::SameLine(ui::GetContentRegionAvail().x-3*em);if(ui::SmallButton("Close##notice"))notice.clear();
            ui::EndChild();ui::PopStyleColor();ui::Spacing();
        }
        if(shown==Page::Create)createPage();
        else if(shown==Page::Join)joinPage();
        else if(shown==Page::Friends)friendsPage();
        else if(shown==Page::Chat)chatPage();
        else networkPage();
        if(!runner.status.empty()&&runner.status!="Ready"){ui::Spacing();line(runner.status);}
        ui::EndChild();
    }
    void friendsPage(){
        float em=ui::GetFontSize();
        if(now_->people.is_object()&&!now_->people["in"].empty()){
            ui::SeparatorText("Friend requests");
            for(auto& i:now_->people["in"]){requestLine(i);ui::Spacing();}
        }
        ui::SeparatorText("Add a friend");
        note("Enter a friend's code, or right-click somebody in a network's Members list. You can message and send files once they accept. Friends see when your Crane is open.");
        ui::Spacing();
        ui::SetNextItemWidth(std::min(38*em,ui::GetContentRegionAvail().x-14*em));
        bool enter=ui::InputTextWithHint("##friendcode","friend-...",friendCode,sizeof friendCode,ImGuiInputTextFlags_EnterReturnsTrue);
        ui::SameLine();if(ui::Button("Paste##friend"))if(auto c=ui::GetClipboardText())snprintf(friendCode,sizeof friendCode,"%s",c);
        ui::SameLine();ui::BeginDisabled(talk.busy()||!friendCode[0]);
        if(ui::Button("Send request")||(enter&&friendCode[0]))talk.send({"network-friend-add",friendCode});
        ui::EndDisabled();
        ui::Spacing();
        ui::SeparatorText("Your friend code");
        if(now_->people.is_object()){
            auto code=text(now_->people,"code");
            ui::SetNextItemWidth(std::min(38*em,ui::GetContentRegionAvail().x-7*em));
            ui::InputText("##mycode",code.data(),code.size()+1,ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
            ui::SameLine();if(ui::Button("Copy##mycode"))ui::SetClipboardText(code.c_str());
            note("Send it to anyone. It only lets them ask: you accept or decline.");
            if(text(mine,"name").empty())note("Choose your name at the bottom left first, so they know who is asking.");
            if(!now_->people["out"].empty()){
                ui::Spacing();ui::SeparatorText("Waiting for an answer");
                for(auto& o:now_->people["out"]){
                    auto who=text(o,"name");
                    ui::AlignTextToFramePadding();
                    ui::TextUnformatted(!who.empty()?who.c_str():text(o,"net").empty()?social::People::codeOf(text(o,"to")).substr(0,24).c_str():("Member "+text(o,"to").substr(0,8)).c_str());
                    ui::SameLine();ui::BeginDisabled(talk.busy());
                    if(ui::SmallButton(("Cancel##"+text(o,"rid")).c_str()))talk.send({"network-friend-cancel",text(o,"rid")});
                    ui::EndDisabled();
                }
            }
        }
        if(!now_->trouble.empty()){ui::Spacing();note(now_->trouble);}
    }
    void chatPage(){
        float em=ui::GetFontSize();
        auto* f=friendById(friendOpen);if(!f){shown=Page::Friends;return;}
        auto id=friendOpen,who=friendName(*f);bool on=now_->here.contains(id);
        {
            auto pos=ui::GetCursorScreenPos();
            badge({pos.x+1.2f*em,pos.y+1.2f*em},1.1f*em,id,who);
            ui::Dummy({2.6f*em,2.4f*em});ui::SameLine();
            ui::BeginGroup();ui::TextUnformatted(who.c_str());ui::TextDisabled("%s",on?"Online":"Offline");ui::EndGroup();
            ui::SameLine(ui::GetContentRegionMax().x-8*em);
            if(ui::Button("Remove friend"))ui::OpenPopup("Remove friend?");
            if(ui::BeginPopupModal("Remove friend?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                ui::Text("You and %s won't be able to message each other any more.",who.c_str());
                ui::BeginDisabled(talk.busy());
                if(ui::Button("Remove",{8*em,0})){talk.send({"network-friend-remove",id});ui::CloseCurrentPopup();}
                ui::EndDisabled();ui::SameLine();if(ui::Button("Cancel",{8*em,0}))ui::CloseCurrentPopup();
                ui::EndPopup();
            }
        }
        if(auto seen=folks->chats.load();chatFor!=id||seen!=chatSeen){
            auto before=chatLog.size();
            chatSeen=seen;chatLog=folks->chat(id);
            if(chatFor!=id||chatLog.size()!=before)toBottom=true;
            chatFor=id;
        }
        if(social::num(*f,"unread")&&!marking.valid())marking=std::async(std::launch::async,[this,id]{folks->markRead(id);return json();});
        if(ready(marking))try{marking.get();}catch(const std::exception&){}
        float foot=ui::GetFrameHeightWithSpacing()*2+3*em+(talkNote.empty()?0:ui::GetTextLineHeightWithSpacing()*1.5f);
        ui::BeginChild("log",{0,-foot},ImGuiChildFlags_Borders);
        if(chatLog.empty())ui::TextDisabled("No messages yet. Say hello.");
        for(auto& m:chatLog)bubble(id,who,m);
        if(toBottom){ui::SetScrollHereY(1);toBottom=false;}
        ui::EndChild();
        if(!talkNote.empty())note(talkNote);
        if(focusText){ui::SetKeyboardFocusHere();focusText=false;}
        bool enter=ui::InputTextMultiline("##message",messageText,sizeof messageText,{-1,3*em},ImGuiInputTextFlags_EnterReturnsTrue|ImGuiInputTextFlags_CtrlEnterForNewLine|ImGuiInputTextFlags_WordWrap);
        ui::BeginDisabled(talk.busy());
        if((ui::Button("Send",{6*em,0})||enter)&&messageText[0]&&!talk.busy()){
            talk.send({"network-message",id,messageText});messageText[0]='\0';focusText=toBottom=true;talkNote.clear();
        }
        ui::EndDisabled();
        ui::SameLine();ui::BeginDisabled(!module::canPick()||!picks.empty()||talk.busy());
        if(ui::Button("Send files..."))pickFor(id,false);
        ui::SameLine();if(ui::Button("Send a folder..."))pickFor(id,true);
        ui::EndDisabled();
        ui::SameLine();ui::TextDisabled("%s",talk.busy()&&talk.sent[0]=="network-send-files"?"Preparing the files...":"Enter sends, Ctrl+Enter starts a new line");
    }
    std::future<json> marking;
    void bubble(const std::string& id,const std::string& who,const json& m){
        float em=ui::GetFontSize();
        bool me=m.value("me",false);auto mid=text(m,"id");
        ui::PushID(mid.c_str());
        ui::TextColored(me?ui::GetStyleColorVec4(ImGuiCol_Text):ImVec4(ImColor::HSV(.58f,.45f,.95f)),"%s",me?"You":who.c_str());
        ui::SameLine();
        const char* state=!me?"":m.value("failed",false)?"  not sent":m.value("got",false)?"  delivered":m.value("sent",false)?"  sent":"  waiting to send";
        ui::TextDisabled("%s%s",crane::localDate(std::time_t(social::num(m,"time"))).c_str(),state);
        if(m.contains("text")){
            ui::TextWrapped("%s",text(m,"text").c_str());
            if(ui::BeginPopupContextItem("text")){if(ui::MenuItem("Copy"))ui::SetClipboardText(text(m,"text").c_str());ui::EndPopup();}
        }
        if(m.contains("files")&&m["files"].is_object()){
            auto& x=m["files"];auto st=text(x,"state");
            ui::PushStyleColor(ImGuiCol_ChildBg,ui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ui::BeginChild("files",{std::min(32*em,ui::GetContentRegionAvail().x),0},ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding);
            auto n=social::num(x,"count");
            ui::Text("%lld file%s, %s",(long long)n,n==1?"":"s",sizeText(double(social::num(x,"bytes"))).c_str());
            int listed=0;
            for(auto& i:x["items"]){if(++listed>6)break;ui::TextDisabled("%s%s",text(i,"name").c_str(),i.value("folder",false)?"  (folder)":"");}
            if(auto rest=social::num(x,"top")-6;rest>0)ui::TextDisabled("and %lld more",(long long)rest);
            ui::BeginDisabled(talk.busy());
            if(me){
                if(st.empty()){
                    note(now_->serving.contains(mid)?"They're downloading now. Keep Crane open.":"Waiting for them to download. Keep Crane open and the files where they are.");
                    if(ui::SmallButton("Stop offering"))talk.send({"network-stop-files",id,mid});
                }else ui::TextDisabled("%s",st=="taken"?"They have it.":st=="declined"?"They declined.":"No longer offered.");
            }else if(st.empty()){
                if(ui::Button("Download"))talk.send({"network-take-files",id,mid});
                ui::SameLine();if(ui::Button("Decline"))talk.send({"network-stop-files",id,mid});
            }else if(st=="get"){
                auto t=now_->transfers.find(mid);
                if(t!=now_->transfers.end()&&t->second.total){
                    auto& v=t->second;
                    ui::ProgressBar(float(double(v.done)/double(v.total)),{-1,0});
                    ui::TextDisabled("%s of %s    %s/s",sizeText(double(v.done)).c_str(),sizeText(double(v.total)).c_str(),sizeText(v.speed).c_str());
                }
                if(auto why=t==now_->transfers.end()?std::string("Waiting for its turn..."):t->second.note;!why.empty())note(why);
                if(ui::SmallButton("Cancel"))talk.send({"network-stop-files",id,mid});
            }else if(st=="done"){
                note("Downloaded. It's also in the received cache on the Home tab.");
                if(ui::SmallButton("Open folder")){
                    auto& io=ui::GetPlatformIO();
                    if(!io.Platform_OpenInShellFn||!io.Platform_OpenInShellFn(ui::GetCurrentContext(),text(x,"folder").c_str()))talkNote="Could not open the folder. It may have been moved or deleted.";
                }
            }else note(st=="withdrawn"?"They stopped offering this.":st=="changed"?"These files were changed or removed after they were sent. Ask for them again.":"You turned this down.");
            ui::EndDisabled();
            ui::EndChild();ui::PopStyleColor();
        }
        ui::Spacing();ui::PopID();
    }
    void createPage(){
        float em=ui::GetFontSize();
        ui::SeparatorText("Create a network");
        note("A private group of devices that you own. You invite people with a code, one person per code.");
        ui::Spacing();
        if(!admin()){
            line("Creating networks needs the Administration module. Add it under Settings > Add or remove modules.");
            return;
        }
        ui::TextDisabled("Network name");
        ui::SetNextItemWidth(std::min(30*em,ui::GetContentRegionAvail().x));
        bool enter=ui::InputTextWithHint("##newname","Family photos, Studio team...",newName,sizeof newName,ImGuiInputTextFlags_EnterReturnsTrue);
        ui::BeginDisabled(runner.busy()||!newName[0]);
        if(ui::Button("Create network")||(enter&&newName[0]))runner.send({"network-create",newName});
        ui::EndDisabled();
        ui::Spacing();
        note("Crane keeps the keys for you and saves a recovery key beside its data.");
    }
    void joinPage(){
        float em=ui::GetFontSize();
        ui::SeparatorText("Join a network");
        note("Paste the code the network's owner sent you. They let you in, and you're done.");
        ui::Spacing();
        ui::SetNextItemWidth(std::min(30*em,ui::GetContentRegionAvail().x));
        bool enter=ui::InputTextWithHint("##joincode","Invite code",joinCode,sizeof joinCode,ImGuiInputTextFlags_EnterReturnsTrue);
        ui::SameLine();
        if(ui::Button("Paste##code"))if(auto c=ui::GetClipboardText())snprintf(joinCode,sizeof joinCode,"%s",c);
        ui::SameLine();
        ui::BeginDisabled(runner.busy()||!joinCode[0]);
        if(ui::Button("Join")||(enter&&joinCode[0]))runner.send({"network-redeem",joinCode});
        ui::EndDisabled();
        if(runner.busy()&&!runner.sent.empty()&&runner.sent[0]=="network-redeem")note("Looking up the code...");
        for(auto& [id,r]:open_){
            if(text(r,"role")!="joiner")continue;
            ui::Spacing();
            ui::AlignTextToFramePadding();
            auto name=text(r,"name");
            ui::Text("Waiting for the owner of %s to let you in...",name.empty()?"the network":name.c_str());
            ui::SameLine();if(ui::SmallButton(("Cancel##"+id).c_str()))runner.send({"network-cancel-invite",id});
            if(auto c=checks.find(id);c!=checks.end()&&!c->second.error.empty())note(c->second.error+" Trying again...");
            else note("Keep Crane open. This finishes by itself.");
        }
        ui::Spacing();
        if(ui::CollapsingHeader("Advanced: join with files")){
            note("For networks shared as files. Confirm the fingerprint with the owner first.");
            module::field("Network fingerprint",net,sizeof net);
            module::field("Network file",archive,sizeof archive);
            module::field("Public rule",rule,sizeof rule);
            ui::BeginDisabled(runner.busy());
            button("Join with a public rule",{"network-join",net,archive,rule});
            module::field("Private code file",codeFile,sizeof codeFile);
            module::field("Request file",requestFile,sizeof requestFile);
            button("Create request",{"network-request",net,codeFile,requestFile});ui::SameLine();
            button("Accept grant",{"network-accept",net,archive});
            ui::EndDisabled();
        }
    }
    void networkPage(){
        float em=ui::GetFontSize();
        auto name=nameFor(selected);
        bool owner=current.is_object()&&current.value("owner",false);
        {
            auto pos=ui::GetCursorScreenPos();
            badge({pos.x+1.2f*em,pos.y+1.2f*em},1.1f*em,selected,name);
            ui::Dummy({2.6f*em,2.4f*em});ui::SameLine();
            ui::BeginGroup();ui::TextUnformatted(name.c_str());
            ui::TextDisabled("%s",owner?"You own this network":"Member");ui::EndGroup();
            bool vis=visibleIn(selected);
            ui::SameLine(std::max(ui::GetCursorPosX()+em,ui::GetContentRegionMax().x-std::max(ui::CalcTextSize("Members see you're online").x,ui::GetFrameHeight()+ui::CalcTextSize("Visible to members").x)-ui::GetStyle().ItemSpacing.x));
            ui::BeginGroup();
            ui::BeginDisabled(runner.busy());
            if(ui::Checkbox("Visible to members",&vis))runner.send({"network-visibility",selected,vis?"on":"off"});
            ui::EndDisabled();
            ui::TextDisabled(vis?"Members see you're online":"Nobody sees you're online");
            ui::EndGroup();
            if(ui::IsItemHovered())ui::SetTooltip("Off by default. You still see who's online either way, and friends always see when your Crane is open.");
        }
        for(auto& [id,r]:open_){
            if(text(r,"network")!=selected||text(r,"stage")!="approve")continue;
            ui::PushStyleColor(ImGuiCol_ChildBg,ui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ui::BeginChild(("ask"+id).c_str(),{0,0},ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding);
            ui::TextUnformatted("Someone used your invite code and wants to join.");
            letIn(id);
            ui::EndChild();ui::PopStyleColor();
        }
        if(current.is_object()){
            if(current.value("suspended",false))line("Two different histories of this network were found. Protected access is paused.");
            if(current.contains("current")&&!current.value("current",true))line("This copy hasn't been confirmed by the owner for a while. It updates by itself once their Crane has been open.");
        }
        if(!ui::BeginTabBar("network"))return;
        auto tab=[&](const char* label){
            ImGuiTabItemFlags f=wantTab==label?ImGuiTabItemFlags_SetSelected:0;
            bool on=ui::BeginTabItem(label,nullptr,f);
            if(on&&wantTab==label)wantTab.clear();
            return on;
        };
        if(tab("Overview")){
            ui::Spacing();
            // Announcements by channel, newest first, each channel its own scrolling tab.
            std::vector<std::string> channels;
            auto posts=current.is_object()?current.value("announcements",json::array()):json::array();
            for(auto& a:posts){auto c=text(a,"channel");if(c.empty())c="announcements";if(std::find(channels.begin(),channels.end(),c)==channels.end())channels.push_back(c);}
            if(channels.empty())ui::TextDisabled(owner?"No announcements yet. Post one under Admin.":"No announcements yet.");
            else if(ui::BeginTabBar("channels",ImGuiTabBarFlags_FittingPolicyScroll)){
                for(auto& c:channels){
                    if(!ui::BeginTabItem(("# "+c+"##ch").c_str()))continue;
                    ui::BeginChild("posts",{0,-1.6f*em},ImGuiChildFlags_Borders);
                    for(size_t i=posts.size();i-->0;){
                        auto& a=posts[i];
                        auto ch=text(a,"channel");if(ch.empty())ch="announcements";
                        if(ch!=c)continue;
                        ui::PushStyleColor(ImGuiCol_ChildBg,ui::GetStyleColorVec4(ImGuiCol_FrameBg));
                        ui::BeginChild(ui::GetID((int)i),{0,0},ImGuiChildFlags_AutoResizeY|ImGuiChildFlags_AlwaysUseWindowPadding);
                        line(a.is_string()?a.get<std::string>():text(a,"markdown"));
                        ui::EndChild();ui::PopStyleColor();
                    }
                    ui::EndChild();
                    ui::EndTabItem();
                }
                ui::EndTabBar();
            }
            auto v=now_->nets.find(selected);
            if(v!=now_->nets.end()&&v->second.connected)ui::TextDisabled("Up to date. Changes arrive by themselves.");
            else ui::TextDisabled("%s",v!=now_->nets.end()&&!v->second.trouble.empty()?v->second.trouble.c_str():"Connecting...");
            ui::EndTabItem();
        }
        if(tab("Members")){
            ui::Spacing();
            ui::SetNextItemWidth(std::min(22*em,ui::GetContentRegionAvail().x));
            ui::InputTextWithHint("##search","Search members",search,sizeof search);
            ui::SameLine();ui::TextDisabled("%d online",(int)onlineIn(selected).size());
            std::string q=search;std::transform(q.begin(),q.end(),q.begin(),[](unsigned char c){return (char)tolower(c);});
            auto match=[&](std::string who,const std::string& device){
                if(q.empty())return true;
                std::transform(who.begin(),who.end(),who.begin(),[](unsigned char c){return (char)tolower(c);});
                return who.find(q)!=who.npos||device.rfind(q,0)==0;
            };
            // The owner first, then everyone else: those online before those who aren't (or are hidden).
            struct Person{std::string device,who,tag;bool me,on;json id;};
            std::vector<Person> people;
            auto you=current.is_object()?text(current,"you"):std::string();
            auto admin=current.is_object()?text(current,"admin"):std::string();
            if(!admin.empty())people.push_back({admin,nameOfPerson(selected,admin),"owner",owner,isOnline(selected,admin),json()});
            if(current.is_object())for(auto& m:current.value("members",json::array())){
                std::string device=m.is_string()?m.get<std::string>():m.contains("devices")&&!m["devices"].empty()?m["devices"][0].get<std::string>():"";
                if(device.empty())continue;
                people.push_back({device,nameOfPerson(selected,device),m.is_string()?"public":"",device==you,isOnline(selected,device),m.is_object()?m.value("id",json()):json()});
            }
            if(people.size()>1)std::stable_sort(people.begin()+1,people.end(),[](const Person& x,const Person& y){return x.on>y.on;});
            ui::BeginChild("people",{0,0},ImGuiChildFlags_Borders);
            int count=0;
            for(auto& p:people){
                auto label=p.who.empty()?(p.me?myName():"Member "+p.device.substr(0,8)):p.who;
                if(!match(label,p.device))continue;
                ++count;
                personRow(selected,p.device,p.who,p.tag.c_str(),p.me);
                if(!p.me&&!asked(p.device)){
                    ui::SameLine(ui::GetContentRegionMax().x-(owner?13:7)*em);
                    ui::PushID(("friend"+p.device).c_str());
                    if(auto* f=friendOf(selected,p.device)){if(ui::SmallButton("Message"))openChat(text(*f,"id"));}
                    else{
                        ui::BeginDisabled(talk.busy());
                        if(ui::SmallButton("Add friend"))talk.send({"network-friend-add",selected,p.device,p.who});
                        ui::EndDisabled();
                    }
                    ui::PopID();
                }
                if(owner&&!p.me&&p.id.is_string()){
                    ui::SameLine(ui::GetContentRegionMax().x-5*em);
                    ui::PushID(p.device.c_str());ui::BeginDisabled(runner.busy());
                    if(ui::SmallButton("Remove"))runner.send({"network-remove",selected,p.id.get<std::string>()});
                    ui::EndDisabled();ui::PopID();
                }
            }
            if(!count)ui::TextDisabled(q.empty()?"Nobody else yet.":"Nobody matches.");
            ui::EndChild();
            ui::EndTabItem();
        }
        if(tab("Packages")){
            ui::Spacing();
            std::vector<std::string> cats{"All"};
            for(auto& p:pkgs){auto c=text(p,"category");if(c.empty())c="Other";if(std::find(cats.begin(),cats.end(),c)==cats.end())cats.push_back(c);}
            if(std::find(cats.begin(),cats.end(),pkgCategory)==cats.end())pkgCategory="All";
            ui::SetNextItemWidth(std::min(18*em,ui::GetContentRegionAvail().x));
            ui::InputTextWithHint("##pkgsearch","Search packages",pkgSearch,sizeof pkgSearch);
            for(auto& c:cats){
                ui::SameLine();
                bool on=c==pkgCategory;
                if(on)ui::PushStyleColor(ImGuiCol_Button,ui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if(ui::Button(c.c_str()))pkgCategory=c;
                if(on)ui::PopStyleColor();
            }
            std::string q=pkgSearch;std::transform(q.begin(),q.end(),q.begin(),[](unsigned char c){return (char)tolower(c);});
            ui::BeginChild("pkglist",{0,owner?-9*em:0},ImGuiChildFlags_Borders);
            int count=0;
            bool openReview=false;
            for(auto& p:pkgs){
                auto c=text(p,"category");if(c.empty())c="Other";
                if(pkgCategory!="All"&&c!=pkgCategory)continue;
                auto title=text(p,"title").empty()?text(p,"package"):text(p,"title");
                auto hay=title+" "+text(p,"package")+" "+text(p,"publisher")+" "+c;
                std::transform(hay.begin(),hay.end(),hay.begin(),[](unsigned char ch){return (char)tolower(ch);});
                if(!q.empty()&&hay.find(q)==hay.npos)continue;
                ++count;
                ui::PushID(&p);
                auto pos=ui::GetCursorScreenPos();
                badge({pos.x+.9f*em,pos.y+.9f*em},.8f*em,text(p,"package"),title);
                ui::Dummy({2.1f*em,1.8f*em});ui::SameLine();
                ui::BeginGroup();
                ui::TextUnformatted(title.c_str());
                ui::TextDisabled("%s  -  %s  -  %s",text(p,"publisher").c_str(),c.c_str(),text(p,"branch").c_str());
                ui::EndGroup();
                ui::SameLine(ui::GetContentRegionMax().x-6*em);
                if(p.value("installed",false))ui::TextDisabled("Installed");
                else if(!p.value("available",false)){ui::TextDisabled("Unavailable");if(ui::IsItemHovered())ui::SetTooltip("The owner hasn't said where to get it.");}
                else{
                    ui::BeginDisabled(runner.busy());
                    if(ui::Button("Get",{5*em,0})){
                        reviewPublisher=text(p,"publisher");reviewPackage=text(p,"package");pkgReview=nullptr;
                        runner.send({"network-package-review",selected,reviewPublisher,reviewPackage});openReview=true;
                    }
                    ui::EndDisabled();
                }
                ui::PopID();
            }
            if(!count)ui::TextDisabled(pkgs.empty()?(owner?"No packages yet. Share one from your library below.":"The owner hasn't shared any packages yet."):"Nothing matches.");
            ui::EndChild();
            if(openReview)ui::OpenPopup("Install package?");
            ui::SetNextWindowPos(ui::GetMainViewport()->GetWorkCenter(),ImGuiCond_Always,{.5f,.5f});   // it grows once the package is checked
            if(ui::BeginPopupModal("Install package?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                if(!pkgReview.is_object())ui::TextDisabled("%s",runner.busy()?"Checking the package...":runner.status.c_str());
                else{
                    auto room=ui::GetMainViewport()->WorkSize;
                    ui::BeginChild("summary",{std::min(38*em,room.x*.85f),std::min(32*em,room.y*.7f)});
                    module::packageSummary(pkgReview);
                    ui::Spacing();
                    module::installFolderField(pkgReview,installFolder,sizeof installFolder,folderPick);
                    module::shortcutBoxes(pkgReview);
                    ui::EndChild();
                }
                ui::Spacing();
                ui::BeginDisabled(!pkgReview.is_object()||runner.busy());
                if(ui::Button(pkgReview.is_object()&&pkgReview.value("installed",false)?"Update":"Install",{8*em,0})){
                    runner.send({"network-package-install",selected,reviewPublisher,reviewPackage,text(pkgReview,"approval"),installFolder,module::shortcutChoice(pkgReview)});ui::CloseCurrentPopup();}
                ui::EndDisabled();ui::SameLine();
                if(ui::Button("Cancel",{8*em,0})){pkgReview=nullptr;ui::CloseCurrentPopup();}
                ui::EndPopup();
            }
            if(owner){
                ui::SeparatorText("Share a package from your library");
                if(library.empty()){
                    note("Packages you've published with Studio or installed with the Packages tab can be shared here. Members get the ones you published straight from this computer while Crane is open, or from anyone who shares their copy.");
                    ui::BeginDisabled(runner.busy());if(ui::SmallButton("Look in my library"))runner.send({"network-library"});ui::EndDisabled();
                }else{
                    ui::SetNextItemWidth(14*em);ui::InputTextWithHint("##cat","Category (Games, Tools...)",categoryBuf,sizeof categoryBuf);
                    ui::BeginChild("lib",{0,0});
                    for(auto& l:library){
                        bool shared=false;for(auto& p:pkgs)if(p["package"]==l["package"]&&p["publisher"]==l["publisher"])shared=true;
                        ui::PushID(&l);
                        ui::AlignTextToFramePadding();ui::TextUnformatted(text(l,"package").c_str());ui::SameLine();
                        ui::TextDisabled("%s",text(l,"publisher").c_str());ui::SameLine();
                        ui::BeginDisabled(runner.busy());
                        if(ui::SmallButton(shared?"Update":"Share"))runner.send({"network-bind",selected,text(l,"publisher"),text(l,"package"),text(l,"branch"),categoryBuf});
                        ui::EndDisabled();ui::PopID();
                    }
                    ui::EndChild();
                }
            }
            ui::EndTabItem();
        }
        if(owner&&tab("Invite")){
            ui::Spacing();
            note("Each code lets one person in. Send it however you like. They paste it under Join with a code and you let them in here.");
            ui::Spacing();
            ui::BeginDisabled(runner.busy());
            if(ui::Button("Invite someone"))runner.send({"network-share",selected});
            ui::EndDisabled();
            if(runner.busy()&&!runner.sent.empty()&&runner.sent[0]=="network-share"){ui::SameLine();ui::TextDisabled("Making a code...");}
            for(auto& [id,r]:open_){
                if(text(r,"network")!=selected||text(r,"role")!="owner"||text(r,"stage")!="waiting")continue;
                ui::Spacing();
                auto code=text(r,"code");
                ui::SetNextItemWidth(std::min(24*em,ui::GetContentRegionAvail().x));
                ui::InputText(("##code"+id).c_str(),code.data(),code.size()+1,ImGuiInputTextFlags_ReadOnly|ImGuiInputTextFlags_AutoSelectAll);
                ui::SameLine();if(ui::Button(("Copy##"+id).c_str()))ui::SetClipboardText(code.c_str());
                ui::SameLine();if(ui::Button(("Cancel##"+id).c_str()))runner.send({"network-cancel-invite",id});
                if(auto c=checks.find(id);c!=checks.end()&&!c->second.error.empty())note(c->second.error+" Trying again...");
                else note("Works once, for 24 hours. Keep Crane open until they're in.");
            }
            ui::EndTabItem();
        }
        if(owner&&admin()&&tab("Admin")){
            ui::Spacing();
            if(module::beginSection("admin")){
                ui::TableNextColumn();
                ui::TextUnformatted("Announcement");
                ui::SetNextItemWidth(-1);ui::InputTextWithHint("##channel","Channel (announcements, updates...)",channelBuf,sizeof channelBuf);
                ui::InputTextMultiline("##post",post,sizeof post,{-1,5*em});
                ui::BeginDisabled(runner.busy()||!post[0]);
                if(ui::Button("Post")){runner.send({"network-post",selected,channelBuf[0]?channelBuf:"announcements",post});post[0]='\0';}
                ui::EndDisabled();
                note("Each channel is a tab under Overview. Packages are shared from the Packages tab.");
                ui::TableNextColumn();
                ui::TextUnformatted("Open access");
                note("A public rule lets anyone with this network's file join without asking.");
                module::field("Rule name",rule,sizeof rule);
                ui::BeginDisabled(runner.busy());
                button("Open public rule",{"network-invite",selected,rule});ui::SameLine();
                button("Close rule",{"network-revoke",selected,rule});
                ui::EndDisabled();
                ui::Spacing();
                ui::TextUnformatted("Keys");
                note("If this network's history was changed elsewhere, take control back with the recovery key. Empty uses the one Crane saved.");
                module::field("Recovery key",backup,sizeof backup);
                ui::BeginDisabled(runner.busy());
                if(ui::Button("Replace admin key..."))ui::OpenPopup("Replace admin key?");
                ui::SameLine();button("Refresh checkpoint",{"network-refresh",selected});
                ui::EndDisabled();
                if(ui::BeginPopupModal("Replace admin key?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
                    ui::PushTextWrapPos(ui::GetCursorPosX()+em*28);
                    ui::TextWrapped("Use the recovery key to trust this history. Open invites stop working.");
                    ui::PopTextWrapPos();
                    if(ui::Button("Replace key",{9*em,0})){runner.send({"network-rotate",selected,backup,"--confirm"});ui::CloseCurrentPopup();}
                    ui::SameLine();if(ui::Button("Cancel",{9*em,0}))ui::CloseCurrentPopup();
                    ui::EndPopup();
                }
                module::endSection();
            }
            ui::EndTabItem();
        }
        if(tab("Advanced")){
            ui::Spacing();
            note("Files, for when there is no internet connection between you. Everything here also happens by itself above.");
            ui::BeginDisabled(runner.busy());
            button("Send history to the person you're connected to",{"network-send",selected});ui::SameLine();
            button("Get received history",{"network-receive",selected});
            ui::EndDisabled();
            ui::TextDisabled("Fingerprint");ui::SameLine();ui::TextUnformatted(selected.c_str());
            module::field("Network file",archive,sizeof archive);
            ui::BeginDisabled(runner.busy());
            button("Save to file",{"network-export",selected,archive});ui::SameLine();
            button("Merge from file",{"network-sync",selected,archive});
            ui::EndDisabled();
            if(owner){
                ui::Spacing();
                module::field("Private code file",codeFile,sizeof codeFile);
                module::field("Request file",requestFile,sizeof requestFile);
                ui::BeginDisabled(runner.busy());
                ui::SetNextItemWidth(5*em);ui::InputText("Uses",uses,sizeof uses);ui::SameLine();
                button("Issue code file",{"network-code",selected,uses,codeFile});ui::SameLine();
                button("Review request",{"network-review",selected,requestFile});
                if(current.contains("pending"))for(auto& item:current["pending"]){
                    ui::PushID(&item);
                    ui::TextDisabled("Device %s",text(item,"device").substr(0,8).c_str());ui::SameLine();
                    button("Approve",{"network-approve",selected,item["id"]});ui::SameLine();
                    button("Deny",{"network-deny",selected,item["id"]});ui::PopID();
                }
                ui::EndDisabled();
            }
            ui::EndTabItem();
        }
        ui::EndTabBar();
    }
};
}
std::unique_ptr<crane::module::Feature> crane::module::makeFeature(){return std::make_unique<console::Networks>();}
CRANE_DEFINE_MODULE("networks","Networks")
