#pragma once
// Friends, messages and files between them, and the live connection that keeps networks up to date.
//
// Every profile has one personal key. Friends know each other by it, whichever network they met in or even without one.
// Anything for a person goes to their inbox on the meeting point (rendezvous/src/index.js): signed by the sender's key,
// sealed to the receiver's, and held for up to 30 days if they are away. Files don't go through it. The sender's Crane
// serves them with a code (net/share.hpp) that travels in the message, and the receiver reads them directly from there.
//
// A network's hub carries what members should see at once: the signed history (its "board"), who is online, and friend
// requests between members. All of it is sealed with a key only holders of the network's history can make.
#include "shared.hpp"
#include "share.hpp"
#include "mailbox.hpp"
#include "crane.hpp"
#include <zlib.h>
#include <atomic>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace console::social {
using Clock=std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t MaxText=4000,MaxChat=5000,MaxFiles=30000,MaxFriends=500;
constexpr int64_t FilesKept=30*86400;

inline std::string randomHex(size_t n=12){std::string b(n,'\0');randombytes_buf(b.data(),n);return tuf::toHex((const unsigned char*)b.data(),n);}
inline bool isKey(const std::string& s){return s.size()==64&&s.find_first_not_of("0123456789abcdef")==s.npos;}
inline bool isId(const std::string& s){return s.size()>=8&&s.size()<=64&&s.find_first_not_of("0123456789abcdef")==s.npos;}
inline bool fromHex(const std::string& hex,unsigned char* out,size_t n){
    size_t got=0;
    return hex.size()==n*2&&sodium_hex2bin(out,n,hex.data(),hex.size(),nullptr,&got,nullptr)==0&&got==n;
}
inline std::string str(const json& j,const char* k){return j.is_object()&&j.contains(k)&&j[k].is_string()?j[k].get<std::string>():std::string();}
inline int64_t num(const json& j,const char* k){return j.is_object()&&j.contains(k)&&j[k].is_number()?j[k].get<int64_t>():0;}
// Names and texts from other people: never longer than we would send, and no control characters.
inline std::string tidy(std::string s,size_t most,bool lines=false){
    for(auto& c:s)if((unsigned char)c<32&&!(lines&&c=='\n'))c=' ';
    if(s.size()>most){while(most&&((unsigned char)s[most]&0xc0)==0x80)--most;s.resize(most);}
    return s;
}

struct Key {
    std::string pub;
    std::array<unsigned char,64> sk{};
    ~Key(){sodium_memzero(sk.data(),sk.size());}
    std::string sign(const std::string& m) const {
        unsigned char sig[64];crypto_sign_detached(sig,nullptr,(const unsigned char*)m.data(),m.size(),sk.data());return tuf::toHex(sig,64);
    }
};
inline bool verified(const std::string& msg,const std::string& sig,const std::string& pub){
    unsigned char s[64],k[32];
    return fromHex(sig,s,64)&&fromHex(pub,k,32)&&crypto_sign_verify_detached(s,(const unsigned char*)msg.data(),msg.size(),k)==0;
}
// A signed message only `to` can open.
inline std::string sealTo(const std::string& to,const Key& from,const json& body){
    unsigned char pk[32],curve[32];
    check(fromHex(to,pk,32)&&crypto_sign_ed25519_pk_to_curve25519(curve,pk)==0,"That isn't a valid person");
    auto text=body.dump(-1,' ',false,json::error_handler_t::replace);
    auto plain=json{{"from",from.pub},{"body",text},{"sig",from.sign("crane-pm\n"+to+"\n"+text)}}.dump();
    std::string out(crypto_box_SEALBYTES+plain.size(),'\0');
    crypto_box_seal((unsigned char*)out.data(),(const unsigned char*)plain.data(),plain.size(),curve);
    check(out.size()<=16*1024,"That message is too long");
    return out;
}
struct Letter { std::string from; json body; };
inline std::optional<Letter> openWith(const Key& me,const std::string& sealed){
    unsigned char pk[32],cpk[32],csk[32];
    if(sealed.size()<=crypto_box_SEALBYTES||!fromHex(me.pub,pk,32)||crypto_sign_ed25519_pk_to_curve25519(cpk,pk)!=0||
       crypto_sign_ed25519_sk_to_curve25519(csk,me.sk.data())!=0)return std::nullopt;
    std::string plain(sealed.size()-crypto_box_SEALBYTES,'\0');
    bool ok=crypto_box_seal_open((unsigned char*)plain.data(),(const unsigned char*)sealed.data(),sealed.size(),cpk,csk)==0;
    sodium_memzero(csk,sizeof csk);
    if(!ok)return std::nullopt;
    auto e=json::parse(plain,nullptr,false);
    auto from=str(e,"from"),body=str(e,"body");
    if(!isKey(from)||!verified("crane-pm\n"+me.pub+"\n"+body,str(e,"sig"),from))return std::nullopt;
    auto j=json::parse(body,nullptr,false);
    if(!j.is_object())return std::nullopt;
    return Letter{from,j};
}
inline std::string unbase64(const std::string& text){
    std::string out(text.size(),'\0');size_t n=0;
    if(sodium_base642bin((unsigned char*)out.data(),out.size(),text.data(),text.size(),nullptr,&n,nullptr,sodium_base64_VARIANT_ORIGINAL)!=0)return {};
    out.resize(n);return out;
}
inline std::string base64(const std::string& data){
    std::string out(sodium_base64_encoded_len(data.size(),sodium_base64_VARIANT_ORIGINAL),'\0');
    sodium_bin2base64(out.data(),out.size(),(const unsigned char*)data.data(),data.size(),sodium_base64_VARIANT_ORIGINAL);
    out.pop_back();return out;
}

// What the module's network side offers this one.
struct Hooks {
    std::function<json(const Args&)> local;                                       // one command on this computer
    std::function<std::unique_ptr<Key>(const std::string& net)> device;           // this device's key in a network, if any
    std::function<std::set<std::string>(const std::string& net)> speakers;        // every key that may speak for a member
    std::function<std::array<unsigned char,32>(const std::string& net)> roomKey;
    std::function<json()> me;                                                     // {name, visible:{net:bool}}
    std::function<bool(const std::string& net)> owns;
};

class People {
public:
    fs::path home,engine,dir;
    Hooks hooks;
    std::atomic<bool>& quitting;
    People(fs::path h,fs::path e,Hooks k,std::atomic<bool>& q):home(std::move(h)),engine(std::move(e)),dir(home/"people"),hooks(std::move(k)),quitting(q){}

