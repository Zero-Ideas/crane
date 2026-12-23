#include "mailbox.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <sodium.h>
#include "json.hpp"

namespace crane {
namespace {
#ifndef CRANE_RENDEZVOUS_DEFAULT
#define CRANE_RENDEZVOUS_DEFAULT ""
#endif
struct Reply { long status=0; std::string body; std::string error; };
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
}
