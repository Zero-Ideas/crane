#pragma once
// Included inside namespace crane by transfer.cpp.
// Skips blocks the other person already has from an earlier delivery of the same files.
//
// The receiver names the files it has an older copy of. The sender, reading ahead of the transfer, announces a
// fingerprint for each of their blocks. The receiver compares with its copy and answers which ones match, and the sender
// then says "copy it" in place of the data. It waits for those answers, but not for long. Only the sender ever describes contents: a receiver that did would tell
// people about files it got from somebody else. A file's SHA-256 is still checked at the end, whichever way it was built.
namespace {
constexpr uint64_t Block=1024*1024;
std::string blockSum(const std::string& data){
    unsigned char d[16];char hex[33];
    crypto_generichash(d,sizeof d,(const unsigned char*)data.data(),data.size(),nullptr,0);
    sodium_bin2hex(hex,sizeof hex,d,sizeof d);return hex;
}
class Compare {
    struct Task {size_t file;fs::path src;uint64_t from;std::vector<std::string> sums;};   // no sums: announce the whole file
    std::mutex m;
    std::condition_variable wake;
    std::deque<Task> tasks;
    std::vector<json> results;
    std::atomic<size_t> at{0};
    std::atomic<bool> stop{false};
    uint64_t id=0;
    std::thread thread;
    void run(){
        for(;;){
            Task t;
            {std::unique_lock l(m);wake.wait(l,[&]{return stop||!tasks.empty();});if(stop)return;t=std::move(tasks.front());tasks.pop_front();}
            if(t.file<at)continue;   // the transfer is past it
            std::ifstream in(t.src,std::ios::binary);
            if(!t.sums.empty()){   // answer for every block asked about, also when the older copy is shorter or gone
                in.seekg(t.from*Block);
                json same=json::array();
                for(size_t i=0;i<t.sums.size()&&!stop;++i){
                    std::string data(Block,0);
                    in.read(data.data(),Block);data.resize((size_t)std::max<std::streamsize>(0,in.gcount()));
                    if(data.empty())break;
                    if(blockSum(data)==t.sums[i])same.push_back(t.from+i);
                }
                std::lock_guard l(m);
                results.push_back({{"op","have"},{"id",id},{"file",t.file},{"to",t.from+t.sums.size()},{"list",std::move(same)}});
                continue;
            }
            json list=json::array();uint64_t first=0,n=0;
            auto say=[&]{
                if(list.empty())return;
                std::lock_guard l(m);
                results.push_back({{"op","blocks"},{"id",id},{"file",t.file},{"from",first},{"list",std::exchange(list,json::array())}});
                first=n;
            };
            while(!stop&&t.file>=at){
                std::string data(Block,0);
                in.read(data.data(),Block);data.resize((size_t)std::max<std::streamsize>(0,in.gcount()));
                if(data.empty())break;
                list.push_back(blockSum(data));++n;
                if(n-first>=16)say();
                if(data.size()<Block)break;
            }
            say();
        }
    }
public:
    ~Compare(){reset();}
    void reset(){
        stop=true;
        {std::lock_guard l(m);tasks.clear();}
        wake.notify_one();
        if(thread.joinable())thread.join();
        results.clear();stop=false;at=0;
    }
    void add(uint64_t job,size_t file,fs::path src,uint64_t from={},std::vector<std::string> sums={}){
        std::lock_guard l(m);
        if(tasks.size()>MaxEntries*2)return;
        id=job;tasks.push_back({file,std::move(src),from,std::move(sums)});
        if(!thread.joinable())thread=std::thread([this]{run();});
        wake.notify_one();
    }
    void passed(size_t file){at=file;}
    std::vector<json> take(){std::lock_guard l(m);return std::exchange(results,{});}
};
// For each file in the offer, the newest earlier delivery beside `dest` that has one of the same name.
std::map<size_t,fs::path> olderCopies(const fs::path& dest,const std::vector<Entry>& files){
    std::map<size_t,fs::path> found;
    std::error_code e;
    std::vector<std::pair<fs::file_time_type,fs::path>> old;
    for(fs::directory_iterator it(dest,e),end;!e&&it!=end;it.increment(e)){
        std::error_code x;
        if(!utf8(it->path().filename()).starts_with("Crane-")||!ordinary(it->path())||!it->is_directory(x))continue;
        if(fs::exists(it->path()/path(files.front().rel),x))old.push_back({it->last_write_time(x),it->path()});
    }
    std::sort(old.begin(),old.end(),[](auto& a,auto& b){return a.first>b.first;});
    if(old.size()>4)old.resize(4);
    for(size_t i=0;i<files.size();++i){
        if(files[i].folder||!files[i].bytes)continue;
        for(auto& [when,dir]:old){
            auto p=dir/path(files[i].rel);
            try{
                if(!fs::exists(p,e)||!ordinary(p)||!fs::is_regular_file(p))continue;
                checkTree(p.parent_path());
            }catch(const std::exception&){continue;}
            found.emplace(i,p);break;
        }
    }
    return found;
}
}