    // ---- what is kept: <home>/people/me.key, people.json, chat/<friend>.json, shares/<message>.json ----
    Key key(){
        std::lock_guard l(files);
        if(own)return *own;
        auto file=dir/"me.key";
        if(!fs::exists(file)){
            Lease lease=hold();
            if(!fs::exists(file)){fs::create_directories(dir);release::KeyPair::generate().save(file);}
        }
        auto k=release::KeyPair::load(file);
        Key out;out.pub=tuf::toHex(k.pk,32);std::copy_n(k.sk,64,out.sk.begin());
        own=out;return out;
    }
    // The key with three check bytes, so a mistyped code is noticed.
    static std::string codeOf(const std::string& pub){
        unsigned char k[32],sum[32];check(fromHex(pub,k,32),"Invalid key");
        crypto_generichash(sum,32,k,32,nullptr,0);
        return crane::codeText("friend",std::string((char*)k,32)+std::string((char*)sum,3));
    }
    static std::string keyOf(const std::string& code){
        auto raw=crane::codeBytes("friend",35,code);
        if(raw.empty())return {};
        auto pub=tuf::toHex((const unsigned char*)raw.data(),32);
        return crane::codeText("friend",raw)==codeOf(pub)?pub:"";
    }
    // Only a missing file counts as empty. One that can't be read just now must never be replaced by an empty one.
    static json kept(const fs::path& p,size_t most,json empty){
        for(int tries=0;;++tries)try{
            if(!fs::exists(p))return empty;
            auto j=json::parse(read(p,most));check(j.type()==empty.type(),"Damaged file: "+utf8(p));return j;
        }catch(const std::exception&){if(tries>=50)throw;std::this_thread::sleep_for(20ms);}
    }
    json state(){
        json j;
        j=kept(dir/"people.json",32<<20,json::object());
        for(auto k:{"friends","in","out","outbox","shares","gets","ignored"})if(!j.contains(k)||!j[k].is_array())j[k]=json::array();
        if(!j.contains("hubs")||!j["hubs"].is_object())j["hubs"]=json::object();
        return j;
    }
    // Reads, changes and saves people.json while nobody else does. Other Crane processes on this profile included.
    template<class F> auto change(F&& f){
        std::lock_guard l(files);
        Lease lease=hold();
        auto j=state();auto before=j.dump();
        if constexpr(std::is_void_v<decltype(f(j))>){f(j);if(j.dump()!=before)save(dir/"people.json",j);}
        else{auto r=f(j);if(j.dump()!=before)save(dir/"people.json",j);return r;}
    }
    json chat(const std::string& who){
        check(isKey(who),"Choose a friend");
        std::lock_guard l(files);
        return kept(dir/"chat"/(who+".json"),64<<20,json::array());
    }
    // Only inside change(): chats share its lock.
    void saveChat(const std::string& who,json list){
        if(list.size()>MaxChat)list.erase(list.begin(),list.begin()+ptrdiff_t(list.size()-MaxChat));
        fs::create_directories(dir/"chat");save(dir/"chat"/(who+".json"),list);
        ++chats;
    }
    template<class F> bool changeMessage(const std::string& who,const std::string& id,F&& f){
        auto list=chat(who);
        for(auto& m:list)if(str(m,"id")==id){f(m);saveChat(who,std::move(list));return true;}
        return false;
    }
    static json* find(json& list,const char* key,const std::string& value){
        for(auto& x:list)if(str(x,key)==value)return &x;
        return nullptr;
    }
    static void drop(json& list,const char* key,const std::string& value){
        for(size_t i=list.size();i-->0;)if(str(list[i],key)==value)list.erase(i);
    }
    json* friendIn(json& s,const std::string& id){return find(s["friends"],"id",id);}
    std::string myName(){return tidy(str(hooks.me(),"name"),48);}

    // ---- sending ----
    static std::string point(){
        auto url=crane::meetingPoint();
        check(!url.empty(),"Friends and messages need Crane's meeting point, which is turned off here.");
        return url;
    }
    // Everything goes through the outbox, so what can't leave now leaves later.
    void post(json& s,const std::string& to,json body){s["outbox"].push_back({{"to",to},{"body",std::move(body)}});}
    json letter(const char* kind,json more=json::object()){
        json b{{"k",kind},{"id",randomHex()},{"time",std::time(nullptr)},{"name",myName()}};
        b.update(more);return b;
    }
    // Delivers what waits. Returns the reason when something had to stay.
    std::string flush(){
        std::lock_guard once(flushing);
        std::string trouble,base;
        try{base=point();}catch(const std::exception& e){return e.what();}
        auto me=key();
        auto waiting=state()["outbox"];
        for(auto& item:waiting){
            if(quitting)break;
            auto to=str(item,"to");auto body=item["body"];auto net=str(body,"net");
            bool viaNetwork=item.value("hub",false),gone=false;
            try{
                std::string path="/v1/inbox/"+to;
                if(viaNetwork)path="/v1/hub/"+hubOf(hooks.roomKey(net));
                auto sealed=sealTo(to,me,body);
                auto r=crane::web("POST",base+path,&sealed,20,quitting);
                if(r.status!=201){
                    trouble=r.status==507?"Their inbox is full. They need to open Crane before you can send more.":"Could not reach the meeting point. Crane will try again.";
                    gone=r.status==413;
                    if(!gone)continue;
                }
            }catch(const std::exception& e){trouble=e.what();gone=true;}   // it can never be sent
            change([&](json& s){
                for(size_t i=0;i<s["outbox"].size();++i)if(str(s["outbox"][i]["body"],"id")==str(body,"id")){s["outbox"].erase(i);break;}
                auto k=str(body,"k");
                if(k=="msg"||k=="files")changeMessage(to,str(body,"id"),[&](json& m){m[gone?"failed":"sent"]=true;});
            });
        }
        return trouble;
    }

