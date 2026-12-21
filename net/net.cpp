#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#endif
#include <cstring>
#include "crane.hpp"
#include "json.hpp"
#include <mutex>
#include <deque>
#include <map>
#include <set>
#include <charconv>

namespace crane {
using json=nlohmann::json;
namespace {
std::mutex gate;
std::map<int,std::deque<int>> pending;
std::set<int> gathered;
void RTC_API incoming(int srv,int ws,void*) {
    {
        std::lock_guard lock(gate);
        auto it=pending.find(srv);
        if(it!=pending.end() && it->second.size()<32) {
            it->second.push_back(ws);
            return;
        }
    }
    rtcDeleteWebSocket(ws);
}
void RTC_API gathering(int pc,rtcGatheringState state,void*) {
    std::lock_guard lock(gate);
    if(state==RTC_GATHERING_COMPLETE) gathered.insert(pc);
}
std::string b64(const unsigned char* data,size_t n) {
    constexpr int fmt=sodium_base64_VARIANT_URLSAFE_NO_PADDING;
    std::string buf(sodium_base64_encoded_len(n,fmt),0);
    sodium_bin2base64(buf.data(),buf.size(),data,n,fmt);
    buf.resize(buf.size()-1);
    return buf;
}
std::string token() {
    unsigned char data[16]; randombytes_buf(data,16);
    return b64(data,16);
}
bool validName(const std::string& s) {
    return !s.empty() && s.size()<=64 && std::none_of(s.begin(),s.end(),[](unsigned char c){return c<32;});
}
}
Listener::Listener(uint16_t port,const char* bind) {
    rtcWsServerConfiguration c{};
    c.port=port; c.bindAddress=bind; c.maxMessageSize=65536; c.connectionTimeoutMs=8000;
    id=rtcCreateWebSocketServer(&c,incoming);
    require(id>=0,"Cannot listen for connections");
    std::lock_guard lock(gate); pending[id];
}
Listener::~Listener() {
    rtcDeleteWebSocketServer(id);
    std::deque<int> rest;
    { std::lock_guard lock(gate); rest.swap(pending[id]); pending.erase(id); }
    for(int ws:rest) rtcDeleteWebSocket(ws);
}
int Listener::port() const { return rtcGetWebSocketServerPort(id); }
int Listener::accept() {
    std::lock_guard lock(gate);
    auto& q=pending[id];
    if(q.empty()) return -1;
    int ws=q.front(); q.pop_front(); return ws;
}
std::string localIP() {
    std::string fallback="127.0.0.1";
#ifdef _WIN32
    DWORD ix=0;
    GetBestInterface(htonl(0x01010101),&ix);
    ULONG size=16384;
    std::vector<unsigned char> buf(size);
    auto get=[&]{return GetAdaptersAddresses(AF_INET,0,nullptr,(IP_ADAPTER_ADDRESSES*)buf.data(),&size);};
    auto rc=get();
    if(rc==ERROR_BUFFER_OVERFLOW){buf.resize(size);rc=get();}
    if(rc==NO_ERROR) for(auto* a=(IP_ADAPTER_ADDRESSES*)buf.data();a;a=a->Next) {
        if(a->OperStatus!=IfOperStatusUp || a->IfType==IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if(auto* u=a->FirstUnicastAddress) {
            char ip[64]={};
            auto* sin=(sockaddr_in*)u->Address.lpSockaddr;
            if(inet_ntop(AF_INET,&sin->sin_addr,ip,sizeof(ip))) {
                if(a->IfIndex==ix) return ip;
                fallback=ip;
            }
        }
    }
#else
    ifaddrs* head=nullptr;
    if(getifaddrs(&head)==0){
        for(auto* a=head;a;a=a->ifa_next){
            if(!a->ifa_addr||a->ifa_addr->sa_family!=AF_INET||
               !(a->ifa_flags&IFF_UP)||(a->ifa_flags&IFF_LOOPBACK))continue;
            char ip[INET_ADDRSTRLEN];
            auto* addr=reinterpret_cast<sockaddr_in*>(a->ifa_addr);
            if(!inet_ntop(AF_INET,&addr->sin_addr,ip,sizeof ip))continue;
            fallback=ip;
            if(!fallback.starts_with("169.254."))break;
        }
        freeifaddrs(head);
    }
#endif
    return fallback;
}
std::string receive(int socket,size_t limit) {
    if(rtcGetAvailableAmount(socket)<=0) return {};
    std::string s(limit,0); int n=(int)limit;
    int r=rtcReceiveMessage(socket,s.data(),&n);
    if(r==RTC_ERR_NOT_AVAIL) return {};
    require(r>=0 && n>0 && n<=(int)limit,"Malformed or oversized message");
    s.resize(n); return s;
}
void sendPacket(int socket,const std::string& bytes) {
    require(rtcSendMessage(socket,bytes.data(),(int)bytes.size())>=0,"Send failed");
}

struct Tunnel::Impl {
    Config cfg; View& v;
    bool owner=false, registered=false, sent=false;
    int ws=-1,pc=-1,dc=-1;
    std::unique_ptr<Listener> listener;
    std::array<unsigned char,32> key{};
    std::string room,attempt;
    Clock::time_point since=Clock::now();
    Impl(Config c,View& view):cfg(std::move(c)),v(view){}
    ~Impl(){
        stopSignal();
        if(dc>=0) rtcDeleteDataChannel(dc);
        if(pc>=0) { rtcDeletePeerConnection(pc); std::lock_guard lock(gate); gathered.erase(pc); }
    }
    void stopSignal(){
        if(ws>=0) {rtcDeleteWebSocket(ws); ws=-1;}
        listener.reset();
        sodium_memzero(key.data(),key.size());
        sodium_memzero(v.code.data(),v.code.size()); v.code.clear();
    }
    void init(std::string code) {
        require(validName(cfg.name),"Enter a display name");
        owner=code.empty();
        std::string url=cfg.broker, secret;
        if(owner) secret=token();
        else {
            // A LAN code is the base64url encoding of 6 endpoint bytes
            // (IPv4 and network-order port) followed by a 16-byte secret.
            // Encoding the endpoint is for convenience, not anonymity.
            auto first=code.find_first_not_of(" \t\r\n");
            require(first!=std::string::npos,"Paste a join code");
            code=code.substr(first,code.find_last_not_of(" \t\r\n")-first+1);
            if(code.find('#')==std::string::npos) {
                if(code.size()==22)code="remote#"+code;
                else {
                    unsigned char ep[6];size_t len=0;
                    require(code.size()==30 && sodium_base642bin(ep,6,code.data(),8,nullptr,&len,nullptr,
                            sodium_base64_VARIANT_URLSAFE_NO_PADDING)==0 && len==6,"Check the join code");
                    char ip[INET_ADDRSTRLEN]={};
                    require(inet_ntop(AF_INET,ep,ip,sizeof ip)!=nullptr,"Invalid address");
                    code=std::string(ip)+":"+std::to_string(ep[4]*256+ep[5])+"#"+code.substr(8);
                }
            }
            auto split=code.find('#');
            require(split!=std::string::npos,"Paste the complete invite code");
            auto addr=code.substr(0,split);
            secret=code.substr(split+1);
            if(addr=="remote") require(!url.empty(),"Set the same broker address as the host");
            else {
                auto colon=addr.find(':');
                require(colon!=std::string::npos,"Invalid LAN code");
                in_addr ip{}; int port=0;
                auto end=addr.data()+addr.size();
                auto num=std::from_chars(addr.data()+colon+1,end,port);
                require(inet_pton(AF_INET,addr.substr(0,colon).c_str(),&ip)==1 &&
                        num.ec==std::errc{} && num.ptr==end && port>0 && port<=65535,"Invalid LAN address");
                v.endpoint=addr;
                url="ws://"+addr;
            }
        }
        unsigned char raw[16]; size_t n=0;
        require(secret.size()==22 && sodium_base642bin(raw,16,secret.data(),secret.size(),nullptr,&n,nullptr,
            sodium_base64_VARIANT_URLSAFE_NO_PADDING)==0 && n==16,"Invalid invite secret");
        auto derive=[&](unsigned char* out,const char* purpose) {
            crypto_generichash(out,32,(const unsigned char*)purpose,strlen(purpose),raw,16);
        };
        unsigned char locator[32];
        derive(key.data(),"Crane v1 signaling"); derive(locator,"Crane v1 room");
        sodium_memzero(raw,16); room=b64(locator,32);
        if(owner && url.empty()) {
            auto ip=cfg.address.empty()?localIP():cfg.address;
            listener=std::make_unique<Listener>(0,ip.c_str());
            unsigned char ep[6];
            require(inet_pton(AF_INET,ip.c_str(),ep)==1,"Invalid host address");
            int port=listener->port();
            ep[4]=(unsigned char)(port>>8);ep[5]=(unsigned char)port;
            v.endpoint=ip+":"+std::to_string(port);
            v.code=b64(ep,6)+secret;
            v.phase=View::Waiting;
        } else {
            if(owner || code.starts_with("remote#")) {
                require(url.starts_with("wss://") || url.starts_with("ws://127.0.0.1:"),"Use wss:// for the broker");
                url+="/"+std::string(owner?"host/":"join/")+room;
                if(owner) v.code=secret;
            }
            rtcWsConfiguration c{}; c.maxMessageSize=65536; c.connectionTimeoutMs=10000;
            c.pingIntervalMs=15000;c.maxOutstandingPings=3;
            ws=rtcCreateWebSocketEx(url.c_str(),&c);
            require(ws>=0,"Cannot connect to signaling endpoint");
            v.phase=owner?View::Starting:View::Joining;
        }
    }
    void signal(json msg) {
        msg["attempt"]=attempt;
        msg["resume"]=1;
        std::string plain=msg.dump();
        require(plain.size()<65000,"Session description too large");
        std::string data(24+plain.size()+16,0);
        auto* b=(unsigned char*)data.data(); randombytes_buf(b,24);
        crypto_secretbox_easy(b+24,(const unsigned char*)plain.data(),plain.size(),b,key.data());
        sendPacket(ws,data);
    }
    json decode(const std::string& msg) {
        require(msg.size()>40,"Invalid signaling message");
        std::string plain(msg.size()-40,0);
        auto b=(const unsigned char*)msg.data();
        require(crypto_secretbox_open_easy((unsigned char*)plain.data(),b+24,msg.size()-24,b,key.data())==0,
                "Invite authentication failed");
        return json::parse(plain);
    }
    void setup(const std::string& offer={}) {
        rtcConfiguration c{}; c.disableAutoNegotiation=true; c.maxMessageSize=65536;
        const char* ice=cfg.ice.c_str();
        if(!cfg.ice.empty()){c.iceServers=&ice;c.iceServersCount=1;}
        pc=rtcCreatePeerConnection(&c);
        require(pc>=0,"Cannot create WebRTC connection");
        rtcSetGatheringStateChangeCallback(pc,gathering);
        rtcDataChannelInit init{};init.negotiated=true;init.manualStream=true;init.stream=0;
        dc=rtcCreateDataChannelEx(pc,"crane-v1",&init);
        require(dc>=0,"Cannot open data channel");
        if(!owner) require(rtcSetRemoteDescription(pc,offer.c_str(),"offer")>=0,"Invalid offer");
        require(rtcSetLocalDescription(pc,owner?"offer":"answer")>=0,"Cannot negotiate WebRTC");
        v.phase=View::Connecting; since=Clock::now();
    }
    void tick() {
        if(v.phase==View::Online) {
            require(rtcIsOpen(dc),"Peer disconnected");
            return;
        }
        if(v.phase!=View::Waiting && Clock::now()-since>90s) throw std::runtime_error("Connection timed out");
        if(listener && ws<0) {
            ws=listener->accept();
            if(ws<0) return;
            since=Clock::now();
        }
        if(dc>=0 && rtcIsOpen(dc)) {
            char a[1024]={},b[1024]={};
            rtcGetSelectedCandidatePair(pc,a,sizeof a,b,sizeof b);
            v.route=(strstr(a,"typ relay")||strstr(b,"typ relay"))?"Relayed":"Direct";
            stopSignal();v.phase=View::Online; return;
        }
        if(!owner && sent) return;
        if(owner && answered) return;
        require(!rtcIsClosed(ws),"Signaling disconnected. Check the invite or firewall.");
        if(!rtcIsOpen(ws)) return;
        if(!registered) {
            registered=true;
            if(owner) { if(!listener) v.phase=View::Waiting; }
            else { attempt=token();signal({{"kind","join"},{"name",cfg.name}}); }
        }
        if(pc>=0 && !sent) {
            bool done;
            {std::lock_guard lock(gate); done=gathered.contains(pc);}
            if(done) {
                char sdp[60000];
                require(rtcGetLocalDescription(pc,sdp,sizeof sdp)>0,"No local description");
                signal({{"kind",owner?"offer":"answer"},{"name",cfg.name},{"sdp",sdp}});
                sent=true;
            }
        }
        auto bytes=receive(ws,65536);
        if(bytes.empty()) {
            if(listener && v.phase==View::Waiting && Clock::now()-since>10s)
                throw std::runtime_error("No valid join request");
            return;
        }
        auto msg=decode(bytes);
        if(msg.value("resume",0)==1)v.resumeSession=room+msg.at("attempt").get<std::string>();
        auto kind=msg.at("kind").get<std::string>();
        auto name=msg.at("name").get<std::string>();
        require(validName(name),"Invalid peer name");
        if(owner && v.phase==View::Waiting && kind=="join") {
            attempt=msg.at("attempt");require(attempt.size()==22,"Bad request");
            v.peer=name;v.phase=View::Approval;since=Clock::now();
        } else if(!owner && v.phase==View::Joining && kind=="offer" && msg.at("attempt")==attempt) {
            v.peer=name;setup(msg.at("sdp").get<std::string>());
        } else if(owner && sent && kind=="answer" && msg.at("attempt")==attempt && name==v.peer) {
            require(rtcSetRemoteDescription(pc,msg.at("sdp").get<std::string>().c_str(),"answer")>=0,"Invalid answer");
            answered=true;
        } else throw std::runtime_error("Unexpected handshake");
    }
    bool answered=false;
};
Tunnel::Tunnel(Config cfg,std::string code,View& v):p(std::make_unique<Impl>(cfg,v)){p->init(code);}
Tunnel::~Tunnel()=default;
void Tunnel::approve(){require(p->v.phase==View::Approval,"No pending join");p->setup();}
void Tunnel::tick(){p->tick();}
int Tunnel::channel() const{return p->dc;}
bool Tunnel::host() const{return p->owner;}
}
