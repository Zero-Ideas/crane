// CranePublish: signs the releases folder into the update channel the launcher reads.
//   init    --keys K --repo R --project P [--source github:OWNER/REPO/updates]   new keys, repository and trusted root
//   sign    --keys K --repo R --releases DIR [--keep 3]                           sign every releases/<os>/<cpu>/
//   refresh --repo R (--keys K | --key FILE) [--days 30]                          re-sign only the timestamp
//   export  --repo R --out O                                                      the files to upload, GitHub names
// The key folder must be outside the project and the repository. The repository holds no secrets.
#include "author.hpp"
#include "https.hpp"
#include "target.hpp"
#include "json.hpp"
#include <sodium.h>
#include <algorithm>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>

namespace fs=std::filesystem;
using json=nlohmann::json;
namespace release=crane::release;
namespace tuf=crane::tuf;

static void check(bool ok,const std::string& why){if(!ok)throw std::runtime_error(why);}
static std::string slurp(const fs::path& p,size_t limit=512u<<20){
    std::ifstream in(p,std::ios::binary);
    check(bool(in),"Cannot read "+p.string());
    std::string out((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
    check(out.size()<=limit,"File too large: "+p.string());
    return out;
}
static void spit(const fs::path& p,const std::string& bytes){
    fs::create_directories(p.parent_path());
    auto tmp=p;tmp+=".tmp";
    {std::ofstream out(tmp,std::ios::binary|std::ios::trunc);out.write(bytes.data(),(std::streamsize)bytes.size());check(bool(out),"Cannot write "+p.string());}
    fs::rename(tmp,p);
}
static bool plainName(const std::string& s){
    return !s.empty()&&s.size()<=128&&s.front()!='.'&&s.find("..")==s.npos&&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.+")==s.npos;
}
constexpr int64_t Day=24*3600;

int main(int argc,char** argv)try{
    check(sodium_init()>=0,"Initialization failed");
    check(argc>=2,"Usage: CranePublish init|sign|refresh|export --option value ...");
    std::string cmd=argv[1];
    std::map<std::string,std::string> opt;
    for(int i=2;i<argc;i+=2){
        std::string k=argv[i];
        check(k.starts_with("--")&&i+1<argc,"Expected --option value, got "+k);
        opt[k.substr(2)]=argv[i+1];
    }
    auto path=[&](const char* k){check(opt.count(k),std::string("Missing --")+k);return fs::absolute(fs::u8path(opt[k]));};
    auto now=(int64_t)std::time(nullptr);
    json out;
    if(cmd=="init"){
        auto keys=path("keys"),repo=path("repo"),project=path("project");
        release::requireOutside(keys,project);
        release::requireOutside(keys,repo);
        release::generateKeys(keys);
        release::Author::init(repo,release::loadKeys(keys),now,180*Day);
        auto root=project/"releases"/"root.json";
        spit(root,slurp(repo/"metadata"/"1.root.json"));
        auto source=project/"releases"/"source.txt";
        if(opt.count("source"))spit(source,opt["source"]+"\n");
        check(fs::exists(source),"Pass --source github:OWNER/REPOSITORY/updates");
        out={{"keys",keys.string()},{"repository",repo.string()},{"root",root.string()},
             {"identity",tuf::identityOf({slurp(root)})}};
    }else if(cmd=="sign"){
        auto keys=path("keys"),repo=path("repo"),dir=path("releases");
        release::requireOutside(keys,dir.parent_path());
        release::requireOutside(keys,repo);
        size_t keep=opt.count("keep")?std::stoul(opt["keep"]):3;
        check(keep>=1,"--keep must be at least 1");
        release::Author author(repo,release::loadKeys(keys),now,180*Day);
        author.timestampPolicy(30*Day,true);
        json signedSets=json::array();
        for(auto& osDir:fs::directory_iterator(dir)){
            if(!osDir.is_directory())continue;
            for(auto& archDir:fs::directory_iterator(osDir.path())){
                auto manifest=archDir.path()/"release.json";
                if(!fs::is_regular_file(manifest))continue;
                auto os=archDir.path().parent_path().filename().string(),arch=archDir.path().filename().string();
                auto text=slurp(manifest,256*1024);
                auto doc=json::parse(text);
                check(doc.value("schema",0)==1&&doc.value("os","")==os&&doc.value("arch","")==arch,"release.json does not match its folder: "+manifest.string());
                auto version=doc.value("version","");
                check(plainName(version),"Invalid version in "+manifest.string());
                (void)release::compareVersions(version,"0");
                auto base=os+"/"+arch+"/";
                for(auto& [name,meta]:doc.at("files").items()){
                    check(plainName(name),"Invalid file name "+name);
                    auto bytes=slurp(archDir.path()/fs::u8path(name));
                    auto digest=tuf::sha256Hex(bytes);
                    check(digest==meta.value("sha256",""),name+" does not match release.json. Rebuild before signing.");
                    auto target=base+version+"/"+name;
                    if(auto have=author.get(target)){
                        check(have->sha256==digest,target+" was already published with different bytes. Raise the version first.");
                        continue;
                    }
                    constexpr size_t chunk=128u<<10;   // an update fetches only the pieces that differ from the version before
                    json sums=json::array();
                    for(size_t i=0;i<bytes.size();i+=chunk)sums.push_back(tuf::sha256Hex(std::string_view(bytes).substr(i,chunk)));
                    author.put(target,bytes,json{{"chunks",{{"size",chunk},{"sha256",sums}}}}.dump());
                }
                author.put(base+"release.json",text);
                // Old versions leave the channel; clients already on them keep their copy.
                std::vector<std::string> versions;
                for(auto& p:author.paths()){
                    if(!p.starts_with(base))continue;
                    auto rest=p.substr(base.size());auto slash=rest.find('/');
                    if(slash==rest.npos)continue;
                    auto v=rest.substr(0,slash);
                    if(std::find(versions.begin(),versions.end(),v)==versions.end())versions.push_back(v);
                }
                std::sort(versions.begin(),versions.end(),[](auto& a,auto& b){return release::compareVersions(a,b)>0;});
                json dropped=json::array();
                for(size_t i=keep;i<versions.size();++i){
                    if(versions[i]==version)continue;
                    for(auto& p:author.paths())if(p.starts_with(base+versions[i]+"/"))author.remove(p);
                    dropped.push_back(versions[i]);
                }
                signedSets.push_back({{"platform",os+"/"+arch},{"version",version},{"files",doc["files"].size()},{"dropped",dropped}});
            }
        }
        check(!signedSets.empty(),"No releases/<os>/<cpu>/release.json under "+dir.string());
        author.commit();
        out={{"signed",signedSets}};
    }else if(cmd=="refresh"){
        auto repo=path("repo");
        auto keyFile=opt.count("key")?path("key"):path("keys")/"timestamp.key";
        release::requireOutside(keyFile.parent_path(),repo);
        int64_t days=opt.count("days")?std::stoll(opt["days"]):30;
        check(days>=1&&days<=365,"--days must be between 1 and 365");
        auto file=repo/"metadata"/"timestamp.json";
        auto next=release::refreshTimestamp(slurp(file,1<<20),release::KeyPair::load(keyFile),now,days*Day);
        spit(file,next);
        out={{"timestamp",json::parse(next)["signed"]["version"]},{"valid_days",days}};
    }else if(cmd=="export"){
        auto repo=path("repo"),dest=path("out");
        check(!fs::exists(dest),"Choose a new output folder");
        auto state=json::parse(slurp(repo/"author-state.json",64u<<20));
        std::vector<std::string> names{"metadata/timestamp.json",
            "metadata/"+std::to_string(state.value("snapshot",0))+".snapshot.json",
            "metadata/"+std::to_string(state.value("targets",0))+".targets.json",
            "metadata/"+std::to_string(state.value("publisher",0))+".publisher.json"};
        for(auto& e:fs::directory_iterator(repo/"metadata")){
            auto n=e.path().filename().string();
            if(n.ends_with(".root.json"))names.push_back("metadata/"+n);
        }
        auto entries=state.value("entries",json::object());   // a named copy: items() must not outlive it
        for(auto& [p,v]:entries.items())names.push_back("targets/"+p);
        fs::create_directories(dest);
        json listing=json::object();
        for(auto& n:names){
            check(!n.ends_with(".key"),"Refusing to export key material");
            auto asset=release::Https::asset(n);
            fs::copy_file(repo/fs::u8path(n),dest/asset);
            listing[asset]=n;
        }
        out={{"assets",names.size()},{"folder",dest.string()},{"files",listing}};
    }else throw std::runtime_error("Unknown command "+cmd);
    std::cout<<out.dump(2)<<std::endl;
    return 0;
}catch(const std::exception& e){
    std::cerr<<json{{"error",e.what()}}.dump()<<std::endl;return 1;
}