    // ---- friends ----
    json request(const std::string& to,const std::string& net={},const std::string& who={}){
        auto me=key();
        json r=change([&](json& s){
            if(net.empty()){
                check(isKey(to),"Check the friend code. It starts with friend- and has 56 more characters");
                check(to!=me.pub,"That's your own code. Send it to a friend, or enter theirs");
                check(!friendIn(s,to),"You're already friends");
                drop(s["ignored"],"id",to);
                // They asked first: this is a yes.
                if(auto* in=find(s["in"],"id",to)){auto rid=str(*in,"rid");accept(s,*in);drop(s["in"],"rid",rid);return json{{"friends",true}};}
            }else{
                auto d=hooks.device(net);check(bool(d),"This device has no key in that network");
                check(d->pub!=to,"That's you");
                check(hooks.speakers(net).count(to),"They're not in this network any more");
                for(auto& f:s["friends"])check(!f.contains("devices")||str(f["devices"],net.c_str())!=to,"You're already friends");
                for(auto& x:s["in"])if(str(x,"device")==to&&str(x,"net")==net){auto copy=x;accept(s,copy);drop(s["in"],"rid",str(copy,"rid"));return json{{"friends",true}};}
            }
            for(auto& x:s["out"])if(str(x,"to")==to)return json{{"rid",x["rid"]},{"waiting",true}};
            check(s["friends"].size()+s["out"].size()<MaxFriends,"You have too many friends and open requests");
            auto rid=randomHex();
            json b=letter("req",{{"rid",rid}});
            if(!net.empty()){auto d=hooks.device(net);b["net"]=net;b["device"]=d->pub;b["dsig"]=d->sign("crane-friend\n"+net+"\n"+me.pub);}
            s["out"].push_back({{"rid",rid},{"to",to},{"net",net},{"name",tidy(who,48)},{"time",std::time(nullptr)}});
            post(s,to,b);
            if(!net.empty())s["outbox"].back()["hub"]=true;
            return json{{"rid",rid},{"waiting",true}};
        });
        if(auto t=flush();!t.empty())r["trouble"]=t;
        return r;
    }
    void accept(json& s,const json& in){
        auto id=str(in,"id"),net=str(in,"net");
        json more{{"rid",str(in,"rid")}};
        if(!net.empty())if(auto d=hooks.device(net))more["device"]=d->pub;
        befriend(s,id,str(in,"name"),net,str(in,"device"));
        post(s,id,letter("yes",more));
    }
    void befriend(json& s,const std::string& id,const std::string& name,const std::string& net,const std::string& device){
        auto* f=friendIn(s,id);
        if(!f){s["friends"].push_back({{"id",id},{"name",""},{"since",std::time(nullptr)},{"unread",0},{"devices",json::object()}});f=&s["friends"].back();}
        if(!name.empty())(*f)["name"]=name;
        if(!net.empty()&&isKey(device))(*f)["devices"][net]=device;
        drop(s["in"],"id",id);drop(s["out"],"to",id);
        if(!device.empty())drop(s["out"],"to",device);
    }
    json answer(const std::string& rid,bool yes){
        change([&](json& s){
            auto* in=find(s["in"],"rid",rid);check(in,"That request is gone");
            auto copy=*in;
            if(yes)accept(s,copy);
            else if(!find(s["ignored"],"id",str(copy,"id")))s["ignored"].push_back({{"id",str(copy,"id")}});   // they aren't told
            drop(s["in"],"rid",rid);
        });
        flush();return view();
    }
    json cancel(const std::string& rid){change([&](json& s){drop(s["out"],"rid",rid);});return view();}
    json remove(const std::string& id){
        change([&](json& s){
            check(friendIn(s,id),"You're not friends");
            drop(s["friends"],"id",id);drop(s["gets"],"friend",id);endShares(s,id);
            post(s,id,letter("end"));
        });
        flush();return view();
    }
    json view(){
        auto s=state();auto me=key();
        return {{"id",me.pub},{"code",codeOf(me.pub)},{"name",myName()},{"friends",s["friends"]},{"in",s["in"]},{"out",s["out"]},{"waiting",s["outbox"].size()}};
    }

    // ---- messages and files ----
    json say(const std::string& who,std::string text){
        while(!text.empty()&&(text.back()=='\n'||text.back()==' '))text.pop_back();
        check(!text.empty(),"Write a message first");
        check(text.size()<=MaxText,"That message is too long. Split it, or send it as a file");
        auto b=letter("msg",{{"text",tidy(text,MaxText,true)}});
        add(who,b,{{"id",b["id"]},{"me",true},{"time",b["time"]},{"text",b["text"]}});
        auto t=flush();json r{{"id",b["id"]}};if(!t.empty())r["trouble"]=t;return r;
    }
    void add(const std::string& who,const json& body,const json& mine){
        change([&](json& s){
            check(friendIn(s,who),"You can only write to friends");
            auto list=chat(who);list.push_back(mine);saveChat(who,std::move(list));
            post(s,who,body);
        });
    }
    json sendFiles(const std::string& who,const std::vector<fs::path>& paths){
        check(!paths.empty(),"Choose something to send");
        json files=json::array(),folders=json::array(),items=json::array();uint64_t total=0;
        std::set<std::string> names;
        auto addFile=[&](const fs::path& p,const std::string& rel){
            check(crane::safePath(rel),"This name can't be sent: "+rel);
            check(files.size()+folders.size()<MaxFiles,"That's too many files at once. Zip them first");
            uint64_t n=fs::file_size(p);total+=n;
            files.push_back({{"path",rel},{"size",n},{"from",utf8(p)},{"stamp",stampOf(p)}});return n;
        };
        for(auto given:paths){
            auto p=fs::absolute(given).lexically_normal();
            if(p.filename().empty())p=p.parent_path();
            check(fs::exists(p),"Cannot find "+utf8(p));
            auto name=utf8(p.filename());check(names.insert(name).second,"Two of these have the same name: "+name);
            uint64_t before=total;bool folder=fs::is_directory(p);
            if(!folder)addFile(p,name);
            else{
                check(crane::safePath(name),"This name can't be sent: "+name);folders.push_back(name);
                for(auto it=fs::recursive_directory_iterator(p);it!=fs::recursive_directory_iterator();++it){
                    if(it->is_symlink()){it.disable_recursion_pending();continue;}
                    auto rel=utf8(it->path().lexically_relative(p.parent_path()));
                    std::replace(rel.begin(),rel.end(),'\\','/');
                    if(it->is_directory()){check(crane::safePath(rel),"This name can't be sent: "+rel);folders.push_back(rel);}
                    else if(it->is_regular_file())addFile(it->path(),rel);
                }
            }
            if(items.size()<20)items.push_back({{"name",tidy(name,120)},{"bytes",total-before},{"folder",folder}});
        }
        auto code=crane::newPackageCode(randomHex(32));
        json meta{{"count",files.size()},{"top",paths.size()},{"bytes",total},{"items",items}};
        auto b=letter("files",{{"files",meta}});b["files"]["code"]=code;
        auto id=str(b,"id");
        fs::create_directories(dir/"shares");
        save(dir/"shares"/(id+".json"),{{"friend",who},{"files",files},{"folders",folders}});
        try{
            check(json{{"files",files},{"folders",folders}}.dump().size()<(15u<<20),"That's too many files at once. Zip them first");
            add(who,b,{{"id",id},{"me",true},{"time",b["time"]},{"files",meta}});
        }catch(...){std::error_code e;fs::remove(dir/"shares"/(id+".json"),e);throw;}
        change([&](json& s){s["shares"].push_back({{"id",id},{"friend",who},{"code",code},{"time",std::time(nullptr)}});});
        auto t=flush();json r{{"id",id}};if(!t.empty())r["trouble"]=t;return r;
    }
    void endShare(json& s,const std::string& id){
        drop(s["shares"],"id",id);
        if(isId(id)){std::error_code e;fs::remove(dir/"shares"/(id+".json"),e);}
    }
    void endShares(json& s,const std::string& who){
        std::vector<std::string> ids;for(auto& x:s["shares"])if(str(x,"friend")==who)ids.push_back(str(x,"id"));
        for(auto& id:ids)endShare(s,id);
    }
    // Accept files from a friend. They arrive in the background, now or once that friend is online.
    void take(const std::string& who,const std::string& id){
        change([&](json& s){
            bool ok=changeMessage(who,id,[](json& m){
                check(!m.value("me",false)&&m.contains("files"),"There is nothing to download");
                check(str(m["files"],"state").empty(),"You already answered this");
                m["files"]["state"]="get";
            });
            check(ok,"That message is gone");
            s["gets"].push_back({{"friend",who},{"id",id}});
        });
    }
    // Yours: stop offering them. Theirs: decline, or give up a download.
    void stop(const std::string& who,const std::string& id){
        change([&](json& s){
            bool mine=false;
            changeMessage(who,id,[&](json& m){
                mine=m.value("me",false);
                if(m.contains("files")&&str(m["files"],"state")!="done"&&str(m["files"],"state")!="taken")m["files"]["state"]="stopped";
            });
            drop(s["gets"],"id",id);
            if(mine)endShare(s,id);
            post(s,who,letter("stop",{{"of",id}}));
        });
        flush();
    }
    void markRead(const std::string& who){change([&](json& s){if(auto* f=friendIn(s,who))(*f)["unread"]=0;});}

