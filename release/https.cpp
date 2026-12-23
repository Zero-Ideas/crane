#include "https.hpp"
#include <curl/curl.h>
#include <chrono>
#include <deque>
#include <memory>
#include <regex>
#include <thread>

namespace crane::release {
using namespace tuf;
namespace {
struct Buffer {
    std::string body;
    size_t cap;
    bool overflow=false;
    static size_t receive(char* p,size_t size,size_t count,void* ctx) noexcept {
        auto& b=*static_cast<Buffer*>(ctx);
        if(size && count>(b.cap-b.body.size())/size){b.overflow=true;return 0;}
        try {b.body.append(p,size*count);return size*count;} catch(...){return 0;}
    }
};
void option(CURL* c,CURLoption k,auto v){if(curl_easy_setopt(c,k,v)!=CURLE_OK)throw Error(Err::Transport,"Cannot configure HTTPS");}
void common(CURL* c,const std::string& url){
    // https only, except a server on this computer, for tests. What arrives is checked against signed metadata either way.
    auto protocols=url.starts_with("http://127.0.0.1:")?"http,https":"https";
    option(c,CURLOPT_URL,url.c_str());
    option(c,CURLOPT_PROTOCOLS_STR,protocols);
    option(c,CURLOPT_REDIR_PROTOCOLS_STR,protocols);
    option(c,CURLOPT_FOLLOWLOCATION,1L);
    option(c,CURLOPT_MAXREDIRS,4L);
    option(c,CURLOPT_CONNECTTIMEOUT,10L);
    option(c,CURLOPT_USERAGENT,"Crane/1");
    option(c,CURLOPT_NOSIGNAL,1L);
}
void checkName(const std::string& name){
    if(!validLogicalPath(name)||name.find_first_of("?#\\")!=std::string::npos||
       (!name.starts_with("metadata/")&&name.find('%')!=std::string::npos))
        throw Error(Err::Malformed,"Invalid repository path");
}
}
struct Https::Connections {
    CURL* one=curl_easy_init();
    CURLM* many=curl_multi_init();
    ~Connections(){if(one)curl_easy_cleanup(one);if(many)curl_multi_cleanup(many);}
};
Https::~Https()=default;
std::string Https::urlOf(const std::string& name) const {return base+(github?asset(name):name);}
std::string Https::asset(const std::string& path){
    return "crane-"+sha256Hex(path)+(path.starts_with("metadata/")?".json":".bin");
}
Https::Https(std::string url):base(std::move(url)){
    static const auto init=curl_global_init(CURL_GLOBAL_DEFAULT);
    if(init!=CURLE_OK)throw Error(Err::Transport,"HTTPS unavailable");
    if(base.starts_with("github:")){
        std::smatch parts;
        if(!std::regex_match(base,parts,std::regex(R"(^github:([A-Za-z0-9_-]+)/([A-Za-z0-9_-][A-Za-z0-9_.-]*)/([A-Za-z0-9_-][A-Za-z0-9_.-]*)$)")))
            throw Error(Err::Malformed,"Use github:OWNER/REPOSITORY/TAG");
        base="https://github.com/"+parts[1].str()+"/"+parts[2].str()+"/releases/download/"+parts[3].str();
        github=true;
    }
    if(!std::regex_match(base,std::regex(R"(^(https://[A-Za-z0-9.-]+(:[0-9]+)?|http://127[.]0[.]0[.]1:[0-9]+)(/[A-Za-z0-9_.~/-]*)?$)")))
        throw Error(Err::Malformed,"Use an HTTPS repository URL without credentials or query parameters");
    if(base.back()!='/')base+='/';
    open=std::make_unique<Connections>();
    if(!open->one||!open->many)throw Error(Err::Transport,"HTTPS unavailable");
}
Fetch Https::get(std::string name,uint64_t offset,uint64_t limit,bool range){
    checkName(name);
    if(limit>256ull*1024*1024 || offset>INT64_MAX-limit)throw Error(Err::Budget,"Range exceeds budget");
    if(!limit)return {Fetch::Ok,{}};
    auto* c=open->one;
    curl_easy_reset(c);                       // its connections stay open
    Buffer buf{{},size_t(limit)};
    common(c,urlOf(name));
    option(c,CURLOPT_TIMEOUT,45L);
    option(c,CURLOPT_WRITEFUNCTION,&Buffer::receive);
    option(c,CURLOPT_WRITEDATA,&buf);
    auto bytes=std::to_string(offset)+"-"+std::to_string(offset+limit-1);
    if(range)option(c,CURLOPT_RANGE,bytes.c_str());
    auto rc=curl_easy_perform(c);
    long status=0;
    curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status);
    if(status==404)return {Fetch::Missing,{}};
    if(status==401||status==403)return {Fetch::Denied,{}};
    if(buf.overflow)throw Error(Err::Budget,"Repository response exceeds requested size");
    if(rc!=CURLE_OK)return {Fetch::Transient,{}};
    if((status==200&&!offset)||(range&&status==206))return {Fetch::Ok,std::move(buf.body)};
    return {Fetch::Transient,{}};
}
Fetch Https::fetch(const std::string& name,size_t limit){
    for(int i=0;;++i){
        auto r=get("metadata/"+name,0,limit,false);
        if(r.status!=Fetch::Transient||i==2)return r;
        std::this_thread::sleep_for(std::chrono::milliseconds(300<<i));
    }
}
std::string Https::readRange(const std::string& name,uint64_t offset,uint64_t length){
    if(length>256ull*1024*1024||offset>INT64_MAX-length)throw Error(Err::Budget,"Range exceeds budget");
    std::string out;
    if(length)readRanges(name,{{offset,length}},length,[&](uint64_t,std::string bytes){out=std::move(bytes);});
    return out;
}
void Https::readRanges(const std::string& path,const std::vector<Range>& ranges,uint64_t piece,const std::function<void(uint64_t,std::string)>& got){
    using Clock=std::chrono::steady_clock;
    auto name="targets/"+path;
    checkName(name);
    auto url=urlOf(name);
    struct Part {
        CURL* c=nullptr;
        uint64_t at=0,end=0;                  // still to hand over
        uint64_t tried=0;                     // where the running request started
        std::string buf;
        int fails=0;                          // in a row, without a byte in between
        bool wrong=false,overflow=false,running=false,whole=false;
        Clock::time_point after{};
        static size_t receive(char* p,size_t size,size_t count,void* ctx) noexcept {
            auto& t=*static_cast<Part*>(ctx);auto n=size*count;
            long status=0;curl_easy_getinfo(t.c,CURLINFO_RESPONSE_CODE,&status);
            // Without a "partial content" answer, only a whole file from its start will do.
            if(status!=206&&!(status==200&&!t.at&&t.buf.empty())&&!(status==200&&t.whole)){t.wrong=true;return 0;}
            t.whole|=status==200;
            if(n>t.end-t.at-t.buf.size()){t.overflow=true;return 0;}
            try{t.buf.append(p,n);return n;}catch(...){return 0;}
        }
    };
    struct Slots {                            // released whatever happens
        CURLM* m;std::deque<Part> list;
        ~Slots(){for(auto& t:list)if(t.c){if(t.running)curl_multi_remove_handle(m,t.c);curl_easy_cleanup(t.c);}}
    } slots{open->many,{}};
    size_t next=0,parallel=Parallel;
    auto start=[&](Part& t){
        curl_easy_reset(t.c);
        common(t.c,url);
        // Slow is fine, silence isn't: a time limit on the whole request would fail large ones on slow lines.
        option(t.c,CURLOPT_LOW_SPEED_LIMIT,1L);
        option(t.c,CURLOPT_LOW_SPEED_TIME,30L);
        option(t.c,CURLOPT_BUFFERSIZE,262144L);
        option(t.c,CURLOPT_WRITEFUNCTION,&Part::receive);
        option(t.c,CURLOPT_WRITEDATA,&t);
        option(t.c,CURLOPT_PRIVATE,&t);
        t.wrong=t.overflow=t.whole=false;   // buf keeps what an earlier try brought
        t.tried=t.at+t.buf.size();
        option(t.c,CURLOPT_RANGE,(std::to_string(t.tried)+"-"+std::to_string(t.end-1)).c_str());
        if(curl_multi_add_handle(open->many,t.c)!=CURLM_OK)throw Error(Err::Transport,"HTTPS unavailable");
        t.running=true;
    };
    auto handOver=[&](Part& t){
        while(t.at<t.end&&t.buf.size()>=std::min(piece,t.end-t.at)){
            auto n=(size_t)std::min(piece,t.end-t.at);
            auto bytes=t.buf.substr(0,n);t.buf.erase(0,n);
            auto from=t.at;t.at+=n;
            got(from,std::move(bytes));
        }
    };
    for(;;){
        size_t running=0;bool waiting=false;
        for(auto& t:slots.list)running+=t.running;
        for(auto& t:slots.list)if(!t.running&&t.at<t.end){
            if(running<parallel&&Clock::now()>=t.after){start(t);++running;}else waiting=true;
        }
        while(running<parallel&&next<ranges.size()){
            Part* free=nullptr;
            for(auto& t:slots.list)if(!t.running&&t.at>=t.end){free=&t;break;}
            if(!free){
                free=&slots.list.emplace_back();
                if(!(free->c=curl_easy_init()))throw Error(Err::Transport,"HTTPS unavailable");
            }
            free->at=ranges[next].offset;free->end=free->at+ranges[next].length;free->fails=0;free->buf.clear();++next;
            if(free->at<free->end){start(*free);++running;}
        }
        if(!running&&!waiting&&next==ranges.size())return;
        int still=0;
        if(curl_multi_perform(open->many,&still)!=CURLM_OK)throw Error(Err::Transport,"HTTPS unavailable");
        for(auto& t:slots.list)if(t.running)handOver(t);
        int left=0;
        while(auto* m=curl_multi_info_read(open->many,&left)){
            if(m->msg!=CURLMSG_DONE)continue;
            char* who=nullptr;curl_easy_getinfo(m->easy_handle,CURLINFO_PRIVATE,&who);
            auto& t=*reinterpret_cast<Part*>(who);
            long status=0;curl_easy_getinfo(t.c,CURLINFO_RESPONSE_CODE,&status);
            curl_multi_remove_handle(open->many,t.c);t.running=false;
            if(t.overflow)throw Error(Err::Transport,t.whole?"The server doesn't support partial downloads":"Repository response exceeds requested size");
            if(t.at>=t.end)continue;
            bool busy=status==429||status>=500;
            if(status>=400&&!busy)throw Error(Err::Transport,"Cannot read requested target range");
            if(t.wrong&&!busy)throw Error(Err::Transport,"The server doesn't support partial downloads");
            t.fails=t.at+t.buf.size()>t.tried?0:t.fails+1;
            if(t.fails>5)throw Error(Err::Transport,"The download keeps stopping");
            if(busy)parallel=std::max<size_t>(1,parallel/2);   // it asked for less
            t.after=Clock::now()+std::chrono::milliseconds(250<<t.fails);
        }
        curl_multi_poll(open->many,nullptr,0,running?100:50,nullptr);
    }
}
}
