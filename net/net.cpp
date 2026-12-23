#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mmsystem.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <unistd.h>
#endif
#include <cstring>
#include <cstdlib>
#include "crane.hpp"
#include "quic.hpp"
#include "mailbox.hpp"
#include "json.hpp"
#include <mutex>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <charconv>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

namespace crane {
using json=nlohmann::json;
namespace {
std::mutex gate;
std::map<int,std::deque<int>> pending;
std::set<int> gathered;
std::map<int,rtcState> states;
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
void RTC_API stateChanged(int pc,rtcState state,void*) {
    std::lock_guard lock(gate);
    states[pc]=state;
}
std::string b64(const unsigned char* data,size_t n) {
    constexpr int fmt=sodium_base64_VARIANT_URLSAFE_NO_PADDING;
    std::string buf(sodium_base64_encoded_len(n,fmt),0);
    sodium_bin2base64(buf.data(),buf.size(),data,n,fmt);
    buf.resize(buf.size()-1);
    return buf;
}
std::string b64(const std::string& s){return b64((const unsigned char*)s.data(),s.size());}
std::string unb64(const std::string& s,const char* why) {
    std::string out(s.size(),0); size_t n=0;
    require(sodium_base642bin((unsigned char*)out.data(),out.size(),s.data(),s.size(),nullptr,&n,nullptr,
            sodium_base64_VARIANT_URLSAFE_NO_PADDING)==0,why);
    out.resize(n); return out;
}
std::string token() {
    unsigned char data[16]; randombytes_buf(data,16);
    return b64(data,16);
}
bool validName(const std::string& s) {
    return !s.empty() && s.size()<=64 && std::none_of(s.begin(),s.end(),[](unsigned char c){return c<32;});
}
// Letters and digits are valid ICE characters everywhere, so generated credentials need no escaping.
std::string alnum(size_t n) {
    static const char set[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::string s(n,0); for(auto& c:s) c=set[randombytes_uniform(sizeof set-1)];
    return s;
}
// CRANE_LOOPBACK_ONLY=1 keeps every socket on 127.0.0.1. The test suite sets it: Windows asks the user about
// firewall access for each program that listens on a real network interface, and tests must not raise such prompts.
bool loopbackOnly() {
    static const bool on=[]{auto v=std::getenv("CRANE_LOOPBACK_ONLY");return v&&std::string(v)=="1";}();
    return on;
}
// A UDP port the system considers free. Asking the system avoids ranges Windows reserves for other services.
// The probe binds loopback only, so it never raises a firewall prompt itself.
uint16_t freeUdpPort() {
    auto s=socket(AF_INET,SOCK_DGRAM,0);
    sockaddr_in a{}; a.sin_family=AF_INET; a.sin_addr.s_addr=htonl(INADDR_LOOPBACK); socklen_t n=sizeof a;
    uint16_t port=0;
    if(bind(s,(sockaddr*)&a,sizeof a)==0 && getsockname(s,(sockaddr*)&a,&n)==0) port=ntohs(a.sin_port);
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
    return port?port:uint16_t(49152+randombytes_uniform(16000));
}
std::string trimmed(const std::string& s) {
    auto first=s.find_first_not_of(" \t\r\n");
    if(first==std::string::npos) return {};
    return s.substr(first,s.find_last_not_of(" \t\r\n")-first+1);
}

// A self-signed DTLS identity. The joiner keeps one for the whole attempt so that its reply code,
// which carries the certificate fingerprint, stays valid when the connection is rebuilt.
struct Identity { std::string cert,key,ufrag,pwd; };
Identity makeIdentity() {
    Identity id{{},{},alnum(16),alnum(32)};
    EVP_PKEY* pkey=EVP_EC_gen("P-256");
    X509* x=X509_new();
    BIO* bio=BIO_new(BIO_s_mem());
    auto drain=[&]{char* p=nullptr; long n=BIO_get_mem_data(bio,&p); std::string s(p,(size_t)n); (void)BIO_reset(bio); return s;};
    bool ok=pkey&&x&&bio&&ASN1_INTEGER_set(X509_get_serialNumber(x),long(randombytes_random()&0x7fffffff))&&
        X509_gmtime_adj(X509_getm_notBefore(x),-3600)&&X509_gmtime_adj(X509_getm_notAfter(x),7*86400)&&
        X509_set_pubkey(x,pkey)&&
        X509_NAME_add_entry_by_txt(X509_get_subject_name(x),"CN",MBSTRING_ASC,(const unsigned char*)"crane",-1,-1,0)&&
        X509_set_issuer_name(x,X509_get_subject_name(x))&&X509_sign(x,pkey,EVP_sha256())>0&&
        PEM_write_bio_X509(bio,x);
    if(ok){id.cert=drain(); ok=PEM_write_bio_PrivateKey(bio,pkey,nullptr,nullptr,0,nullptr,nullptr);}
    if(ok) id.key=drain();
    BIO_free(bio); X509_free(x); EVP_PKEY_free(pkey);
    require(ok,"Cannot create a connection certificate");
    return id;
}

// The parts of a WebRTC session description that Crane needs, small enough to paste into a chat.
// Anything else in the description is fixed by Crane's own configuration and rebuilt on arrival.
struct Desc {
    std::string ufrag,pwd,mid;
    std::array<unsigned char,32> fingerprint{};
    uint8_t setup=0;
    uint16_t sctp=5000;
    struct Candidate { uint8_t type=0; bool v6=false; std::array<unsigned char,16> ip{}; uint16_t port=0; };
    std::vector<Candidate> candidates;
};
const char* const CandidateTypes[]={"host","srflx","prflx","relay"};
const char* const Setups[]={"actpass","active","passive"};
bool iceText(const std::string& s,size_t lo,size_t hi) {
    return s.size()>=lo && s.size()<=hi && std::all_of(s.begin(),s.end(),[](unsigned char c){return isalnum(c)||c=='+'||c=='/';});
}
bool midText(const std::string& s) {
    return !s.empty() && s.size()<=32 && std::all_of(s.begin(),s.end(),[](unsigned char c){return isalnum(c)||c=='-'||c=='_';});
}
Desc parseSdp(const std::string& sdp) {
    Desc d; bool fingerprint=false;
    std::istringstream in(sdp); std::string line;
    while(std::getline(in,line)) {
        if(!line.empty() && line.back()=='\r') line.pop_back();
        auto field=[&](const char* key,std::string& out){
            size_t n=strlen(key); if(line.compare(0,n,key)!=0) return false;
            out=line.substr(n); return true;
        };
        std::string v;
        if(field("a=ice-ufrag:",v)) d.ufrag=v;
        else if(field("a=ice-pwd:",v)) d.pwd=v;
        else if(field("a=mid:",v)) d.mid=v;
        else if(field("a=sctp-port:",v)) d.sctp=(uint16_t)std::stoi(v);
        else if(field("a=setup:",v)) { for(uint8_t i=0;i<3;++i) if(v==Setups[i]) d.setup=i; }
        else if(field("a=fingerprint:sha-256 ",v)) {
            std::string hex; for(char c:v) if(c!=':') hex+=c;
            size_t n=0;
            fingerprint=sodium_hex2bin(d.fingerprint.data(),32,hex.data(),hex.size(),nullptr,&n,nullptr)==0&&n==32;
        } else if(field("a=candidate:",v)) {
            std::istringstream c(v); std::string foundation,component,proto,priority,addr,port,typ,type;
            c>>foundation>>component>>proto>>priority>>addr>>port>>typ>>type;
            if(component!="1" || (proto!="UDP" && proto!="udp") || typ!="typ") continue;
            Desc::Candidate k;
            auto t=std::find_if(std::begin(CandidateTypes),std::end(CandidateTypes),[&](const char* s){return type==s;});
            if(t==std::end(CandidateTypes)) continue;
            k.type=uint8_t(t-std::begin(CandidateTypes));
            if(inet_pton(AF_INET,addr.c_str(),k.ip.data())!=1) {
                if(inet_pton(AF_INET6,addr.c_str(),k.ip.data())!=1) continue;   // hostnames are not shared
                if(k.ip[0]==0xfe && (k.ip[1]&0xc0)==0x80) continue;          // link-local cannot cross a router
                k.v6=true;
            }
            int p=0; auto r=std::from_chars(port.data(),port.data()+port.size(),p);
            if(r.ec!=std::errc{} || p<=0 || p>65535) continue;
            k.port=(uint16_t)p;
            bool dup=std::any_of(d.candidates.begin(),d.candidates.end(),[&](auto& o){return o.v6==k.v6&&o.ip==k.ip&&o.port==k.port;});
            if(!dup) d.candidates.push_back(k);
        }
    }
    require(fingerprint && iceText(d.ufrag,4,64) && iceText(d.pwd,22,128) && midText(d.mid),"Incomplete session description");
    // Public (server reflexive) and relayed addresses are what cross the internet. Keep them first and cap
    // the list so codes stay short enough to paste.
    auto rank=[](const Desc::Candidate& c){return (c.type==1?0:c.type==3?1:c.type==0?2:3)+(c.v6?4:0);};
    std::stable_sort(d.candidates.begin(),d.candidates.end(),[&](auto& a,auto& b){return rank(a)<rank(b);});
    if(d.candidates.size()>8) d.candidates.resize(8);
    return d;
}
std::string toSdp(const Desc& d) {
    char hex[3*32]={};
    for(int i=0;i<32;++i) snprintf(hex+3*i,4,i<31?"%02X:":"%02X",d.fingerprint[i]);
    std::string s="v=0\r\no=- "+std::to_string(randombytes_random())+" 0 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "a=group:BUNDLE "+d.mid+"\r\na=msid-semantic:WMS *\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\n"
        "a=mid:"+d.mid+"\r\na=sendrecv\r\na=ice-ufrag:"+d.ufrag+"\r\na=ice-pwd:"+d.pwd+"\r\n"
        "a=fingerprint:sha-256 "+std::string(hex)+"\r\na=setup:"+Setups[d.setup]+"\r\n"
        "a=sctp-port:"+std::to_string(d.sctp)+"\r\na=max-message-size:65536\r\n";
    static const uint32_t preference[]={126,100,110,0};
    uint32_t i=0;
    for(auto& c:d.candidates) {
        char ip[INET6_ADDRSTRLEN]={};
        inet_ntop(c.v6?AF_INET6:AF_INET,c.ip.data(),ip,sizeof ip);
        uint32_t priority=(preference[c.type]<<24)|((65535-i)<<8)|255;
        s+="a=candidate:"+std::to_string(++i)+" 1 UDP "+std::to_string(priority)+" "+ip+" "+std::to_string(c.port)+
           " typ "+CandidateTypes[c.type]+(c.type?" raddr 0.0.0.0 rport 0":"")+"\r\n";
    }
    return s+"a=end-of-candidates\r\n";
}

std::string publicOf(const Desc& d) {
    for(auto& c:d.candidates) if(c.type==1||c.type==3) {
        char ip[INET6_ADDRSTRLEN]={}; inet_ntop(c.v6?AF_INET6:AF_INET,c.ip.data(),ip,sizeof ip);
        return (c.v6?"["+std::string(ip)+"]":std::string(ip))+":"+std::to_string(c.port)+(c.type==3?" (relay)":"");
    }
    return {};
}
struct Writer {
    std::string b;
    void u8(unsigned v){b+=char(v&255);}
    void u16(unsigned v){u8(v>>8);u8(v);}
    void raw(const void* p,size_t n){b.append((const char*)p,n);}
    void str(const std::string& s){require(s.size()<256,"Field too long");u8(unsigned(s.size()));b+=s;}
    void desc(const Desc& d){
        str(d.ufrag);str(d.pwd);str(d.mid);raw(d.fingerprint.data(),32);u8(d.setup);u16(d.sctp);
        u8(unsigned(d.candidates.size()));
        for(auto& c:d.candidates){u8(c.type|(c.v6?8:0));raw(c.ip.data(),c.v6?16:4);u16(c.port);}
    }
};
struct Reader {
    const std::string& b; size_t i=0;
    explicit Reader(const std::string& s):b(s){}
    const char* bad="Check the code. It may be incomplete";
    uint8_t u8(){require(i<b.size(),bad);return (uint8_t)b[i++];}
    unsigned u16(){unsigned h=u8();return h*256+u8();}
    std::string take(size_t n){require(b.size()-i>=n,bad);auto s=b.substr(i,n);i+=n;return s;}
    std::string str(){return take(u8());}
    Desc desc(){
        Desc d; d.ufrag=str(); d.pwd=str(); d.mid=str();
        auto fp=take(32); std::memcpy(d.fingerprint.data(),fp.data(),32);
        d.setup=u8(); d.sctp=(uint16_t)u16();
        require(d.setup<3 && iceText(d.ufrag,4,64) && iceText(d.pwd,22,128) && midText(d.mid),bad);
        auto n=u8(); require(n<=8,bad);
        for(unsigned k=0;k<n;++k){
            Desc::Candidate c; auto t=u8(); c.type=t&7; c.v6=t&8;
            require(c.type<4 && (t&~15)==0,bad);
            auto ip=take(c.v6?16:4); std::memcpy(c.ip.data(),ip.data(),ip.size());
            c.port=(uint16_t)u16(); require(c.port!=0,bad);
            d.candidates.push_back(c);
        }
        return d;
    }
    void end(){require(i==b.size(),bad);}
};
// Code formats. A first byte names the kind so a reply pasted where an invite belongs is caught early.
constexpr uint8_t InviteV2=2, ReplyV2=3;
// Short codes: the invite secret written as a UUID (version 4, so 122 of its bits are random). The code itself
// carries nothing else; the sealed invitation waits in the meeting point's mailbox named after its hash.
std::string uuidText(const unsigned char* s){
    static const char* hex="0123456789abcdef";
    std::string out;
    for(int i=0;i<16;++i){
        if(i==4||i==6||i==8||i==10)out+='-';
        out+=hex[s[i]>>4];out+=hex[s[i]&15];
    }
    return out;
}
bool parseUuid(const std::string& text,unsigned char* out){
    std::string digits;
    for(char c:text){
        if(c=='-')continue;
        if(!isxdigit((unsigned char)c))return false;
        digits+=(char)tolower((unsigned char)c);
    }
    if(digits.size()!=32||text.size()!=36&&text.size()!=32)return false;
    for(int i=0;i<16;++i)out[i]=(unsigned char)std::stoi(digits.substr(i*2,2),nullptr,16);
    return true;
}
std::string mailboxOf(const unsigned char* secret){
    const char* purpose="Crane v2 mailbox";
    unsigned char id[32];
    crypto_generichash(id,32,(const unsigned char*)purpose,strlen(purpose),secret,16);
    static const char* hex="0123456789abcdef";
    std::string out;for(auto b:id){out+=hex[b>>4];out+=hex[b&15];}
    return out;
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

// Two ways to introduce peers:
//  direct  The default. The host's code carries a compact WebRTC offer with the public address the STUN
//          server reported, and the joiner answers with a reply code. On the same network the reply is
//          delivered automatically over the host's local listener; across the internet the joiner sends
//          it back by any chat app. No server of Crane's is involved.
//  broker  Both peers use the same self-hosted wss:// broker (broker/broker.cpp) and short codes.
// Either way the WebRTC data channel is DTLS encrypted, and fingerprints come only from the codes.
struct Tunnel::Impl {
    Config cfg; View& v;
    bool owner=false, direct=false, registered=false, sent=false, answered=false, replied=false;
    int ws=-1,pc=-1,dc=-1;
    std::unique_ptr<Listener> listener;
    std::array<unsigned char,32> key{};
    std::array<unsigned char,16> secret{};
    std::string room,attempt,replyBytes;
    Desc remote;                   // direct: the offer (joiner) or the accepted answer (host)
    std::optional<Identity> self;  // direct joiner: kept across rebuilds
    uint16_t port=0;
    bool lan=false; std::array<unsigned char,6> ep{};
    // The meeting point (mailbox.hpp): the host's sealed invitation and the joiner's sealed reply travel through
    // it, so the code is a UUID and nobody pastes a reply. Without one the long codes and a pasted reply still work.
    std::unique_ptr<Mailbox> mail;
    std::string inviteText;                 // host: the long code, kept until the mailbox has the invitation
    bool lookingUp=false,answerSent=false;  // joiner: fetching the invitation; reply handed to the mailbox
    Clock::time_point since=Clock::now(), deadline{}, wsSince{};
    Impl(Config c,View& view):cfg(std::move(c)),v(view){}
    ~Impl(){
        stopSignal();
        dropPeer();
        if(self){sodium_memzero(self->key.data(),self->key.size());sodium_memzero(self->pwd.data(),self->pwd.size());}
        sodium_memzero(secret.data(),secret.size());
    }
    void dropPeer(){
        if(dc>=0){rtcDeleteDataChannel(dc);dc=-1;}
        if(pc>=0){rtcDeletePeerConnection(pc);std::lock_guard lock(gate);gathered.erase(pc);states.erase(pc);pc=-1;}
    }
    void dropSocket(){if(ws>=0){rtcDeleteWebSocket(ws);ws=-1;}}
    void stopSignal(){
        dropSocket();
        mail.reset();
        sodium_memzero(inviteText.data(),inviteText.size()); inviteText.clear();
        listener.reset();
        sodium_memzero(key.data(),key.size());
        sodium_memzero(v.code.data(),v.code.size()); v.code.clear();
        sodium_memzero(v.reply.data(),v.reply.size()); v.reply.clear();
        sodium_memzero(replyBytes.data(),replyBytes.size()); replyBytes.clear();
    }
    void deriveKeys(const unsigned char* raw){
        auto derive=[&](unsigned char* out,const char* purpose) {
            crypto_generichash(out,32,(const unsigned char*)purpose,strlen(purpose),raw,16);
        };
        unsigned char locator[32];
        derive(key.data(),"Crane v1 signaling"); derive(locator,"Crane v1 room");
        room=b64(locator,32);
    }
    std::string seal(const std::string& plain){
        std::string data(1+24+plain.size()+16,0);
        auto* b=(unsigned char*)data.data(); b[0]=ReplyV2; randombytes_buf(b+1,24);
        crypto_secretbox_easy(b+25,(const unsigned char*)plain.data(),plain.size(),b+1,key.data());
        return data;
    }
    std::string open(const std::string& msg){
        require(msg.size()>1+24+16 && (uint8_t)msg[0]==ReplyV2,"That is not a Crane reply code");
        std::string plain(msg.size()-41,0);
        auto b=(const unsigned char*)msg.data();
        require(crypto_secretbox_open_easy((unsigned char*)plain.data(),b+25,msg.size()-25,b+1,key.data())==0,
                "This reply code was made for a different invitation");
        return plain;
    }
    static std::string routed(std::string sdp){return routeForTest?routeForTest(std::move(sdp)):sdp;}
    rtcConfiguration rtcConfig(){
        rtcConfiguration c{}; c.disableAutoNegotiation=true; c.maxMessageSize=65536;
        return c;
    }
    void createPeer(rtcConfiguration c){
        const char* ice=cfg.ice.c_str();
        if(!cfg.ice.empty()){c.iceServers=&ice;c.iceServersCount=1;}
        if(loopbackOnly()) c.bindAddress="127.0.0.1";
        pc=rtcCreatePeerConnection(&c);
        require(pc>=0,"Cannot create WebRTC connection");
        rtcSetGatheringStateChangeCallback(pc,gathering);
        rtcSetStateChangeCallback(pc,stateChanged);
        rtcDataChannelInit init{};init.negotiated=true;init.manualStream=true;init.stream=0;
        dc=rtcCreateDataChannelEx(pc,"crane-v1",&init);
        require(dc>=0,"Cannot open data channel");
    }
    bool isGathered(){std::lock_guard lock(gate);return pc>=0&&gathered.contains(pc);}
    bool isFailed(){
        std::lock_guard lock(gate);
        auto it=states.find(pc);
        return it!=states.end()&&(it->second==RTC_FAILED||it->second==RTC_CLOSED||it->second==RTC_DISCONNECTED);
    }
    std::string localDescription(){
        std::string sdp(60000,0);
        int n=rtcGetLocalDescription(pc,sdp.data(),(int)sdp.size());
        require(n>0,"No local description");
        sdp.resize(strlen(sdp.c_str()));
        return sdp;
    }

    // ---- direct mode ----
    void hostDirect(){
        randombytes_buf(secret.data(),16);
        if(auto url=meetingPoint();!url.empty()){
            secret[6]=(secret[6]&0x0f)|0x40; secret[8]=(secret[8]&0x3f)|0x80;   // a version 4 UUID
            mail=std::make_unique<Mailbox>(url,mailboxOf(secret.data()));
        }
        deriveKeys(secret.data());
        // Best effort: a local listener lets a joiner on the same network deliver its reply by itself.
        try{
            auto ip=!cfg.address.empty()?cfg.address:loopbackOnly()?std::string("127.0.0.1"):localIP();
            listener=std::make_unique<Listener>(0,ip.c_str());
            require(inet_pton(AF_INET,ip.c_str(),ep.data())==1,"Invalid host address");
            int p=listener->port(); ep[4]=(unsigned char)(p>>8); ep[5]=(unsigned char)p;
            v.endpoint=ip+":"+std::to_string(p); lan=true;
        }catch(const std::exception&){listener.reset();lan=false;}
        createPeer(rtcConfig());
        require(rtcSetLocalDescription(pc,"offer")>=0,"Cannot negotiate WebRTC");
        v.phase=View::Starting; since=Clock::now();
    }
    // A short code: fetch the sealed invitation from the meeting point, then join as with a long code.
    void joinByCode(const unsigned char* raw){
        auto url=meetingPoint();
        require(!url.empty(),"Short codes need Crane's meeting point, which is turned off on this computer.");
        std::memcpy(secret.data(),raw,16);
        deriveKeys(secret.data());
        mail=std::make_unique<Mailbox>(url,mailboxOf(secret.data()));
        mail->watch("offer",45);
        lookingUp=true; v.automatic=true;
        v.notice="Looking up the invitation...";
        v.phase=View::Joining; since=Clock::now();
    }
    void joinDirect(const std::string& bytes){
        Reader r(bytes);
        require(r.u8()==InviteV2,"That is not a Crane invite code");
        auto s=r.take(16);
        require(!lookingUp||std::memcmp(s.data(),secret.data(),16)==0,"This code does not match its invitation");
        std::memcpy(secret.data(),s.data(),16);
        auto flags=r.u8(); require((flags&~1)==0,"This code needs a newer version of Crane");
        lan=flags&1;
        if(lan){auto e=r.take(6);std::memcpy(ep.data(),e.data(),6);}
        auto host=r.str(); require(validName(host),"Invalid host name");
        remote=r.desc(); r.end();
        deriveKeys(secret.data());
        v.peer=host;
        if(lan){
            char ip[INET_ADDRSTRLEN]={}; inet_ntop(AF_INET,ep.data(),ip,sizeof ip);
            v.endpoint=std::string(ip)+":"+std::to_string(ep[4]*256+ep[5]);
        }
        attempt=token();
        v.resumeSession=room+attempt;
        self=makeIdentity();
        deadline=Clock::now()+10min;
        // A fixed local port keeps the addresses in the reply valid when the connection is rebuilt.
        for(int tries=0;;++tries){
            port=freeUdpPort();
            try{answerPeer();break;}
            catch(const std::exception&){dropPeer();if(tries>=4)throw;}
        }
        v.phase=View::Joining; since=Clock::now();
    }
    // The joiner's side of the connection. ICE gives up about 40 seconds after it starts checking, which
    // is often before a host has pasted the reply. Rebuilding with the same identity, credentials and port
    // keeps the reply the host holds valid until the attempt's deadline.
    void answerPeer(){
        auto c=rtcConfig();
        c.certificatePemFile=self->cert.c_str(); c.keyPemFile=self->key.c_str();
        c.portRangeBegin=c.portRangeEnd=port;
        createPeer(c);
        // The joiner is the DTLS server (the host's offer is presented as active). ICE can connect before the
        // host has the reply, because the host answers checks for its own credentials. If the joiner were the
        // client, its handshake would start against a host that cannot take part yet, and a rebuilt joiner
        // would then meet a stale handshake. As the server it waits until the host, holding the reply, starts.
        auto offer=remote; offer.setup=1;
        require(rtcSetRemoteDescription(pc,routed(toSdp(offer)).c_str(),"offer")>=0,"Invalid invite");
        rtcLocalDescriptionInit init{self->ufrag.c_str(),self->pwd.c_str()};
        require(rtcSetLocalDescriptionEx(pc,"answer",&init)>=0,"Cannot negotiate WebRTC");
    }
    void acceptReply(const std::string& bytes){
        auto plain=open(bytes);
        Reader r(plain);
        auto from=r.str(); auto name=r.str(); auto d=r.desc(); r.end();
        require(from.size()==22 && validName(name),"Invalid reply code");
        sodium_memzero(plain.data(),plain.size());
        remote=d; attempt=from; v.peer=name;
        v.resumeSession=room+attempt;
        v.phase=View::Approval; since=Clock::now();
        dropSocket();
        if(mail){mail->remove();mail.reset();}   // one person per code: the mailbox is gone
    }
    void tickDirect(){
        if(owner){
            if(v.phase==View::Starting){
                if(!isGathered()) { require(Clock::now()-since<30s,"Could not prepare the invitation"); return; }
                if(inviteText.empty()){
                    Writer w; w.u8(InviteV2); w.raw(secret.data(),16); w.u8(lan?1:0);
                    if(lan) w.raw(ep.data(),6);
                    auto d=parseSdp(localDescription());
                    v.publicAddress=publicOf(d);
                    w.str(cfg.name); w.desc(d);
                    inviteText=b64(w.b);
                    if(mail) mail->put("offer",seal(w.b));
                    sodium_memzero(w.b.data(),w.b.size());
                }
                if(mail){
                    if(mail->posted()){
                        v.code=uuidText(secret.data()); v.automatic=true;
                        mail->watch("answer",24*3600);
                    }else if(auto why=mail->failure();!why.empty()){
                        mail.reset();   // fall back to the long code and a pasted reply
                        v.code=inviteText;
                        v.notice=why+". They will need to send you a reply code.";
                    }else return;   // still handing the invitation to the meeting point
                }else v.code=inviteText;
                sodium_memzero(inviteText.data(),inviteText.size()); inviteText.clear();
                v.phase=View::Waiting; since=Clock::now();
                return;
            }
            if(v.phase==View::Waiting && mail){
                if(auto bytes=mail->received()){
                    try{acceptReply(*bytes);}
                    catch(const std::exception&){v.notice="Ignored an answer that was not made for this invitation.";}
                    sodium_memzero(bytes->data(),bytes->size());
                    if(v.phase==View::Approval) return;
                }
            }
            if(v.phase==View::Waiting && listener){
                // A stranger on the network can connect but cannot produce a valid reply. Drop such sockets
                // and keep waiting instead of ending the tunnel.
                if(ws<0){ws=listener->accept();wsSince=Clock::now();return;}
                if(rtcIsClosed(ws) || Clock::now()-wsSince>10s){dropSocket();return;}
                auto bytes=receive(ws,4096);
                if(bytes.empty()) return;
                try{acceptReply(bytes);}catch(const std::exception&){dropSocket();}
            }
            return;
        }
        if(lookingUp){
            if(auto sealed=mail->received()){
                lookingUp=false;
                std::string bytes;
                try{bytes=open(*sealed);}catch(const std::exception&){throw std::runtime_error("This code does not match its invitation.");}
                lookingUp=true;   // joinDirect checks the invitation carries this code's secret
                joinDirect(bytes);
                lookingUp=false;
                sodium_memzero(bytes.data(),bytes.size());
                v.notice.clear();
            }else if(auto why=mail->failure();!why.empty())
                throw std::runtime_error(why=="timeout"?"No invitation was found for this code. It may have expired or been used, "
                                                        "or the code was mistyped.":why);
            return;
        }
        if(!replied && isGathered()){
            auto d=parseSdp(localDescription());
            v.publicAddress=publicOf(d);
            Writer w; w.str(attempt); w.str(cfg.name); w.desc(d);
            replyBytes=seal(w.b); sodium_memzero(w.b.data(),w.b.size());
            replied=true;
            if(mail){mail->put("answer",replyBytes);answerSent=true;v.notice="Waiting for "+v.peer+" to let you in...";}
            else v.reply=b64(replyBytes);
            if(lan){
                rtcWsConfiguration c{}; c.maxMessageSize=65536; c.connectionTimeoutMs=5000;
                auto url="ws://"+v.endpoint;
                ws=rtcCreateWebSocketEx(url.c_str(),&c);   // fails quietly when the host is not local
            }
        }
        if(answerSent&&mail){
            if(mail->conflict()){
                // On the same network the host can have this reply already: it then closes the mailbox before the copy
                // sent there arrives. That refusal says nothing, and the deadline covers a host that took someone else.
                if(!sent)throw std::runtime_error("This code was already used by someone else. Ask for a new one.");
                mail.reset();answerSent=false;
            }else if(auto why=mail->failure();!why.empty()){   // fall back to a pasted reply
                mail.reset();answerSent=false;v.automatic=false;
                v.reply=b64(replyBytes);v.notice=why+". Send the reply code to "+v.peer+" instead.";
            }
        }
        if(ws>=0){
            if(rtcIsClosed(ws)) dropSocket();
            else if(!sent && rtcIsOpen(ws)){sendPacket(ws,replyBytes);sent=true;v.notice="Reply delivered on the local network";}
        }
        if(pc>=0 && isFailed()){
            require(Clock::now()<deadline,"The host did not connect in time. Ask for a new code.");
            dropPeer(); answerPeer();
        }
    }

    // ---- broker mode ----
    void init(std::string code) {
        require(validName(cfg.name),"Enter a display name");
        owner=code.empty();
        if(owner && cfg.broker.empty()){direct=true;v.via="direct";hostDirect();return;}
        std::string url=cfg.broker, secretText;
        if(owner) secretText=token();
        else {
            code=trimmed(code);
            require(!code.empty(),"Paste a join code");
            require(!code.starts_with("pkg-"),"That is a package code. Enter it on the Packages tab");
            if(unsigned char raw[16];code.find('#')==std::string::npos&&parseUuid(code,raw)){
                direct=true;v.via="direct";joinByCode(raw);
                sodium_memzero(raw,16);
                return;
            }
            if(code.find('#')==std::string::npos && code.size()!=22){
                auto bytes=unb64(code,"Check the join code");
                require(!bytes.empty(),"Check the join code");
                if((uint8_t)bytes[0]==ReplyV2) throw std::runtime_error("That is a reply code. Paste it on the host's side");
                require((uint8_t)bytes[0]==InviteV2,"This code is from an older version of Crane. Ask for a new code");
                direct=true;v.via="direct";joinDirect(bytes);
                sodium_memzero(bytes.data(),bytes.size());
                return;
            }
            if(code.find('#')==std::string::npos) code="remote#"+code;
            auto split=code.find('#');
            require(code.substr(0,split)=="remote","Paste the complete invite code");
            secretText=code.substr(split+1);
            require(!url.empty(),"Set the same broker address as the host");
        }
        v.via="broker";
        unsigned char raw[16]; size_t n=0;
        require(secretText.size()==22 && sodium_base642bin(raw,16,secretText.data(),secretText.size(),nullptr,&n,nullptr,
            sodium_base64_VARIANT_URLSAFE_NO_PADDING)==0 && n==16,"Invalid invite secret");
        deriveKeys(raw);
        sodium_memzero(raw,16);
        require(url.starts_with("wss://") || url.starts_with("ws://127.0.0.1:"),"Use wss:// for the broker");
        url+="/"+std::string(owner?"host/":"join/")+room;
        if(owner) v.code=secretText;
        rtcWsConfiguration c{}; c.maxMessageSize=65536; c.connectionTimeoutMs=10000;
        c.pingIntervalMs=15000;c.maxOutstandingPings=3;
        ws=rtcCreateWebSocketEx(url.c_str(),&c);
        require(ws>=0,"Cannot connect to signaling endpoint");
        v.phase=owner?View::Starting:View::Joining;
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
        createPeer(rtcConfig());
        if(!owner) require(rtcSetRemoteDescription(pc,offer.c_str(),"offer")>=0,"Invalid offer");
        require(rtcSetLocalDescription(pc,owner?"offer":"answer")>=0,"Cannot negotiate WebRTC");
        v.phase=View::Connecting; since=Clock::now();
    }
    void approve(){
        require(v.phase==View::Approval,"No pending join");
        if(!direct){setup();return;}
        require(rtcSetRemoteDescription(pc,routed(toSdp(remote)).c_str(),"answer")>=0,"Invalid answer");
        v.phase=View::Connecting; since=Clock::now();
    }
    void answer(const std::string& reply){
        require(owner && direct,"Only the host of a direct invitation takes a reply code");
        require(v.phase==View::Waiting,"This tunnel is not waiting for a reply");
        auto bytes=unb64(trimmed(reply),"Check the reply code");
        if(!bytes.empty() && (uint8_t)bytes[0]==InviteV2) throw std::runtime_error("That is an invite code. Send it to the person joining");
        acceptReply(bytes);
        sodium_memzero(bytes.data(),bytes.size());
    }
    void tick() {
        if(v.phase==View::Online) {
            require(rtcIsOpen(dc),"Peer disconnected");
            return;
        }
        if(dc>=0 && rtcIsOpen(dc)) {
            char a[1024]={},b[1024]={};
            rtcGetSelectedCandidatePair(pc,a,sizeof a,b,sizeof b);
            v.route=(strstr(a,"typ relay")||strstr(b,"typ relay"))?"Relayed":"Direct";
            stopSignal();v.notice.clear();v.phase=View::Online; return;
        }
        // A host may wait for a reply as long as it likes. A direct joiner has its own deadline.
        bool patient=v.phase==View::Waiting || (direct && !owner);
        if(!patient && Clock::now()-since>90s) throw std::runtime_error("Connection timed out");
        if(direct){
            tickDirect();
            if(owner && v.phase==View::Connecting && pc>=0 && isFailed())
                throw std::runtime_error("Could not reach the peer. A firewall or strict NAT may need a TURN server in Settings.");
            return;
        }
        if(!owner && sent) return;
        if(owner && answered) return;
        require(!rtcIsClosed(ws),"Signaling disconnected. Check the invite or firewall.");
        if(!rtcIsOpen(ws)) return;
        if(!registered) {
            registered=true;
            if(owner) v.phase=View::Waiting;
            else { attempt=token();signal({{"kind","join"},{"name",cfg.name}}); }
        }
        if(pc>=0 && !sent) {
            if(isGathered()) {
                signal({{"kind",owner?"offer":"answer"},{"name",cfg.name},{"sdp",localDescription()}});
                sent=true;
            }
        }
        auto bytes=receive(ws,65536);
        if(bytes.empty()) return;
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
};
void FastTimer::set(bool want){
    if(want==on)return;
    on=want;
#ifdef _WIN32
    if(offForTest)return;
    if(on)timeBeginPeriod(1);else timeEndPeriod(1);
#endif
}
Tunnel::Tunnel(Config cfg,std::string code,View& v):p(std::make_unique<Impl>(cfg,v)){p->init(code);}
Tunnel::~Tunnel()=default;
void Tunnel::approve(){p->approve();}
void Tunnel::answer(const std::string& reply){p->answer(reply);}
void Tunnel::tick(){p->tick();}
int Tunnel::channel() const{return p->dc;}
bool Tunnel::host() const{return p->owner;}
}
