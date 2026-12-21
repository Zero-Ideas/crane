// Test-only adapter for the upstream tuf-conformance CLI. No HTTP or time overrides in Crane.
#include "updater.hpp"
#include <curl/curl.h>
#include <sodium.h>
#include <iostream>
#include <fstream>

using namespace crane::tuf;
namespace fs=std::filesystem;
static std::string readFile(fs::path p){
    std::ifstream f(p,std::ios::binary);
    if(!f)throw std::runtime_error("Missing file");
    return {std::istreambuf_iterator<char>(f),{}};
}
struct Server:Source{
    std::string url;
    struct Buffer{std::string bytes;size_t remaining;};
    static size_t append(char* s,size_t n,size_t count,void* ctx){
        auto& buf=*static_cast<Buffer*>(ctx);
        if(n && count>buf.remaining/n)return 0;
        buf.bytes.append(s,n*count);buf.remaining-=n*count;return n*count;
    }
    Fetch fetch(const std::string& name,size_t limit)override{
        auto path=url+(url.ends_with("/")?"":"/")+name;
        if(!path.starts_with("http://127.0.0.1:")||path.find('@')!=path.npos)return {Fetch::Denied,{}};
        auto h=curl_easy_init();
        if(!h)throw std::runtime_error("curl init");
        Buffer data{{},limit};
        curl_easy_setopt(h,CURLOPT_URL,path.c_str());
        curl_easy_setopt(h,CURLOPT_PROXY,"");
        curl_easy_setopt(h,CURLOPT_TIMEOUT,10L);
        curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,append);
        curl_easy_setopt(h,CURLOPT_WRITEDATA,&data);
        auto rc=curl_easy_perform(h);
        long status=0;curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&status);
        curl_easy_cleanup(h);
        if(status==404)return {Fetch::Missing,{}};
        if(rc!=CURLE_OK||status!=200)return {Fetch::Transient,{}};
        return {Fetch::Ok,std::move(data.bytes)};
    }
};
int main(int argc,char** argv)try{
    if(sodium_init()<0||curl_global_init(CURL_GLOBAL_DEFAULT))return 1;
    Server metadata,targets;
    fs::path dir,out;
    Policy policy;
    std::vector<std::string> names;
    int i=1;
#ifdef _WIN32
    // The Windows test runner copies this binary to faketime.exe in a private PATH.
    // Consume the suite's UTC datetime directly instead of adjusting the machine clock.
    if(argc>3&&fs::path(argv[0]).stem()=="faketime"){
        std::string stamp=argv[1];stamp=stamp.substr(0,19);stamp.at(10)='T';
        policy.clock=[seconds=parseTime(stamp+"Z")]{return seconds;};i=3;
    }
#endif
    for(;i<argc-1;i+=2){
        std::string k=argv[i],v=argv[i+1];
        if(k=="--metadata-dir")dir=v;
        else if(k=="--metadata-url")metadata.url=v;
        else if(k=="--target-dir")out=v;
        else if(k=="--target-base-url")targets.url=v;
        else if(k=="--target-name")names.push_back(v);
        else if(k=="init"&&!dir.empty()){
            fs::copy_file(v,dir/"anchor");
            return 0;
        }else return 1;
    }
    if(dir.empty()||i>=argc)return 1;
    Repository repo({readFile(dir/"anchor")},dir,metadata,policy);
    auto session=repo.refresh();
    bool consistent=parseRoot(parseEnvelope(readFile(dir/"root.json"))).consistentSnapshot;
    for(auto& name:names){
        auto r=repo.lookup(session,name);
        if(!r.found||out.empty())return 1;
        auto& d=r.descriptor;
        auto file=out/sha256Hex(name);
        if(fs::exists(file)){
            try{repo.verify(d,file);continue;}catch(const Error&){}
        }
        auto path=name;
        if(consistent)path.insert(path.rfind('/')+1,d.sha256+".");
        auto result=targets.fetch(path,d.length);
        if(result.status!=Fetch::Ok)return 1;
        repo.verifyBytes(d,result.bytes);
        std::ofstream dest(file,std::ios::binary);dest<<result.bytes;dest.close();
        if(!dest)return 1;
    }
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