    // ---- a letter arrived ----
    void receive(const Letter& l,const std::string& net={}){
        auto& b=l.body;auto kind=str(b,"k"),id=str(b,"id"),name=tidy(str(b,"name"),48);
        auto me=key();
        if(l.from==me.pub||!isId(id))return;
        if(kind=="here"||kind=="bye"){
            bool known=false,back=false;
            auto s=state();known=friendIn(s,l.from)!=nullptr;
            if(!known)return;
            {std::lock_guard g(live);if(kind=="here"){back=b.value("ask",false);seen[l.from]=Clock::now();}else seen.erase(l.from);}
            if(back)whisper(l.from,"here",false);
            return;
        }
        change([&](json& s){
            auto* f=friendIn(s,l.from);
            if(f&&!name.empty())(*f)["name"]=name;
            if(kind=="req"){
                auto rid=str(b,"rid"),device=str(b,"device");
                if(!isId(rid))return;
                if(!net.empty()){   // from a member: their device key vouches for the personal one
                    if(str(b,"net")!=net||!hooks.speakers(net).count(device)||!verified("crane-friend\n"+net+"\n"+l.from,str(b,"dsig"),device))return;
                }else device.clear();
                json in{{"rid",rid},{"id",l.from},{"name",name},{"time",std::time(nullptr)},{"net",net},{"device",device}};
                bool crossed=false;
                for(auto& x:s["out"])if(str(x,"to")==l.from||(!device.empty()&&str(x,"to")==device))crossed=true;
                if(f||crossed)return accept(s,in);
                if(find(s["ignored"],"id",l.from)||find(s["in"],"rid",rid))return;
                drop(s["in"],"id",l.from);
                if(s["in"].size()<100)s["in"].push_back(in);
            }else if(kind=="yes"){
                auto* out=find(s["out"],"rid",str(b,"rid"));if(!out)return;
                auto net2=str(*out,"net"),to=str(*out,"to");
                if(net2.empty()&&to!=l.from)return;   // a code names exactly one person
                befriend(s,l.from,name.empty()?str(*out,"name"):name,net2,net2.empty()?"":to);
                drop(s["out"],"rid",str(b,"rid"));
            }else if(!f)return;                       // the rest is between friends
            else if(kind=="end"){drop(s["friends"],"id",l.from);drop(s["gets"],"friend",l.from);endShares(s,l.from);}
            else if(kind=="msg"||kind=="files"){
                auto list=chat(l.from);
                if(!find(list,"id",id)){
                    json m{{"id",id},{"me",false},{"time",std::time(nullptr)}};
                    if(kind=="msg")m["text"]=tidy(str(b,"text"),MaxText,true);
                    else{
                        if(!b.contains("files")||!b["files"].is_object()||crane::cleanPackageCode(str(b["files"],"code")).empty())return;
                        auto& x=b["files"];
                        json items=json::array();
                        if(x.contains("items")&&x["items"].is_array())for(auto& i:x["items"])if(items.size()<20)
                            items.push_back({{"name",tidy(str(i,"name"),120)},{"bytes",std::max<int64_t>(0,num(i,"bytes"))},{"folder",i.value("folder",false)}});
                        m["files"]={{"count",num(x,"count")},{"top",num(x,"top")},{"bytes",std::max<int64_t>(0,num(x,"bytes"))},{"items",items},{"code",str(x,"code")}};
                    }
                    list.push_back(m);saveChat(l.from,std::move(list));
                    (*f)["unread"]=num(*f,"unread")+1;
                }
                post(s,l.from,letter("got",{{"of",id}}));
            }else{
                auto of=str(b,"of");
                if(kind=="got")changeMessage(l.from,of,[](json& m){if(m.value("me",false))m["got"]=true;});
                else if(kind=="took"){
                    if(changeMessage(l.from,of,[](json& m){if(m.value("me",false)&&m.contains("files"))m["files"]["state"]="taken";}))
                        if(auto* x=find(s["shares"],"id",of);x&&str(*x,"friend")==l.from)endShare(s,of);
                }else if(kind=="stop"){
                    bool mine=false;
                    changeMessage(l.from,of,[&](json& m){mine=m.value("me",false);if(m.contains("files")&&str(m["files"],"state")!="done")m["files"]["state"]=mine?"declined":"withdrawn";});
                    if(auto* x=find(s["shares"],"id",of);mine&&x&&str(*x,"friend")==l.from)endShare(s,of);
                    else if(!mine)drop(s["gets"],"id",of);
                }
            }
        });
    }
    // Only for a friend who is connected right now.
    void whisper(const std::string& to,const char* kind,bool ask,long timeout=10){
        std::atomic<bool> never{false};
        auto sealed=sealTo(to,key(),letter(kind,{{"ask",ask}}));
        crane::web("POST",point()+"/v1/inbox/"+to+"?keep=0",&sealed,timeout,std::string(kind)=="bye"?never:quitting);
    }

