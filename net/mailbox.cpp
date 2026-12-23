#include "mailbox.hpp"
#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#endif
#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <stdexcept>
#include <sodium.h>
#include "json.hpp"

namespace crane {
namespace {
#ifndef CRANE_RENDEZVOUS_DEFAULT
#define CRANE_RENDEZVOUS_DEFAULT ""
#endif
struct Reply { long status=0; std::string body; std::string error; int64_t version=0; std::string door; };
size_t headers(char* p,size_t s,size_t n,void* out){
    std::string line(p,s*n);
    for(auto& c:line)c=(char)tolower((unsigned char)c);
    if(line.starts_with("x-version:"))static_cast<Reply*>(out)->version=std::atoll(line.c_str()+10);
    if(line.starts_with("x-crane-door:")){
        std::string who;for(char c:line.substr(13))if(isxdigit((unsigned char)c))who+=c;
        static_cast<Reply*>(out)->door=who.size()==16?who:"";
    }
    return s*n;
}
size_t collect(char* p,size_t s,size_t n,void* out){
    auto* r=static_cast<std::string*>(out);
    if(r->size()+s*n>4*1024*1024)return 0;   // more than any message or room listing: refuse
    r->append(p,s*n);return s*n;
}
int stopIfCancelled(void* flag,curl_off_t,curl_off_t,curl_off_t,curl_off_t){
    return static_cast<std::atomic<bool>*>(flag)->load()?1:0;
}
Reply request(const std::string& method,const std::string& url,const std::string* body,long timeout,std::atomic<bool>& cancel){
    static const auto init=curl_global_init(CURL_GLOBAL_DEFAULT);(void)init;
    Reply r;
    std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> c(curl_easy_init(),curl_easy_cleanup);
    if(!c){r.error="Cannot start a web request";return r;}
    curl_easy_setopt(c.get(),CURLOPT_URL,url.c_str());
    // https only, except a local test server.
    bool local=url.starts_with("http://127.0.0.1:")||url.starts_with("http://localhost:");
    curl_easy_setopt(c.get(),CURLOPT_PROTOCOLS_STR,local?"http,https":"https");
    curl_easy_setopt(c.get(),CURLOPT_CUSTOMREQUEST,method.c_str());
    curl_easy_setopt(c.get(),CURLOPT_CONNECTTIMEOUT,10L);
    curl_easy_setopt(c.get(),CURLOPT_TIMEOUT,timeout);
    curl_easy_setopt(c.get(),CURLOPT_USERAGENT,"Crane/1");
    curl_easy_setopt(c.get(),CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(c.get(),CURLOPT_WRITEFUNCTION,collect);
    curl_easy_setopt(c.get(),CURLOPT_WRITEDATA,&r.body);
    curl_easy_setopt(c.get(),CURLOPT_HEADERFUNCTION,headers);
    curl_easy_setopt(c.get(),CURLOPT_HEADERDATA,&r);
    curl_easy_setopt(c.get(),CURLOPT_NOPROGRESS,0L);
    curl_easy_setopt(c.get(),CURLOPT_XFERINFOFUNCTION,stopIfCancelled);
    curl_easy_setopt(c.get(),CURLOPT_XFERINFODATA,&cancel);
    curl_slist* headers=nullptr;
    if(body){
        headers=curl_slist_append(headers,"Content-Type: application/octet-stream");
        curl_easy_setopt(c.get(),CURLOPT_HTTPHEADER,headers);
        curl_easy_setopt(c.get(),CURLOPT_POSTFIELDS,body->data());
        curl_easy_setopt(c.get(),CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)body->size());
    }
    auto rc=curl_easy_perform(c.get());
    if(headers)curl_slist_free_all(headers);
    if(rc!=CURLE_OK)r.error=curl_easy_strerror(rc);
    else curl_easy_getinfo(c.get(),CURLINFO_RESPONSE_CODE,&r.status);
    return r;
}
}

std::string meetingPoint(){
    const char* env=std::getenv("CRANE_RENDEZVOUS");
    std::string url=env&&*env?env:CRANE_RENDEZVOUS_DEFAULT;
    if(url=="off")return {};
    while(!url.empty()&&(url.back()=='/'||url.back()=='\n'||url.back()=='\r'||url.back()==' '))url.pop_back();
    return url;
}

Mailbox::Mailbox(std::string b,std::string id):base(std::move(b)),box(std::move(id)){}
Mailbox::~Mailbox(){
    state->cancel=true;
    for(auto& t:threads)if(t.joinable())t.join();
}
void Mailbox::put(const std::string& slot,std::string data){
    auto url=base+"/v1/"+box+"/"+slot;
    threads.emplace_back([s=state,url,data=std::move(data)]{
        // A few tries: a phone hotspot or a waking laptop can drop the first request.
        std::string why;
        for(int attempt=0;attempt<3&&!s->cancel;++attempt){
            auto r=request("PUT",url,&data,20,s->cancel);
            if(attempt&&(r.status==409||r.status==410)){
                // An earlier try may have been stored and only its response lost: it is still there, or already collected.
                auto there=request("GET",url,nullptr,20,s->cancel);
                if(there.status==410||(there.status==200&&there.body==data))r.status=201;
            }
            std::lock_guard l(s->m);
            if(r.status==201){s->posted=true;return;}
            if(r.status==409||r.status==410){s->conflict=true;s->failure="This code was already used.";return;}
            why=r.error.empty()?"the meeting point answered "+std::to_string(r.status):r.error;
            if(r.status>=400&&r.status<500)break;
        }
        std::lock_guard l(s->m);
        if(s->failure.empty())s->failure="Could not reach the meeting point ("+why+")";
    });
}
void Mailbox::watch(const std::string& slot,int seconds){
    auto url=base+"/v1/"+box+"/"+slot;
    threads.emplace_back([s=state,url,seconds]{
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(seconds);
        std::string lastError;   // network trouble is retried until the deadline, then reported
        while(!s->cancel&&std::chrono::steady_clock::now()<until){
            auto left=std::chrono::duration_cast<std::chrono::seconds>(until-std::chrono::steady_clock::now()).count();
            long wait=std::max<long>(1,std::min<long>(25,(long)left));
            auto r=request("GET",url+"?wait="+std::to_string(wait),nullptr,wait+15,s->cancel);
            if(r.status==200&&!r.body.empty()){std::lock_guard l(s->m);s->got=std::move(r.body);return;}
            if(r.status==404){lastError.clear();continue;}
            if(r.status==410){std::lock_guard l(s->m);s->failure="This code was already used. Ask for a new one.";return;}
            lastError=r.error.empty()?"status "+std::to_string(r.status):r.error;
            for(int i=0;i<30&&!s->cancel;++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::lock_guard l(s->m);
        if(!s->cancel&&!s->got)s->failure=lastError.empty()?"timeout":"Could not reach the meeting point ("+lastError+")";
    });
}
void Mailbox::remove(bool wait){
    auto url=base+"/v1/"+box;
    if(wait){request("DELETE",url,nullptr,10,state->cancel);return;}
    // Detached: closing a tunnel must not wait for this. It owns copies of everything it uses.
    std::thread([url]{std::atomic<bool> never{false};request("DELETE",url,nullptr,10,never);}).detach();
}
bool Mailbox::posted(){std::lock_guard l(state->m);return state->posted;}
bool Mailbox::conflict(){std::lock_guard l(state->m);return state->conflict;}
std::optional<std::string> Mailbox::received(){
    std::lock_guard l(state->m);
    auto r=std::move(state->got);state->got.reset();return r;
}
std::string Mailbox::failure(){std::lock_guard l(state->m);return state->failure;}
namespace {
std::runtime_error roomError(const Reply& r){
    return std::runtime_error("Could not reach the meeting point ("+(r.error.empty()?"status "+std::to_string(r.status):r.error)+")");
}
}
void roomPut(const std::string& base,const std::string& room,const std::string& key,const std::string& data,int ttl){
    std::atomic<bool> never{false};
    auto r=request("PUT",base+"/v1/room/"+room+"/"+key+"?ttl="+std::to_string(ttl),&data,20,never);
    if(r.status!=201)throw roomError(r);
}
std::map<std::string,std::string> roomList(const std::string& base,const std::string& room){
    std::atomic<bool> never{false};
    auto r=request("GET",base+"/v1/room/"+room,nullptr,20,never);
    if(r.status!=200)throw roomError(r);
    auto doc=nlohmann::json::parse(r.body,nullptr,false);
    if(!doc.is_object()||!doc.contains("entries")||!doc["entries"].is_object())throw std::runtime_error("The meeting point answered strangely");
    std::map<std::string,std::string> out;
    for(auto& [k,v]:doc["entries"].items()){
        if(!v.is_string())continue;
        auto text=v.get<std::string>();
        std::string bytes(text.size(),'\0');size_t n=0;
        if(sodium_base642bin((unsigned char*)bytes.data(),bytes.size(),text.data(),text.size(),nullptr,&n,nullptr,sodium_base64_VARIANT_ORIGINAL)!=0)continue;
        bytes.resize(n);out[k]=std::move(bytes);
    }
    return out;
}
void roomDelete(const std::string& base,const std::string& room,const std::string& key){
    std::atomic<bool> never{false};
    request("DELETE",base+"/v1/room/"+room+"/"+key,nullptr,10,never);
}
WebReply web(const std::string& method,const std::string& url,const std::string* body,long timeout,std::atomic<bool>& cancel){
    auto r=request(method,url,body,timeout,cancel);
    return {r.status,std::move(r.body),r.version};
}
std::pair<long,std::string> knock(const std::string& base,const std::string& door,const std::string& message,std::atomic<bool>* cancel,
                                  const std::vector<std::string>& except,std::string* who){
    std::atomic<bool> never{false};
    auto url=base+"/v1/door/"+door;
    for(size_t i=0;i<except.size();++i)url+=(i?",":"?not=")+except[i];
    auto r=request("POST",url,&message,35,cancel?*cancel:never);
    if(who)*who=r.door;
    return {r.status,std::move(r.body)};
}

struct Doorway::State {
    std::mutex m;
    bool open=false,closed=false;
    std::deque<std::string> in,out;
    std::atomic<bool> cancel{false};
    void run(const std::string& url,bool text){
        static const auto init=curl_global_init(CURL_GLOBAL_DEFAULT);(void)init;
        std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> c(curl_easy_init(),curl_easy_cleanup);
        if(!c)return;
        curl_easy_setopt(c.get(),CURLOPT_URL,url.c_str());
        curl_easy_setopt(c.get(),CURLOPT_PROTOCOLS_STR,url.starts_with("ws://127.0.0.1:")||url.starts_with("ws://localhost:")?"ws,wss":"wss");
        curl_easy_setopt(c.get(),CURLOPT_CONNECT_ONLY,2L);
        curl_easy_setopt(c.get(),CURLOPT_HTTP_VERSION,CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(c.get(),CURLOPT_CONNECTTIMEOUT,10L);
        curl_easy_setopt(c.get(),CURLOPT_TIMEOUT,20L);
        curl_easy_setopt(c.get(),CURLOPT_USERAGENT,"Crane/1");
        curl_easy_setopt(c.get(),CURLOPT_NOSIGNAL,1L);
        curl_easy_setopt(c.get(),CURLOPT_NOPROGRESS,0L);
        curl_easy_setopt(c.get(),CURLOPT_XFERINFOFUNCTION,stopIfCancelled);
        curl_easy_setopt(c.get(),CURLOPT_XFERINFODATA,&cancel);
        if(curl_easy_perform(c.get())!=CURLE_OK)return;
        curl_socket_t s=CURL_SOCKET_BAD;
        if(curl_easy_getinfo(c.get(),CURLINFO_ACTIVESOCKET,&s)!=CURLE_OK||s==CURL_SOCKET_BAD)return;
        {std::lock_guard l(m);open=true;}
        using Clock=std::chrono::steady_clock;
        auto heard=Clock::now(),pinged=heard;
        std::string message;char buf[8192];
        while(!cancel){
            for(;;){
                size_t n=0;const curl_ws_frame* f=nullptr;
                auto rc=curl_ws_recv(c.get(),buf,sizeof buf,&n,&f);
                if(rc==CURLE_AGAIN)break;
                if(rc!=CURLE_OK||!f||(f->flags&CURLWS_CLOSE))return;
                heard=Clock::now();
                if(!(f->flags&(CURLWS_BINARY|CURLWS_TEXT|CURLWS_CONT)))continue;
                if(message.size()+n>(1u<<20))return;
                message.append(buf,n);
                if(f->bytesleft||(f->flags&CURLWS_CONT))continue;
                bool full=false;
                {std::lock_guard l(m);if(message!="pong")in.push_back(std::move(message));full=in.size()>=64;}
                message.clear();
                if(full)break;                       // let them be read first
            }
            std::string next;
            {std::lock_guard l(m);if(!out.empty()){next=std::move(out.front());out.pop_front();}}
            auto now=Clock::now();
            bool ping=next.empty()&&now-pinged>std::chrono::seconds(30);   // also keeps routers from forgetting the connection
            if(ping)pinged=now;
            if(ping&&text){next="ping";ping=false;}   // the meeting point answers this one without waking up
            for(size_t at=0;ping||at<next.size();ping=false){
                size_t n=0;
                auto rc=curl_ws_send(c.get(),next.data()+at,next.size()-at,&n,0,ping?CURLWS_PING:text?CURLWS_TEXT:CURLWS_BINARY);
                at+=n;
                if(rc==CURLE_AGAIN&&!cancel&&Clock::now()-now<std::chrono::seconds(10)){std::this_thread::sleep_for(std::chrono::milliseconds(5));continue;}
                if(rc!=CURLE_OK)return;
            }
            if(now-heard>std::chrono::seconds(75))return;            // the computer slept, or changed networks
            if(!next.empty())continue;
            fd_set ready;FD_ZERO(&ready);FD_SET(s,&ready);timeval wait{0,50000};
            select(int(s)+1,&ready,nullptr,nullptr,&wait);
        }
        size_t n=0;curl_ws_send(c.get(),"",0,&n,0,CURLWS_CLOSE);     // so the next person is told at once
    }
};
Doorway::Doorway(std::string base,std::string path,bool text):state(std::make_shared<State>()){
    thread=std::thread([s=state,url="ws"+base.substr(4)+path,text]{   // http becomes ws, https wss
        s->run(url,text);
        std::lock_guard l(s->m);s->open=false;s->closed=true;
    });
}
Doorway::~Doorway(){state->cancel=true;thread.join();}
bool Doorway::open(){std::lock_guard l(state->m);return state->open;}
bool Doorway::closed(){std::lock_guard l(state->m);return state->closed;}
std::optional<std::string> Doorway::next(){
    std::lock_guard l(state->m);
    if(state->in.empty())return std::nullopt;
    auto r=std::move(state->in.front());state->in.pop_front();return r;
}
void Doorway::send(std::string message){std::lock_guard l(state->m);state->out.push_back(std::move(message));}
}
