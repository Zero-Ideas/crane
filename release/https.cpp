#include "https.hpp"
#include <curl/curl.h>
#include <memory>
#include <regex>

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
}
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
    if(!std::regex_match(base,std::regex(R"(^https://[A-Za-z0-9.-]+(:[0-9]+)?(/[A-Za-z0-9_.~/-]*)?$)")))
        throw Error(Err::Malformed,"Use an HTTPS repository URL without credentials or query parameters");
    if(base.back()!='/')base+='/';
}
Fetch Https::get(std::string name,uint64_t offset,uint64_t limit,bool range){
    if(!validLogicalPath(name)||name.find_first_of("?#\\")!=std::string::npos||
       (!name.starts_with("metadata/")&&name.find('%')!=std::string::npos))
        throw Error(Err::Malformed,"Invalid repository path");
    if(limit>256ull*1024*1024 || offset>INT64_MAX-limit)throw Error(Err::Budget,"Range exceeds budget");
    if(!limit)return {Fetch::Ok,{}};
    std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> c(curl_easy_init(),curl_easy_cleanup);
    if(!c)throw Error(Err::Transport,"HTTPS unavailable");
    auto option=[&](CURLoption k,auto v){if(curl_easy_setopt(c.get(),k,v)!=CURLE_OK)throw Error(Err::Transport,"Cannot configure HTTPS");};
    Buffer buf{{},size_t(limit)};
    auto url=base+(github?asset(name):name);
    option(CURLOPT_URL,url.c_str());
    option(CURLOPT_PROTOCOLS_STR,"https");
    option(CURLOPT_REDIR_PROTOCOLS_STR,"https");
    option(CURLOPT_FOLLOWLOCATION,1L);
    option(CURLOPT_MAXREDIRS,4L);
    option(CURLOPT_CONNECTTIMEOUT,10L);
    option(CURLOPT_TIMEOUT,45L);
    option(CURLOPT_USERAGENT,"Crane/1");
    option(CURLOPT_WRITEFUNCTION,&Buffer::receive);
    option(CURLOPT_WRITEDATA,&buf);
    auto bytes=std::to_string(offset)+"-"+std::to_string(offset+limit-1);
    if(range)option(CURLOPT_RANGE,bytes.c_str());
    auto rc=curl_easy_perform(c.get());
    long status=0;
    curl_easy_getinfo(c.get(),CURLINFO_RESPONSE_CODE,&status);
    if(status==404)return {Fetch::Missing,{}};
    if(status==401||status==403)return {Fetch::Denied,{}};
    if(buf.overflow)throw Error(Err::Budget,"Repository response exceeds requested size");
    if(rc!=CURLE_OK)return {Fetch::Transient,{}};
    if((status==200&&!offset)||(range&&status==206))return {Fetch::Ok,std::move(buf.body)};
    return {Fetch::Transient,{}};
}
Fetch Https::fetch(const std::string& name,size_t limit){
    return get("metadata/"+name,0,limit,false);
}
std::string Https::readRange(const std::string& name,uint64_t offset,uint64_t length){
    auto result=get("targets/"+name,offset,length,true);
    if(result.status!=Fetch::Ok)throw Error(Err::Transport,"Cannot read requested target range");
    return std::move(result.bytes);
}
}