    // ---- network hubs ----
    static std::string hubOf(const std::array<unsigned char,32>& k){
        std::string purpose="Crane v3 hub";unsigned char id[32];
        crypto_generichash(id,32,(const unsigned char*)purpose.data(),purpose.size(),k.data(),k.size());
        return tuf::toHex(id,32);
    }
    static std::string lock(const std::string& plain,const std::array<unsigned char,32>& k){
        std::string out(crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES+plain.size(),'\0');
        auto b=(unsigned char*)out.data();randombytes_buf(b,crypto_secretbox_NONCEBYTES);
        crypto_secretbox_easy(b+crypto_secretbox_NONCEBYTES,(const unsigned char*)plain.data(),plain.size(),b,k.data());
        return out;
    }
    static std::optional<std::string> unlock(const std::string& msg,const std::array<unsigned char,32>& k){
        constexpr size_t head=crypto_secretbox_NONCEBYTES+crypto_secretbox_MACBYTES;
        if(msg.size()<head)return std::nullopt;
        std::string plain(msg.size()-head,'\0');auto b=(const unsigned char*)msg.data();
        if(crypto_secretbox_open_easy((unsigned char*)plain.data(),b+crypto_secretbox_NONCEBYTES,msg.size()-crypto_secretbox_NONCEBYTES,b,k.data())!=0)return std::nullopt;
        return plain;
    }
    static std::string squeeze(const std::string& s){
        uLongf n=compressBound((uLong)s.size());std::string out(8+n,'\0');uint64_t size=s.size();
        std::memcpy(out.data(),&size,8);
        check(compress2((Bytef*)out.data()+8,&n,(const Bytef*)s.data(),(uLong)s.size(),9)==Z_OK,"Cannot pack the network");
        out.resize(8+n);return out;
    }
    static std::string expand(const std::string& s){
        uint64_t size=0;check(s.size()>8,"Damaged");std::memcpy(&size,s.data(),8);
        check(size<=(16u<<20),"Damaged");
        std::string out(size_t(size),'\0');uLongf n=(uLongf)size;
        check(uncompress((Bytef*)out.data(),&n,(const Bytef*)s.data()+8,(uLong)(s.size()-8))==Z_OK&&n==size,"Damaged");
        return out;
    }
    struct Temp{fs::path path;~Temp(){std::error_code e;fs::remove(path,e);}};
    // Takes what the board has that this device lacks, and leaves there what it lacked. Returns true when something new arrived.
    // `pushed` remembers what was last put there, so two devices can never keep answering each other.
    bool syncNetwork(const std::string& net,int64_t& version,std::string& pushed){
        auto k=hooks.roomKey(net);auto url=point()+"/v1/hub/"+hubOf(k)+"/board";
        auto tmp=home/"networks"/net/"tmp";fs::create_directories(tmp);
        bool news=false;
        for(int tries=0;tries<6&&!quitting;++tries){
            auto got=crane::web("GET",url,nullptr,30,quitting);
            check(got.status==200||got.status==404,"Could not reach the meeting point");
            bool same=false;
            if(got.status==200){
                std::string theirs;
                try{if(auto plain=unlock(got.body,k))theirs=expand(*plain);}catch(const std::exception&){}
                if(!theirs.empty())try{
                    Temp file{tmp/(randomHex()+".board")};release::createPrivate(file.path,theirs);
                    auto r=hooks.local({"network-merge",net,utf8(file.path)});
                    news|=r.value("changed",false);same=r.value("same",false);
                }catch(const std::exception&){}                       // not a valid history: ours replaces it
                version=got.version;
            }
            if(same)return news;
            Temp file{tmp/(randomHex()+".board")};
            hooks.local({"network-export",net,utf8(file.path)});
            auto mine=read(file.path,16<<20);auto print=tuf::sha256Hex(mine);
            if(print==pushed&&got.status==200)return news;
            auto sealed=lock(squeeze(mine),k);
            check(sealed.size()<=(1u<<20),"This network's history is too large to keep in sync by itself. Use the files under Advanced");
            auto put=crane::web("PUT",url+"?over="+std::to_string(got.version),&sealed,60,quitting);
            if(put.status==201){pushed=print;version=std::atoll(put.body.c_str());return news;}
            check(put.status==409,"Could not reach the meeting point");
        }
        return news;
    }

    // ---- the live part, while Crane is open ----
    struct Transfer { uint64_t done=0,total=0;double speed=0;std::string note; };
    struct NetView { json online=json::array();bool connected=false;int64_t changes=0;std::string trouble; };
    struct Glance {
        json people;                                  // as view()
        std::map<std::string,NetView> nets;
        std::set<std::string> here;                   // friends online now
        std::map<std::string,Transfer> transfers;     // by message
        std::set<std::string> serving;                // messages whose files somebody is downloading
        bool connected=false;std::string trouble;
    };
    std::shared_ptr<const Glance> glance(){std::lock_guard l(live);return shown;}
    std::atomic<int64_t> chats{0};                    // goes up whenever a chat changed
    void start(){
        if(running.exchange(true))return;
        peopleThread=std::thread([this]{personal();});
        netThread=std::thread([this]{hubs();});
    }
    void finish(){                                    // `quitting` is already set
        if(peopleThread.joinable())peopleThread.join();
        if(netThread.joinable())netThread.join();
        for(auto& [id,d]:downloads){d->cancel=true;}
        for(auto& [id,d]:downloads)if(d->thread.joinable())d->thread.join();
        downloads.clear();sharing.reset();
    }
    ~People(){finish();}

private:
    std::recursive_mutex files;std::mutex flushing,live;
    std::atomic<bool> running{false};
    std::thread peopleThread,netThread;
    std::shared_ptr<const Glance> shown=std::make_shared<Glance>();
    std::map<std::string,Clock::time_point> seen;     // friends who said they are here
    std::map<std::string,NetView> netViews;
    std::optional<Key> own;

