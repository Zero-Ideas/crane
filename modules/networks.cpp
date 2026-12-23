// The Networks module: signed network replicas, private invitations and history exchange over a Crane tunnel.
// Owner tools (create, invite, approve, rotate) are the "admin" feature, a capability of this same library that
// the host reports through featureActive.
#include "module_impl.hpp"
#include "pick.hpp"
#include "shared.hpp"
#include "network.hpp"
#include "ipc.hpp"
#include "mailbox.hpp"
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
    Networks(){invites::quitting=false;}
    ~Networks()override{invites::quitting=true;}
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
    // ---- People and packages: who you are in each network, who is online, private file offers, the catalog ----
    fs::path mePath() const {return home/"networks-me.json";}
    json me(){
        json j;
        try{j=json::parse(read(mePath(),1<<20));}catch(const std::exception&){}
        if(!j.is_object())j=json::object();
        if(!j.contains("name")||!j["name"].is_string())j["name"]="";
        if(!j.contains("visible")||!j["visible"].is_object())j["visible"]=json::object();
        if(!j.contains("friends")||!j["friends"].is_array())j["friends"]=json::array();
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
    static std::string roomOf(const std::array<unsigned char,32>& k,const std::string& purpose){
        unsigned char id[32];
        crypto_generichash(id,32,(const unsigned char*)purpose.data(),purpose.size(),k.data(),k.size());
        return tuf::toHex(id,32);
    }
    static std::string lock(const std::string& plain,const std::array<unsigned char,32>& k){
        std::string out(crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES+plain.size(),'\0');
        auto b=(unsigned char*)out.data();
        randombytes_buf(b,crypto_secretbox_NONCEBYTES);
        crypto_secretbox_easy(b+crypto_secretbox_NONCEBYTES,(const unsigned char*)plain.data(),plain.size(),b,k.data());
        return out;
    }
    static std::optional<std::string> unlock(const std::string& msg,const std::array<unsigned char,32>& k){
        constexpr size_t head=crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES;
        if(msg.size()<head)return std::nullopt;
        std::string plain(msg.size()-head,'\0');
        auto b=(const unsigned char*)msg.data();
        if(crypto_secretbox_open_easy((unsigned char*)plain.data(),b+crypto_secretbox_NONCEBYTES,msg.size()-crypto_secretbox_NONCEBYTES,b,k.data())!=0)return std::nullopt;
        return plain;
    }
    static std::string signHex(const std::string& msg,const Identity& id){
        unsigned char sig[64];
        crypto_sign_detached(sig,nullptr,(const unsigned char*)msg.data(),msg.size(),id.sk.data());
        return tuf::toHex(sig,64);
    }
    static bool fromHex(const std::string& hex,unsigned char* out,size_t n){
        size_t got=0;
        return hex.size()==n*2&&sodium_hex2bin(out,n,hex.data(),hex.size(),nullptr,&got,nullptr)==0&&got==n;
    }
    static bool verified(const std::string& msg,const std::string& sig,const std::string& pub){
        unsigned char s[64],k[32];
        return fromHex(sig,s,64)&&fromHex(pub,k,32)&&crypto_sign_verify_detached(s,(const unsigned char*)msg.data(),msg.size(),k)==0;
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
            auto m=me();m["visible"][n]=a[2]=="on";save(mePath(),m);
            try{run({"network-announce",n});}catch(const std::exception&){}   // show or hide at once; the next beat retries
            return m;
        }
        if(cmd=="network-friend"){
            auto n=net();check(a.size()>=5&&(a[4]=="add"||a[4]=="remove"),"Choose add or remove");
            auto m=me();auto& f=m["friends"];
            f.erase(std::remove_if(f.begin(),f.end(),[&](const json& x){return x.value("device","")==a[2];}),f.end());
            if(a[4]=="add")f.push_back({{"device",a[2]},{"name",a[3].substr(0,48)},{"network",n}});
            save(mePath(),m);return m;
        }
        if(cmd=="network-announce"){
            auto n=net();
            auto id=identity(n);check(id.has_value(),"This device has no key in that network");
            auto k=roomKey(n);auto room=roomOf(k,"Crane v2 presence");auto url=invites::point();
            auto m=me();
            if(!m["visible"].value(n,false)){crane::roomDelete(url,room,id->pub);return json{{"visible",false}};}
            std::string name=m["name"];
            json body{{"device",id->pub},{"name",name},{"time",now}};
            body["sig"]=signHex("crane-presence\n"+n+"\n"+id->pub+"\n"+name+"\n"+std::to_string(now),*id);
            crane::roomPut(url,room,id->pub,lock(body.dump(),k),120);
            return json{{"visible",true}};
        }
        if(cmd=="network-online"){
            auto n=net();
            auto k=roomKey(n);auto url=invites::point();
            auto entries=crane::roomList(url,roomOf(k,"Crane v2 presence"));
            auto allowed=speakers(n);
            auto mine=identity(n);
            json list=json::array();
            for(auto& [key,data]:entries){
                auto plain=unlock(data,k);if(!plain)continue;
                auto b=json::parse(*plain,nullptr,false);
                if(!b.is_object()||!b["device"].is_string()||!b["name"].is_string()||!b["time"].is_number_integer()||!b["sig"].is_string())continue;
                std::string device=b["device"],name=b["name"];int64_t t=b["time"];
                if(device!=key||!allowed.count(device)||std::llabs(now-t)>300)continue;
                if(!verified("crane-presence\n"+n+"\n"+device+"\n"+name+"\n"+std::to_string(t),b["sig"],device))continue;
                list.push_back({{"device",device},{"name",name.substr(0,48)},{"you",mine&&mine->pub==device}});
            }
            return list;
        }
        if(cmd=="network-dm-offer"){
            auto n=net();check(a.size()>=5,"Choose who and what");
            auto id=identity(n);check(id.has_value(),"This device has no key in that network");
            check(speakers(n).count(a[2]),"They're not in this network");
            unsigned char pk[32],curve[32];
            check(fromHex(a[2],pk,32)&&crypto_sign_ed25519_pk_to_curve25519(curve,pk)==0,"That device key is not valid");
            json body{{"from",id->pub},{"name",me()["name"]},{"net",n},{"code",a[3]},{"files",json::parse(a[4])},{"time",now}};
            auto text=body.dump();
            auto plain=json{{"body",text},{"sig",signHex("crane-offer\n"+text,*id)}}.dump();
            std::string sealed(crypto_box_SEALBYTES+plain.size(),'\0');
            crypto_box_seal((unsigned char*)sealed.data(),(const unsigned char*)plain.data(),plain.size(),curve);
            check(sealed.size()<=8000,"Too many names to list. Put the files in a folder and send that.");
            unsigned char r[12];randombytes_buf(r,sizeof r);
            crane::roomPut(invites::point(),roomOf(roomKey(n),"Crane v2 inbox "+a[2]),tuf::toHex(r,sizeof r),sealed,900);
            return json{{"sent",true}};
        }
        if(cmd=="network-inbox"){
            auto n=net();
            auto id=identity(n);if(!id)return json::array();
            auto k=roomKey(n);auto url=invites::point();auto room=roomOf(k,"Crane v2 inbox "+id->pub);
            auto entries=crane::roomList(url,room);
            json list=json::array();
            if(entries.empty())return list;
            unsigned char pk[32],cpk[32],csk[32];
            check(fromHex(id->pub,pk,32)&&crypto_sign_ed25519_pk_to_curve25519(cpk,pk)==0&&crypto_sign_ed25519_sk_to_curve25519(csk,id->sk.data())==0,"Damaged device key");
            auto allowed=speakers(n);
            for(auto& [key,data]:entries){
                crane::roomDelete(url,room,key);   // read once
                if(data.size()<=crypto_box_SEALBYTES)continue;
                std::string plain(data.size()-crypto_box_SEALBYTES,'\0');
                if(crypto_box_seal_open((unsigned char*)plain.data(),(const unsigned char*)data.data(),data.size(),cpk,csk)!=0)continue;
                auto env=json::parse(plain,nullptr,false);
                if(!env.is_object()||!env["body"].is_string()||!env["sig"].is_string())continue;
                auto b=json::parse(env["body"].get<std::string>(),nullptr,false);
                if(!b.is_object()||!b["from"].is_string()||!b["code"].is_string()||!b["time"].is_number_integer())continue;
                if(b.value("net","")!=n||!allowed.count(b["from"].get<std::string>())||std::llabs(now-b["time"].get<int64_t>())>900)continue;
                if(!verified("crane-offer\n"+env["body"].get<std::string>(),env["sig"],b["from"]))continue;
                b["network"]=n;list.push_back(b);
            }
            sodium_memzero(csk,sizeof csk);
            return list;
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
            {"catalog",catalog},{"current",rep.checkpointFresh(now)},{"suspended",rep.suspended()}};
    }

    // The Networks window: a sidebar of the networks on this device, like a chat app's server list, and the chosen
    // network's page. Creating and joining are their own pages. Invites move along in the background.
    module::Runner runner;
    using Clock=std::chrono::steady_clock;
    enum class Page{Network,Create,Join};
    struct Check{std::future<json> task;Clock::time_point next{};std::string error;};
    Page shown=Page::Join;
    std::string selected,wantTab,notice;
    json networks=json::array(),current;
    std::map<std::string,json> open_;          // open invites, by invite id
    std::map<std::string,Check> checks;
    std::future<json> listing;
    bool relist=true,chosen=false,reshow=false;
    int pageFrame=-10;                        // the last frame the tab was drawn
    // People: your name and settings, who is online, file offers to and from members.
    json mine=json{{"name",""},{"visible",json::object()},{"friends",json::array()}};
    std::map<std::string,json> online;        // network -> members online now
    std::future<json> meTask,onlineTask,inboxTask,beatTask;
    Clock::time_point nextOnline{},nextInbox{},nextBeat{};
    bool reme=true;
    std::vector<json> offers;                 // files members want to send you, waiting for your answer
    struct Send{std::mutex m;std::string to,status;std::atomic<bool> done{false};std::future<void> task;
        void set(std::string s){std::lock_guard l(m);status=std::move(s);}
        std::string get(){std::lock_guard l(m);return status;}};
    std::vector<std::shared_ptr<Send>> sends;
    std::shared_ptr<Send> receiving;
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
            }else if(cmd=="network-me"||cmd=="network-set-name"||cmd=="network-visibility"||cmd=="network-friend"){
                mine=result;runner.status.clear();
                if(cmd=="network-visibility")nextOnline={};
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
    bool isFriend(const std::string& device){for(auto& f:mine["friends"])if(text(f,"device")==device)return true;return false;}
    bool isOnline(const std::string& net,const std::string& device){
        if(auto it=online.find(net);it!=online.end())for(auto& p:it->second)if(text(p,"device")==device)return true;
        return false;
    }
    std::string nameOfPerson(const std::string& net,const std::string& device){
        if(auto it=online.find(net);it!=online.end())for(auto& p:it->second)if(text(p,"device")==device&&!text(p,"name").empty())return text(p,"name");
        for(auto& f:mine["friends"])if(text(f,"device")==device&&!text(f,"name").empty())return text(f,"name");
        return "";
    }
    // Background work for people: your settings, a heartbeat where you're visible, who's online, your inbox.
    void people(Clock::time_point now){
        if(reme&&!meTask.valid()){reme=false;meTask=std::async(std::launch::async,[this]{return run({"network-me"});});}
        if(ready(meTask))try{mine=meTask.get();snprintf(nameBuf,sizeof nameBuf,"%s",text(mine,"name").c_str());}catch(const std::exception&){}
        std::vector<std::string> nets;for(auto& n:networks)nets.push_back(text(n,"network"));
        if(!beatTask.valid()&&now>=nextBeat&&!nets.empty()){
            nextBeat=now+std::chrono::seconds(45);
            beatTask=std::async(std::launch::async,[this,nets]{
                for(auto& n:nets)try{run({"network-announce",n});}catch(const std::exception&){}
                return json();
            });
        }
        if(ready(beatTask))try{beatTask.get();}catch(const std::exception&){}
        // Who's online: the open network and your friends' networks, while the tab is showing.
        bool showing=ui::GetFrameCount()-pageFrame<=2||open;
        if(!onlineTask.valid()&&now>=nextOnline&&showing){
            std::set<std::string> want;
            if(!selected.empty())want.insert(selected);
            for(auto& f:mine["friends"])if(std::find(nets.begin(),nets.end(),text(f,"network"))!=nets.end())want.insert(text(f,"network"));
            if(!want.empty()){
                nextOnline=now+std::chrono::seconds(10);
                onlineTask=std::async(std::launch::async,[this,want]{
                    json out=json::object();
                    for(auto& n:want)try{out[n]=run({"network-online",n});}catch(const std::exception&){}
                    return out;
                });
            }
        }
        if(ready(onlineTask))try{auto got=onlineTask.get();for(auto& [n,list]:got.items())online[n]=list;}catch(const std::exception&){}
        // Your inbox: file offers from members, in every network, whether or not you're visible.
        if(!inboxTask.valid()&&now>=nextInbox&&!nets.empty()){
            nextInbox=now+std::chrono::seconds(8);
            inboxTask=std::async(std::launch::async,[this,nets]{
                json out=json::array();
                for(auto& n:nets)try{for(auto& o:run({"network-inbox",n}))out.push_back(o);}catch(const std::exception&){}
                return out;
            });
        }
        if(ready(inboxTask))try{for(auto& o:inboxTask.get())offers.push_back(o);}catch(const std::exception&){}
        // The package list for the open network.
        if(!selected.empty()&&!runner.busy()&&pkgFor!=selected&&shown==Page::Network){pkgFor=selected;runner.send({"network-packages",selected});}
    }
    // Sends files to one member: a private session, its code in their inbox, approval when they join, the offer.
    void sendTo(const std::string& net,const std::string& device,const std::string& who,bool folder){
        auto s=std::make_shared<Send>();s->to=who.empty()?"a member":who;s->set("Choosing...");
        sends.push_back(s);
        auto from=myName();
        s->task=std::async(std::launch::async,[this,s,net,device,folder,from]{
            std::string session;
            try{
                auto paths=module::pickPaths(folder,folder?"Choose a folder to send":"Choose files to send");
                if(paths.empty()){s->set("");s->done=true;return;}
                json list=json::array(),names=json::array();double bytes=0;
                for(auto& p:paths){
                    list.push_back(utf8(p));
                    std::error_code e;auto n=fs::is_regular_file(p,e)?fs::file_size(p,e):0;bytes+=double(n);
                    if(names.size()<20)names.push_back({{"name",utf8(p.filename())},{"bytes",n},{"folder",fs::is_directory(p,e)}});
                }
                s->set("Connecting...");
                session=engineCall("group-host",{{"name",from},{"ice",crane::DefaultIce}}).at("session").get<std::string>();
                auto row=[&]{
                    for(auto& r:engineCall("group-list",json::object()).at("sessions"))if(r.value("session","")==session)return r;
                    throw std::runtime_error("The connection closed");
                };
                std::string code;
                for(int i=0;i<300&&code.empty();++i){
                    check(!invites::quitting,"Crane is closing");
                    auto r=row();
                    if(!r.value("error","").empty())throw std::runtime_error(r.value("error",""));
                    code=r.value("code","");
                    if(code.empty())std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                check(!code.empty(),"Could not start a connection");
                json what{{"items",names},{"count",paths.size()},{"bytes",bytes}};
                run({"network-dm-offer",net,device,code,what.dump()});
                s->set("Waiting for "+s->to+" to accept...");
                auto until=Clock::now()+std::chrono::minutes(15);
                for(;;){
                    check(!invites::quitting,"Crane is closing");
                    check(Clock::now()<until,s->to+" didn't answer");
                    auto r=row();
                    auto phase=r.value("phase","");
                    if(!r.value("error","").empty())throw std::runtime_error(r.value("error",""));
                    if(phase=="approval")engineCall("group-approve",{{"session",session},{"confirm",true}});
                    else if(phase=="online")break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                }
                s->set("Sending...");
                auto delivery=engineCall("group-offer",{{"paths",list},{"sessions",json::array({session})}}).at("delivery").get<std::string>();
                for(;;){
                    check(!invites::quitting,"Crane is closing");
                    auto st=engineCall("group-status",{{"delivery",delivery}});
                    auto& rec=st.at("recipients");
                    if(!rec.empty()){
                        auto state=rec[0].value("state","");
                        double done=rec[0].value("done",0.0),total=rec[0].value("total",0.0);
                        if(state=="declined"){s->set(s->to+" declined the files");break;}
                        if(st.value("finished",false)){s->set(state=="completed"?"Sent to "+s->to:"Not sent ("+state+")");break;}
                        if(total>0){char b[64];snprintf(b,sizeof b,"Sending... %.0f%%",100*done/total);s->set(b);}
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                }
            }catch(const std::exception& e){s->set(e.what());}
            if(!session.empty())try{engineCall("group-close",{{"session",session}});}catch(const std::exception&){}
            s->done=true;
        });
    }
    // Accepting an offer: join their private session, then take the files into the received cache.
    void acceptOffer(const json& o){
        auto s=std::make_shared<Send>();s->to=text(o,"name");s->set("Connecting...");
        receiving=s;
        auto code=text(o,"code"),from=myName();
        s->task=std::async(std::launch::async,[this,s,code,from]{
            try{
                try{engineCall("join",{{"code",code},{"name",from},{"ice",crane::DefaultIce}});}
                catch(const std::exception& e){
                    if(std::string(e.what()).find("already open")!=std::string::npos)
                        throw std::runtime_error("Close your current connection on the Home tab, then accept again.");
                    throw;
                }
                auto until=Clock::now()+std::chrono::minutes(2);
                for(;;){
                    check(!invites::quitting,"Crane is closing");
                    check(Clock::now()<until,"The files didn't arrive. Ask them to send again.");
                    for(auto& j:engineCall("jobs",{{"state","offered"},{"limit",20}}).at("jobs"))
                        if(j.value("direction","")=="in"){
                            engineCall("accept",{{"job",j.at("id")},{"confirm",true}});
                            s->set("Receiving from "+(s->to.empty()?std::string("a member"):s->to)+". The files appear under Received cache on the Home tab.");
                            s->done=true;return;
                        }
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                }
            }catch(const std::exception& e){s->set(e.what());}
            s->done=true;
        });
    }
    // The right-click menu on a person, wherever they appear.
    void personMenu(const std::string& net,const std::string& device,const std::string& who,bool me){
        if(!ui::BeginPopupContextItem(("person"+net+device).c_str()))return;
        ui::TextDisabled("%s",who.empty()?("Member "+device.substr(0,8)).c_str():who.c_str());
        ui::Separator();
        if(ui::MenuItem("Send files...",nullptr,false,!me))sendTo(net,device,who,false);
        if(ui::MenuItem("Send a folder...",nullptr,false,!me))sendTo(net,device,who,true);
        bool fr=isFriend(device);
        if(ui::MenuItem(fr?"Remove friend":"Add friend",nullptr,false,!me&&!runner.busy()))
            runner.send({"network-friend",net,device,who.empty()?"Member "+device.substr(0,8):who,fr?"remove":"add"});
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
        if(ui::Selectable("##person",false,ImGuiSelectableFlags_AllowDoubleClick,{0,h})&&ui::IsMouseDoubleClicked(0)&&!me)sendTo(net,device,who,false);
        if(ui::IsItemHovered()&&!me)ui::SetTooltip("Right-click to send files or add a friend");
        personMenu(net,device,who,me);
        ui::PopID();
        auto* dl=ui::GetWindowDrawList();
        badge({pos.x+h/2,pos.y+h/2},h*.42f,device,label);
        dl->AddCircleFilled({pos.x+h*.85f,pos.y+h*.85f},h*.17f,ui::GetColorU32(ImGuiCol_WindowBg));
        dl->AddCircleFilled({pos.x+h*.85f,pos.y+h*.85f},h*.12f,on?IM_COL32(35,165,90,255):IM_COL32(128,132,142,255));
        if(me)label+=" (you)";
        dl->AddText({pos.x+h+.5f*em,pos.y+(h-em)/2},ui::GetColorU32(ImGuiCol_Text),label.c_str());
        float x=pos.x+h+.5f*em+ui::CalcTextSize(label.c_str()).x+.6f*em;
        std::string extra=std::string(tag)+(isFriend(device)?(*tag?"  friend":"friend"):"");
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
        // Files members want to send you, and your own sends: a small window in the corner.
        bool sending=false;for(auto& x:sends)if(!x->get().empty())sending=true;
        if(!offers.empty()||sending||(receiving&&!receiving->get().empty())){
            auto* vp=ui::GetMainViewport();
            float lift=ui::GetFrameCount()-pageFrame>2&&waitingAny()?6*ui::GetFontSize():0;
            ui::SetNextWindowPos({vp->WorkPos.x+vp->WorkSize.x-12,vp->WorkPos.y+vp->WorkSize.y-12-lift},ImGuiCond_Always,{1,1});
            ui::SetNextWindowSizeConstraints({ui::GetFontSize()*20,0},{ui::GetFontSize()*30,ui::GetFontSize()*30});
            if(ui::Begin("Files",nullptr,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings)){
                for(size_t i=0;i<offers.size();){
                    auto o=offers[i];
                    auto who=text(o,"name");if(who.empty())who="A member";
                    auto files=o.value("files",json::object());
                    int count=files.value("count",0);
                    ui::PushID((int)i);
                    ui::TextWrapped("%s (%s) wants to send you %d item%s, %s",who.c_str(),nameFor(text(o,"network")).c_str(),
                        count,count==1?"":"s",sizeText(files.value("bytes",0.0)).c_str());
                    for(auto& it:files.value("items",json::array()))ui::TextDisabled("  %s%s",text(it,"name").c_str(),it.value("folder",false)?"  (folder)":"");
                    bool accept=ui::Button("Accept");ui::SameLine();bool decline=ui::Button("Decline");
                    ui::PopID();ui::Separator();
                    if(accept){acceptOffer(o);offers.erase(offers.begin()+i);continue;}
                    if(decline){offers.erase(offers.begin()+i);continue;}
                    ++i;
                }
                for(size_t i=0;i<sends.size();){
                    auto st=sends[i]->get();
                    if(st.empty()){
                        if(sends[i]->done&&ready(sends[i]->task)){sends.erase(sends.begin()+i);continue;}
                        ++i;continue;
                    }
                    ui::PushID(sends[i].get());
                    ui::TextWrapped("To %s: %s",sends[i]->to.c_str(),st.c_str());
                    bool gone=sends[i]->done&&ui::SmallButton("OK");
                    ui::PopID();
                    if(gone&&ready(sends[i]->task)){sends.erase(sends.begin()+i);continue;}
                    ++i;
                }
                if(receiving&&!receiving->get().empty()){
                    ui::TextWrapped("%s",receiving->get().c_str());
                    if(receiving->done&&ready(receiving->task)&&ui::SmallButton("OK##recv"))receiving.reset();
                }
            }
            ui::End();
        }
        if(!open)return;   // a host without tabs: the floating window
        float em=ui::GetFontSize();
        ui::SetNextWindowSize({60*em,38*em},ImGuiCond_FirstUseEver);
        if(ui::Begin("Networks",&open,ImGuiWindowFlags_NoSavedSettings))body();
        ui::End();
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
            if(sideItem(id.c_str(),id,name,shown==Page::Network&&selected==id,waitingOn(id)))select(id);
            if(ui::IsItemHovered())ui::SetTooltip("%s\n%s",name.c_str(),n.value("owner",false)?"You own this network":"Member");
        }
        if(networks.empty())ui::TextDisabled("None yet");
        ui::Spacing();ui::Separator();ui::Spacing();
        if(sideItem("+ Create a network","","",shown==Page::Create,false))shown=Page::Create;
        bool joining=false;for(auto& [k,r]:open_)if(text(r,"role")=="joiner")joining=true;
        if(sideItem("> Join with a code","","",shown==Page::Join,joining))shown=Page::Join;
        if(!mine["friends"].empty()){
            ui::Spacing();ui::Separator();ui::Spacing();
            ui::TextDisabled("FRIENDS");ui::Spacing();
            for(auto& f:mine["friends"]){
                auto net=text(f,"network"),device=text(f,"device");
                auto who=nameOfPerson(net,device);
                personRow(net,device,who.empty()?text(f,"name"):who,"",false);
            }
        }
        // You, at the bottom: the name members see.
        float em2=ui::GetFontSize();
        ui::SetCursorPosY(std::max(ui::GetCursorPosY(),ui::GetWindowHeight()-3.2f*em2));
        ui::Separator();
        {
            auto pos=ui::GetCursorScreenPos();float h=2*em2;
            if(ui::Selectable("##you",false,0,{0,h}))ui::OpenPopup("Your name");
            if(ui::IsItemHovered())ui::SetTooltip("The name members see when you're visible or send them files");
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
        else networkPage();
        if(!runner.status.empty()&&runner.status!="Ready"){ui::Spacing();line(runner.status);}
        ui::EndChild();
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
            if(ui::IsItemHovered())ui::SetTooltip("Off by default. You still see who's online and can receive files either way.");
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
            if(current.contains("current")&&!current.value("current",true))line("This copy is out of date. Ask the owner to send updates.");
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
                    ui::BeginChild("posts",{0,-7*em},ImGuiChildFlags_Borders);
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
            ui::SeparatorText("Keep in sync");
            note("When you're connected to someone in Crane, send them this network's latest changes.");
            ui::BeginDisabled(runner.busy());
            button("Send updates",{"network-send",selected});ui::SameLine();
            button("Get received updates",{"network-receive",selected});
            ui::EndDisabled();
            ui::EndTabItem();
        }
        if(tab("Members")){
            ui::Spacing();
            ui::SetNextItemWidth(std::min(22*em,ui::GetContentRegionAvail().x));
            ui::InputTextWithHint("##search","Search members",search,sizeof search);
            ui::SameLine();ui::TextDisabled("%d online",(int)online[selected].size());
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
                    note("Packages you've published with Studio or installed with the Packages tab can be shared here. Members get the ones you published straight from this computer, while Crane is open.");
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