    Lease hold(){
        for(int tries=0;;++tries)
            try{return Lease(home,"people");}
            catch(const std::runtime_error&){if(tries>=200)throw;std::this_thread::sleep_for(25ms);}
    }
    static int64_t stampOf(const fs::path& p){return int64_t(fs::last_write_time(p).time_since_epoch().count());}
    static fs::file_time_type modified(const fs::path& p){std::error_code e;auto t=fs::last_write_time(p,e);return e?fs::file_time_type::min():t;}

    struct Download {
        std::string who,id;
        std::atomic<bool> cancel{false},over{false};
        std::atomic<uint64_t> done{0},total{0};
        std::mutex m;std::string note;
        std::deque<std::pair<Clock::time_point,uint64_t>> pace;
        std::thread thread;
        Clock::time_point retry{};int failures=0;
        void say(std::string s){std::lock_guard l(m);note=std::move(s);}
    };
    std::map<std::string,std::unique_ptr<Download>> downloads;
    std::unique_ptr<crane::ShareHost> sharing;std::string sharedAs;

    // Offers the files behind every open message, each by its own code.
    void serve(const json& s){
        auto as=s["shares"].dump();
        if(as==sharedAs)return;
        sharedAs=as;
        std::vector<crane::ShareHost::Item> items;
        for(auto& x:s["shares"])try{
            auto id=str(x,"id");check(isId(id),"");
            auto list=std::make_shared<json>(json::parse(read(dir/"shares"/(id+".json"),32<<20)));
            json plain=json::array();for(auto& f:(*list)["files"])plain.push_back({f["path"],f["size"]});
            auto manifest=std::make_shared<std::string>(json{{"files",plain},{"folders",(*list)["folders"]}}.dump());
            items.push_back({str(x,"code"),json::object(),[list,manifest](const std::string& path,uint64_t at,uint64_t n)->std::optional<std::string>{
                if(path=="manifest")return at>=manifest->size()?std::string():manifest->substr(size_t(at),size_t(n));
                if(!path.starts_with("f/")||path.size()>8||path.find_first_not_of("0123456789",2)!=path.npos||path.size()==2)return std::nullopt;
                auto i=size_t(std::stoul(path.substr(2)));auto& all=(*list)["files"];
                if(i>=all.size())return std::nullopt;
                auto file=fs::u8path(all[i]["from"].get<std::string>());uint64_t size=all[i]["size"];
                std::error_code e;
                // Changed since it was sent: say so instead of sending a mixture.
                if(!fs::is_regular_file(file,e)||fs::file_size(file,e)!=size||stampOf(file)!=all[i]["stamp"].get<int64_t>())return std::nullopt;
                if(at>=size)return std::string();
                std::ifstream in(file,std::ios::binary);if(!in)return std::nullopt;
                in.seekg(std::streamoff(at));
                std::string bytes(size_t(std::min(n,size-at)),'\0');in.read(bytes.data(),std::streamsize(bytes.size()));
                if(uint64_t(in.gcount())!=bytes.size())return std::nullopt;
                return bytes;
            }});
        }catch(const std::exception&){}
        if(items.empty()){sharing.reset();return;}
        if(!sharing)sharing=std::make_unique<crane::ShareHost>();
        sharing->set(std::move(items));
    }
    void fetch(Download& d){
        auto list=chat(d.who);auto* m=find(list,"id",d.id);
        check(m&&m->contains("files"),"That message is gone");
        d.say("Connecting...");
        crane::ShareGuest guest(str((*m)["files"],"code"),&d.cancel);
        std::string text;
        check(guest.read("manifest",{{0,16u<<20,{}}},1<<20,[&](size_t,uint64_t,std::string b){text+=b;}),"The files are no longer there");
        auto j=json::parse(text);
        auto into=dir/"incoming"/d.id;fs::create_directories(into);
        std::set<std::string> names;
        auto claim=[&](const std::string& rel){
            check(crane::safePath(rel),"They sent a file name that isn't allowed here");
            auto low=rel;for(auto& c:low)c=(char)tolower((unsigned char)c);
            check(names.insert(low).second,"Two of these files have the same name");
            return into/fs::u8path(rel);
        };
        check(j.at("files").size()+j.at("folders").size()<=MaxFiles,"That's too many files");
        for(auto& f:j.at("folders"))fs::create_directories(claim(f.get<std::string>()));
        struct Part{fs::path path;uint64_t size,at;};
        std::vector<Part> parts;std::vector<crane::ShareGuest::Range> want;std::vector<size_t> owner;
        uint64_t total=0,have=0;
        for(auto& f:j.at("files")){
            Part p{claim(f.at(0).get<std::string>()),f.at(1).get<uint64_t>(),0};
            check(p.size<=(1ull<<44)&&total+p.size<=(1ull<<44),"That's too large");total+=p.size;
            std::error_code e;fs::create_directories(p.path.parent_path());
            if(fs::is_regular_file(fs::symlink_status(p.path,e)))p.at=fs::file_size(p.path,e);   // carries on where it stopped
            if(e||p.at>p.size)p.at=0;
            if(!p.at)std::ofstream(p.path,std::ios::binary|std::ios::trunc);
            have+=p.at;
            if(p.at<p.size){want.push_back({p.at,p.size-p.at,"f/"+std::to_string(parts.size())});owner.push_back(parts.size());}
            parts.push_back(std::move(p));
        }
        check(fs::space(into).available>total-have,"There isn't enough free space on this disk");
        d.total=total;d.done=have;d.say("");
        std::ofstream out;size_t opened=SIZE_MAX;
        if(!want.empty())check(guest.read("",want,256<<10,[&](size_t i,uint64_t,std::string b){
            check(!d.cancel,"Stopped");
            if(opened!=i){out.close();out.clear();out.open(parts[owner[i]].path,std::ios::binary|std::ios::app);opened=i;}
            out.write(b.data(),std::streamsize(b.size()));
            check(bool(out),"Could not write to the disk. It may be full");
            d.done+=b.size();
        }),"Some of these files were changed or removed after they were sent. Ask for them again");
        out.close();check(!out.fail(),"Could not write to the disk. It may be full");
        for(auto& p:parts){check(fs::file_size(p.path)==p.size,"A file arrived incomplete");crane::markInternet(p.path);}
        auto to=engine/"Cache"/"Received"/("Crane-"+d.id);
        fs::create_directories(to.parent_path());fs::rename(into,to);
        change([&](json& s){
            changeMessage(d.who,d.id,[&](json& x){x["files"]["state"]="done";x["files"]["folder"]=utf8(to);});
            drop(s["gets"],"id",d.id);
            post(s,d.who,letter("took",{{"of",d.id}}));
        });
    }
    void tendDownloads(const json& s,const std::set<std::string>& here){
        std::set<std::string> want;
        for(auto& g:s["gets"]){
            auto id=str(g,"id"),who=str(g,"friend");
            if(!isId(id)||!isKey(who))continue;
            want.insert(id);
            auto& d=downloads[id];
            if(!d){d=std::make_unique<Download>();d->id=id;d->who=who;}
            if(d->over&&d->thread.joinable())d->thread.join();
            if(d->thread.joinable())continue;
            bool back=here.contains(who)&&d->failures<3;
            size_t busy=0;for(auto& [k,o]:downloads)busy+=o->thread.joinable();
            if(busy>=3||(d->failures&&Clock::now()<d->retry&&!back))continue;
            d->over=false;
            d->thread=std::thread([this,p=d.get()]{
                try{fetch(*p);p->failures=0;}
                catch(const std::exception& e){
                    ++p->failures;p->retry=Clock::now()+std::chrono::seconds(std::min(300,15<<std::min(p->failures,4)));
                    std::string why=e.what();
                    if(why.starts_with("Nobody is sharing"))why="They're offline. This starts by itself when they're back.";
                    else if(why.find("Ask for them again")!=why.npos&&!quitting)
                        change([&](json& s2){changeMessage(p->who,p->id,[&](json& m){m["files"]["state"]="changed";});drop(s2["gets"],"id",p->id);});
                    p->say(why);
                }
                p->over=true;
            });
        }
        for(auto it=downloads.begin();it!=downloads.end();){
            if(want.contains(it->first)){++it;continue;}
            it->second->cancel=true;
            if(it->second->thread.joinable()&&!it->second->over){++it;continue;}
            if(it->second->thread.joinable())it->second->thread.join();
            auto list=chat(it->second->who);auto* m=find(list,"id",it->first);
            if(!m||str((*m)["files"],"state")!="done"){std::error_code e;fs::remove_all(dir/"incoming"/it->first,e);}   // given up: isId() was checked
            it=downloads.erase(it);
        }
    }
    void show(const json& s,bool connected,const std::string& trouble){
        auto g=std::make_shared<Glance>();
        auto now=Clock::now();
        g->connected=connected;g->trouble=trouble;
        g->people={{"id",mine},{"code",codeOf(mine)},{"friends",s["friends"]},{"in",s["in"]},{"out",s["out"]},{"waiting",s["outbox"].size()}};
        for(auto& [id,d]:downloads){
            Transfer t{d->done,d->total,0,""};
            {std::lock_guard l(d->m);t.note=d->note;}
            d->pace.push_back({now,t.done});
            while(d->pace.size()>2&&now-d->pace[1].first>3s)d->pace.pop_front();
            auto sec=std::chrono::duration<double>(now-d->pace.front().first).count();
            if(sec>0.2)t.speed=double(t.done-std::min(t.done,d->pace.front().second))/sec;
            g->transfers[id]=t;
        }
        if(sharing)for(auto& x:s["shares"])if(sharing->status(str(x,"code")).guests)g->serving.insert(str(x,"id"));
        std::lock_guard l(live);
        for(auto it=seen.begin();it!=seen.end();)if(now-it->second>21min)it=seen.erase(it);else{g->here.insert(it->first);++it;}
        g->nets=netViews;
        for(auto& f:s["friends"])if(f.contains("devices")&&f["devices"].is_object())for(auto& [net,device]:f["devices"].items())
            if(auto n=g->nets.find(net);n!=g->nets.end())for(auto& o:n->second.online)if(o["device"]==device)g->here.insert(str(f,"id"));
        shown=g;
    }
    std::string mine;
    void personal(){
        std::unique_ptr<crane::Doorway> line;
        Clock::time_point retry{},beat{},flushAt{},reread{};
        int failures=0;bool said=false;
        json s;fs::file_time_type stamp{};
        std::string trouble;std::map<int64_t,int> missed;
        while(!quitting)try{
            auto now=Clock::now();
            auto me=key();mine=me.pub;
            auto base=crane::meetingPoint();
            if(auto t=modified(dir/"people.json");s.is_null()||t!=stamp){stamp=t;s=state();}
            if(!line&&now>=retry&&!base.empty()){
                auto time=std::to_string(std::time(nullptr));
                line=std::make_unique<crane::Doorway>(base,"/v1/inbox/"+me.pub+"?time="+time+"&sig="+me.sign("crane-inbox\n"+me.pub+"\n"+time),true);
                said=false;
            }
            if(line){
                int64_t last=0;bool again=false;
                while(auto m=line->next()){
                    auto j=json::parse(*m,nullptr,false);
                    if(str(j,"t")!="m")continue;
                    auto n=num(j,"n");
                    if(auto l=openWith(me,unbase64(str(j,"d"))))try{receive(*l);}
                    catch(const json::exception&){}          // malformed: never going to work
                    catch(const std::exception&){            // a full disk, a busy file: it stays on the meeting point and comes again
                        if(n&&++missed[n]<5){again=true;break;}
                    }
                    last=std::max(last,n);
                }
                if(last){line->send(json{{"done",last}}.dump());flushAt={};}
                if(again){line.reset();retry=now+5s;continue;}
                if(line->open()&&!said){said=true;failures=0;beat={};flushAt={};}
                if(line->closed()){line.reset();retry=now+std::chrono::seconds(std::min(60,1<<std::min(failures++,6)));trouble="Not connected. Trying again...";}
                else if(line->open())trouble.clear();
            }
            bool on=line&&line->open();
            if(on&&now>=beat){   // tell friends you're here. They answer the first time
                bool first=beat==Clock::time_point{};beat=now+10min;
                for(auto& f:s["friends"])if(!quitting)whisper(str(f,"id"),"here",first);
            }
            if(!s["outbox"].empty()&&now>=flushAt){flushAt=now+15s;flush();}
            std::set<std::string> here;{std::lock_guard l(live);here=shown->here;}
            serve(s);tendDownloads(s,here);
            if(now>=reread){   // files nobody fetched for a month
                reread=now+1h;
                std::vector<std::string> old;for(auto& x:s["shares"])if(std::time(nullptr)-num(x,"time")>FilesKept)old.push_back(str(x,"id"));
                if(!old.empty())change([&](json& j){for(auto& id:old)endShare(j,id);});
            }
            show(s,on,trouble);
            std::this_thread::sleep_for(100ms);
        }catch(const std::exception& e){
            trouble=e.what();
            for(int i=0;i<20&&!quitting;++i)std::this_thread::sleep_for(100ms);
        }
        // Say goodbye to the friends who are here, but never hold up closing for long.
        try{
            auto until=Clock::now()+2s;auto g=glance();
            if(line&&line->open())for(auto& id:g->here)if(Clock::now()<until)whisper(id,"bye",false,1);
        }catch(const std::exception&){}
    }
    struct Net {
        std::unique_ptr<crane::Doorway> line;
        Clock::time_point retry{},hereAt{},syncAt{};
        int failures=0;bool said=false,want=true;
        int64_t board=-1,synced=-2;
        std::string pushed;fs::file_time_type stamp{};
        std::array<unsigned char,32> k{};
        json faces=json::array();
        Clock::time_point agedAt{};
    };
    void hubs(){
        std::map<std::string,Net> nets;
        Clock::time_point look{};fs::file_time_type meStamp{};
        while(!quitting){
            auto now=Clock::now();
            auto base=crane::meetingPoint();
            if(now>=look){
                look=now+500ms;
                std::set<std::string> have;std::error_code e;
                for(auto& d:fs::directory_iterator(home/"networks",e)){
                    auto id=d.path().filename().string();
                    if(isKey(id)&&fs::exists(d.path()/"state.json"))have.insert(id);
                }
                for(auto it=nets.begin();it!=nets.end();)if(have.contains(it->first))++it;else it=nets.erase(it);
                for(auto& id:have)if(!nets.contains(id))try{nets[id].k=hooks.roomKey(id);}catch(const std::exception&){nets.erase(id);}
                if(auto t=modified(home/"networks-me.json");t!=meStamp){meStamp=t;for(auto& [id,n]:nets)n.hereAt={};}
                for(auto& [id,n]:nets)if(auto t=modified(home/"networks"/id/"state.json");t!=n.stamp){n.stamp=t;n.want=true;}
            }
            for(auto& [id,n]:nets){
                std::string trouble;
                try{
                    if(!n.line&&now>=n.retry&&!base.empty()){
                        auto after=num(state()["hubs"],id.c_str());
                        n.line=std::make_unique<crane::Doorway>(base,"/v1/hub/"+hubOf(n.k)+"?after="+std::to_string(after),true);n.said=false;
                    }
                    if(n.line){
                        int64_t last=0;
                        while(auto m=n.line->next()){
                            auto j=json::parse(*m,nullptr,false);auto t=str(j,"t");
                            if(t=="board"){n.board=num(j,"v");if(n.board!=n.synced)n.want=true;}
                            else if(t=="here"){n.faces=faces(id,n.k,j);std::lock_guard l(live);netViews[id].online=n.faces;}
                            else if(t=="m"){
                                last=std::max(last,num(j,"n"));
                                if(auto d=hooks.device(id))if(auto l=openWith(*d,unbase64(str(j,"d"))))receive(*l,id);
                            }
                        }
                        if(last)change([&](json& s){s["hubs"][id]=last;});
                        if(n.line->open()&&!n.said){n.said=true;n.failures=0;n.hereAt={};}
                        if(n.line->closed()){n.line.reset();n.retry=now+std::chrono::seconds(std::min(60,1<<std::min(n.failures++,6)));}
                    }
                    bool on=n.line&&n.line->open();
                    if(on&&now>=n.hereAt){n.hereAt=now+1h;n.line->send(json{{"here",face(id,n.k)}}.dump());}
                    if(on&&n.want&&n.board>=0&&now>=n.syncAt){
                        n.want=false;n.syncAt=now+300ms;
                        int64_t v=n.board;
                        bool news=false;
                        try{news=syncNetwork(id,v,n.pushed);}
                        catch(...){n.want=true;n.syncAt=now+20s;throw;}
                        n.synced=std::max(v,n.board);
                        if(news){std::lock_guard l(live);++netViews[id].changes;}
                    }
                    // Members stop trusting a history nobody vouched for in a week. The owner's Crane renews it by itself.
                    if(on&&now>=n.agedAt){
                        n.agedAt=now+6h;
                        try{if(hooks.owns(id)&&hooks.local({"network-show",id}).value("aging",false))hooks.local({"network-refresh",id});}catch(const std::exception&){}
                    }
                    std::lock_guard l(live);netViews[id].connected=on;if(on)netViews[id].trouble.clear();
                }catch(const std::exception& e){std::lock_guard l(live);netViews[id].trouble=e.what();}
            }
            std::this_thread::sleep_for(50ms);
        }
    }
    // Your entry among who is online: sealed for members and signed by your device, or nothing when you chose to be hidden.
    json face(const std::string& net,const std::array<unsigned char,32>& k){
        auto me=hooks.me();auto d=hooks.device(net);
        if(!d||!me["visible"].is_object()||!me["visible"].value(net,false))return nullptr;
        auto name=tidy(str(me,"name"),48);
        json b{{"device",d->pub},{"name",name},{"time",std::time(nullptr)}};auto time=std::to_string(num(b,"time"));
        b["sig"]=d->sign("crane-presence\n"+net+"\n"+d->pub+"\n"+name+"\n"+time);
        return base64(lock(b.dump(),k));
    }
    json faces(const std::string& net,const std::array<unsigned char,32>& k,const json& j){
        json out=json::array();auto allowed=hooks.speakers(net);auto d=hooks.device(net);std::set<std::string> done;
        if(j.contains("list")&&j["list"].is_array())for(auto& x:j["list"]){
            if(!x.is_string())continue;
            auto plain=unlock(unbase64(x),k);if(!plain)continue;
            auto b=json::parse(*plain,nullptr,false);auto device=str(b,"device"),name=str(b,"name");auto t=num(b,"time");
            if(!allowed.count(device)||std::llabs(std::time(nullptr)-t)>3*3600||!done.insert(device).second)continue;
            if(!verified("crane-presence\n"+net+"\n"+device+"\n"+name+"\n"+std::to_string(t),str(b,"sig"),device))continue;
            out.push_back({{"device",device},{"name",tidy(name,48)},{"you",d&&d->pub==device}});
        }
        return out;
    }
};
}
