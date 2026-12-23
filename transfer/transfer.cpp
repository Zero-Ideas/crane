#include "crane.hpp"
#include "json.hpp"
#include "bulk.hpp"
#include "pool.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#ifdef __APPLE__
#include <sys/xattr.h>
#include <ctime>
#endif
#endif
#include <utility>
#include <fstream>
#include <set>
#include <map>
#include <cstring>
#include <cwctype>

namespace crane {
using json=nlohmann::json;
namespace {
constexpr uint64_t MaxBytes=1ULL<<44;
constexpr size_t MaxEntries=30000, MaxManifest=4*1024*1024, Part=16384-9, Big=1024*1024;
constexpr uint64_t Small=1024*1024;   // files up to this size are read and written several at a time
std::string randomId() {
    std::array<unsigned char,12> data; randombytes_buf(data.data(),data.size());
    char buf[25]; sodium_bin2hex(buf,sizeof buf,data.data(),data.size()); return buf;
}
#ifdef _WIN32
struct Less {
    bool operator()(const std::wstring& a,const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_LESS_THAN;
    }
};
bool ordinary(const fs::path& p) {
    auto attr=GetFileAttributesW(p.c_str());
    return attr!=INVALID_FILE_ATTRIBUTES && !(attr&FILE_ATTRIBUTE_REPARSE_POINT);
}
#else
using Less=std::less<std::string>;
bool ordinary(const fs::path& p){
    auto status=fs::symlink_status(p);
    return fs::is_directory(status)||fs::is_regular_file(status);
}
#endif
void checkTree(fs::path dir) {
    while(!dir.empty()) {
        require(ordinary(dir) && fs::is_directory(dir),"Unsafe destination directory");
        if(dir==dir.root_path()) break;
        dir=dir.parent_path();
    }
}
struct Entry {
    std::string rel;
    uint64_t bytes;
    bool folder;
    fs::path src;
    fs::file_time_type stamp{};
};
struct Job {
    uint64_t id=0, offset=0;
    std::vector<Entry> files;
    size_t index=0, sent=0;
    bool active=false, waiting=false;
    std::string manifest, ticket, expected;
    bool restoring=false, append=false;
    size_t boundary=0;
    uint64_t partial=0;
    crypto_hash_sha256_state prefix{};
    crypto_hash_sha256_state hash{};
    void advance(){++index;offset=0;}
    std::string finish(){
        unsigned char d[32];char hex[65];crypto_hash_sha256_final(&hash,d);
        sodium_bin2hex(hex,sizeof hex,d,sizeof d);return hex;
    }
};
View::Job describe(const std::vector<Entry>& files) {
    require(!files.empty() && files.size()<=MaxEntries,"Invalid item count");
    std::map<fs::path::string_type,bool,Less> seen;
    View::Job j;j.items=std::make_shared<std::vector<View::Job::Item>>();
    j.items->reserve(files.size());
    for(auto& f:files) {
        require(safePath(f.rel),"Unsupported filename or unsafe path");
        auto dest=path(f.rel);
        if(dest.has_parent_path()) {
            auto it=seen.find(dest.parent_path().native());
            require(it!=seen.end() && it->second,"Missing parent directory");
        }
        require(seen.emplace(dest.native(),f.folder).second,"Duplicate names in transfer");
        require(f.bytes<=MaxBytes-j.total && (!f.folder || !f.bytes),"Invalid batch size");
        j.total+=f.bytes;
        j.items->push_back({f.rel,f.bytes,f.folder});
    }
    j.title=files.front().rel;j.entries=files.size();j.pending=true;
    return j;
}
void progress(View::Job& v,Job& j,size_t bytes){
    j.offset+=bytes; v.done+=bytes;
}
// The speed over the last few seconds. Data that didn't have to travel doesn't count.
struct Meter {
    struct Sample { Clock::time_point at; uint64_t bytes; };
    std::deque<Sample> samples;
    const void* job=nullptr;
    void measure(View::Job& v,bool active,bool confirmed){
        if(!active||v.checking||job!=v.items.get()){samples.clear();job=v.items.get();}
        if(!active||v.checking){v.speed=0;return;}
        uint64_t all=confirmed?v.confirmed:v.done,bytes=all-std::min(all,v.reused);
        auto now=Clock::now();
        if(!samples.empty()&&now-samples.back().at<100ms)return;
        samples.push_back({now,bytes});
        while(samples.size()>2&&now-samples[1].at>=3s)samples.pop_front();
        auto& first=samples.front();
        double sec=std::chrono::duration<double>(now-first.at).count();
        v.speed=sec>0&&bytes>first.bytes?(bytes-first.bytes)/sec:0;
    }
};
}
void markInternet(const fs::path& file) {
#ifdef _WIN32
    std::ofstream zone(fs::path(file.wstring()+L":Zone.Identifier"),std::ios::binary);
    zone<<"[ZoneTransfer]\r\nZoneId=3\r\n";zone.close();
    require(zone.good(),"Cannot preserve Internet zone. Choose an NTFS folder.");
#elif defined(__APPLE__)
    char tag[80];
    snprintf(tag,sizeof tag,"0081;%llx;Crane;",(unsigned long long)std::time(nullptr));
    require(setxattr(file.c_str(),"com.apple.quarantine",tag,strlen(tag),0,XATTR_NOFOLLOW)==0,
            "Cannot mark received file as quarantined");
#else
    (void)file;
#endif
}

bool safePath(const std::string& s) {
    if(s.empty()||s.size()>1024||s.front()=='/'||s.back()=='/'||s.find("//")!=s.npos ||
       std::count(s.begin(),s.end(),'/')>64 || s.find_first_of("\\:*?\"<>|")!=s.npos) return false;
    for(unsigned char c:s) if(c<32||c==127) return false;
#ifdef _WIN32
    if(!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),(int)s.size(),nullptr,0))return false;
#else
    try{ (void)json(s).dump(); }catch(const json::type_error&){return false;}
#endif
    for(const auto& part:path(s)) {
        if(part.native().size()>255)return false;
        auto name=part.u32string();
        if(name.empty()||name.size()>255||name.back()=='.'||name.back()==' ')return false;
        for(auto c:name) if((c>=0x202a && c<=0x202e)||(c>=0x2066&&c<=0x2069))return false;
        name.resize(std::min(name.size(),name.find(U'.')));
        while(!name.empty()&&name.back()==' ')name.pop_back();
        for(auto& c:name)c=(c>='a'&&c<='z')?c-32:c;
        if(name==U"NUL"||name==U"AUX"||name==U"CON"||name==U"PRN"||name==U"CONIN$"||name==U"CONOUT$")return false;
        if(name.size()==4&&(name.starts_with(U"COM")||name.starts_with(U"LPT")) &&
           std::u32string_view(U"0123456789\u00b9\u00b2\u00b3").find(name.back())!=std::u32string_view::npos) return false;
    }
    return true;
}

#include "resume.hpp"
#include "reuse.hpp"
namespace {
std::string shaOf(const std::string& data){
    unsigned char d[32];char hex[65];
    crypto_hash_sha256(d,(const unsigned char*)data.data(),data.size());
    sodium_bin2hex(hex,sizeof hex,d,sizeof d);return hex;
}
struct Loaded {std::string data,sha;};
Loaded loadSmall(const Entry& f){
    checkTree(f.src.parent_path());
    require(ordinary(f.src),"Source replaced");
    std::ifstream in(f.src,std::ios::binary);
    require(in.good(),"Cannot open source");
    Loaded l;l.data.resize((size_t)f.bytes);
    in.read(l.data.data(),(std::streamsize)l.data.size());
    require(!in.bad()&&(uint64_t)in.gcount()==f.bytes,"Source changed during transfer");
    in.close();
    require(fs::last_write_time(f.src)==f.stamp&&fs::file_size(f.src)==f.bytes,"Source changed");
    l.sha=shaOf(l.data);return l;
}
void storeSmall(const fs::path& dst,const std::string& data,const std::string& sha){
    require(shaOf(data)==sha,"SHA-256 verification failed");
    checkTree(dst.parent_path());
#ifdef _WIN32
    HANDLE h=CreateFileW(dst.c_str(),FILE_APPEND_DATA,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    require(h!=INVALID_HANDLE_VALUE,"Cannot create received file");
    DWORD written=0;
    bool ok=data.empty()||(WriteFile(h,data.data(),(DWORD)data.size(),&written,nullptr)&&written==data.size());
    ok=CloseHandle(h)&&ok;
#else
    int h=::open(dst.c_str(),O_CREAT|O_EXCL|O_NOFOLLOW|O_WRONLY|O_CLOEXEC,0600);
    require(h>=0,"Cannot create received file");
    size_t written=0;bool ok=true;
    while(written<data.size()){
        auto n=::write(h,data.data()+written,data.size()-written);
        if(n<0&&errno==EINTR)continue;
        if(n<=0){ok=false;break;}
        written+=n;
    }
    ok=::close(h)==0&&ok;
#endif
    require(ok,"Write failed");
    markInternet(dst);
}
}

struct Peer::Impl {
    fs::path home,stage,final;
    View& v;
    std::unique_ptr<Tunnel> net;
    Bulk bulk;                   // carries the files
    std::string ice;
    bool moved=false,finishing=false;
    Job in,out;
    std::ifstream reader,partialReader;
    std::map<size_t,std::future<Loaded>> ahead;       // sending: small files being read before their turn
    std::map<size_t,std::vector<bool>> have;          // sending: blocks the receiver can copy from an older delivery
    std::map<size_t,uint64_t> answered;               // sending: files with an older copy, and the blocks answered so far
    size_t olderCount=0;bool patient=true;            // sending: how many such files there are, and whether answers still come
    std::optional<Clock::time_point> stalled;
    std::map<size_t,fs::path> older;                  // receiving: those older copies
    std::string small;                                // receiving: the small file that is arriving
    std::ifstream copying;size_t copyingFile=0;
    Compare announce,match;
    Pool readers{4},writers{8};
    ResumeStore store{home/"Resume"};
    std::map<std::string,std::string> matches;
    std::set<std::string> advertised;
    fs::path pendingStage;
#ifdef _WIN32
    HANDLE writer=INVALID_HANDLE_VALUE;
    bool writing() const{return writer!=INVALID_HANDLE_VALUE;}
    bool closeWriter(){return CloseHandle(std::exchange(writer,INVALID_HANDLE_VALUE));}
#else
    int writer=-1;
    bool writing() const{return writer>=0;}
    bool closeWriter(){return ::close(std::exchange(writer,-1))==0;}
#endif
    uint64_t serial=0,lastOffer=0;
    std::string manifest;
    Clock::time_point lastRx=Clock::now(),ping=lastRx;
    Impl(fs::path h,View& view):home(std::move(h)),v(view){}
    ~Impl(){pause();}
    void pause(){
        if(writing())closeWriter();
        stopReceiving();stopSending();
        if(in.ticket.empty()||(!in.active&&!in.restoring))discard();
        else {stage.clear();in={};v.in={};}
        pendingStage.clear();partialReader=std::ifstream();
        matches.clear();advertised.clear();
        reader=std::ifstream();out={};v.out={};
    }
    void stopReceiving(){finishing=false;writers.cancel();match.reset();older.clear();small.clear();copying=std::ifstream();}
    void stopSending(){readers.cancel();announce.reset();ahead.clear();have.clear();answered.clear();olderCount=0;patient=true;stalled.reset();}
    void discard() {
        stopReceiving();
        partialReader=std::ifstream();
        if(in.active||in.restoring)store.erase(true,in.ticket);
        pendingStage.clear();
        if(writing())closeWriter();
        if(!stage.empty()){
            std::error_code e;
            fs::remove_all(stage,e);
            stage.clear();
        }
        in={};v.in={};
    }
    void resetSend(){stopSending();store.erase(false,out.ticket);reader=std::ifstream();out={};v.out={};}
    void send(json j){sendPacket(net->channel(),"J"+j.dump());}
    // File data and what must follow it in order. Everything else goes straight through the tunnel.
    void sendOrdered(std::string packet){
        moved=true;
        bulk.send(std::move(packet));
    }
    void offer(Paths roots) {
        require(v.phase==View::Online && !v.out,"Already sending or disconnected");
        Job next;next.id=++serial;
        json list=json::array();
        auto add=[&](const fs::path& root,const fs::path& item){
            require(ordinary(item),"Links and junctions cannot be shared");
            bool dir=fs::is_directory(item);
            require(dir||fs::is_regular_file(item),"Unsupported item");
            auto rel=utf8(item.lexically_relative(root.parent_path()));
#ifdef _WIN32
            std::replace(rel.begin(),rel.end(),'\\','/');
#endif
            uint64_t bytes=dir?0:fs::file_size(item);
            next.files.push_back({rel,bytes,dir,item,fs::last_write_time(item)});
            require(next.files.size()<=MaxEntries,"Too many files");
            list.push_back({rel,bytes,dir});
        };
        for(auto& root:roots){
            add(root,root);
            if(fs::is_directory(root)) for(auto& item:fs::recursive_directory_iterator(root)) add(root,item.path());
        }
        if(!v.resumeSession.empty())next.ticket=randomId()+randomId();
        next.manifest=json{{"id",next.id},{"files",list},{"progress",true},{"ticket",next.ticket}}.dump();
        require(next.manifest.size()<=MaxManifest,"Folder listing exceeds 4 MiB");
        v.out=describe(next.files);v.sentReceipt.clear();v.notice.clear();
        out=std::move(next);
    }
    void accept(fs::path dest) {
        require(v.in.pending&&!in.restoring,"No incoming offer");
        if(dest.empty()) dest=home/"Cache"/"Received";
        dest=fs::absolute(dest).lexically_normal();
        fs::create_directories(dest);checkTree(dest);
        require(fs::space(dest).available>=v.in.total+1024*1024,"Not enough free space");
        auto id=randomId();
        final=dest/("Crane-"+id.substr(0,12));
        auto tmp=dest/(".crane-part-"+id);
#ifndef _WIN32
        require(::mkdir(tmp.c_str(),0700)==0,"Cannot create staging directory");
        stage=tmp;
#else
        require(fs::create_directory(tmp),"Cannot create staging directory");
        stage=tmp;
        SetFileAttributesW(stage.c_str(),FILE_ATTRIBUTE_HIDDEN);
#endif
        if(!in.ticket.empty()){
            try{
                store.save(true,in.ticket,{{"stage",utf8(stage)},{"files",json::parse(in.manifest).at("files")}});
            }catch(...){
                std::error_code ec;fs::remove(stage,ec);stage.clear();throw;
            }
        }
        in.active=true;v.in.pending=false;
        if(v.in.total>=Big)older=olderCopies(dest,in.files);
        send({{"op","accept"},{"id",in.id},{"progress",v.in.reports},{"older",older.size()}});
        json list=json::array();
        auto say=[&]{if(!list.empty())send({{"op","old"},{"id",in.id},{"files",std::exchange(list,json::array())}});};
        for(auto& [file,where]:older){list.push_back(file);if(list.size()>=4000)say();}
        say();
    }
    void sendData(const std::string& data,size_t from,size_t n){
        std::string packet(9+n,0);packet[0]='D';
        std::memcpy(packet.data()+1,&out.id,8);std::memcpy(packet.data()+9,data.data()+from,n);
        sendOrdered(std::move(packet));
    }
    void sendCopy(uint32_t n){
        std::string packet(13,0);packet[0]='C';
        std::memcpy(packet.data()+1,&out.id,8);std::memcpy(packet.data()+9,&n,4);
        sendOrdered(std::move(packet));
        v.out.reused+=n;
    }
    bool theyHave(size_t file,uint64_t offset){
        auto it=have.find(file);
        return it!=have.end()&&offset%Block==0&&offset/Block<it->second.size()&&it->second[offset/Block];
    }
    // True while an answer about this block is worth waiting for: comparing is much faster than most connections.
    bool wait(size_t file,uint64_t offset){
        if(!olderCount||!patient||offset%Block)return false;
        auto it=answered.find(file);
        if(answered.size()>=olderCount&&(it==answered.end()||it->second>offset/Block)){stalled.reset();return false;}
        if(!stalled)stalled=Clock::now();
        if(Clock::now()-*stalled<2s)return true;
        patient=false;return false;
    }
    // The next small file, whole. False while it is still being read.
    bool sendSmall(){
        size_t bytes=0;
        for(size_t i=out.index;i<out.files.size()&&i<out.index+256&&bytes<16*1024*1024;++i){
            auto& f=out.files[i];
            if(f.folder||f.bytes>Small)continue;
            bytes+=(size_t)f.bytes;
            if(ahead.contains(i))continue;
            auto task=std::make_shared<std::packaged_task<Loaded()>>([f]{return loadSmall(f);});
            ahead.emplace(i,task->get_future());
            readers.add((size_t)f.bytes,SIZE_MAX,[task]{(*task)();});
        }
        auto it=ahead.find(out.index);
        if(it->second.wait_for(0ms)!=std::future_status::ready)return false;
        auto l=it->second.get();ahead.erase(it);
        if(!l.data.empty()){
            if(theyHave(out.index,0))sendCopy((uint32_t)l.data.size());
            else for(size_t at=0;at<l.data.size();at+=Bulk::PacketBytes)sendData(l.data,at,std::min(Bulk::PacketBytes,l.data.size()-at));
            progress(v.out,out,l.data.size());
        }
        sendOrdered("J"+json{{"op","hash"},{"id",out.id},{"sha",l.sha}}.dump());
        out.advance();
        return true;
    }
    fs::path stagePath(const json& record){
        auto dir=path(record.at("stage").get<std::string>());
        auto name=utf8(dir.filename());
        require(dir.is_absolute()&&dir==dir.lexically_normal()&&name.starts_with(".crane-part-")&&
                name.size()==36&&name.find_first_not_of("0123456789abcdef",12)==name.npos,
                "Invalid saved destination");
        return dir;
    }
    void restoreOffer(const std::string& ticket){
        auto record=store.read(false,ticket);
        Job j;j.ticket=ticket;j.id=++serial;j.restoring=true;
        auto& list=record.at("files");
        auto& sources=record.at("sources");
        require(list.size()==sources.size()&&list.size()<=MaxEntries,"Invalid saved offer");
        for(size_t i=0;i<list.size();++i){
            auto& f=list.at(i);auto& src=sources.at(i);
            auto stamp=fs::file_time_type(fs::file_time_type::duration(src.at(1).get<int64_t>()));
            j.files.push_back({f.at(0).get<std::string>(),f.at(1).get<uint64_t>(),f.at(2).get<bool>(),
                               path(src.at(0).get<std::string>()),stamp});
        }
        j.manifest=json{{"id",j.id},{"files",list},{"progress",true},{"ticket",ticket},{"resume",true}}.dump();
        require(j.manifest.size()<=MaxManifest,"Saved manifest too large");
        v.out=describe(j.files);v.out.resume=true;
        out=std::move(j);
    }
    void resume(bool incoming){
        if(!incoming){
            require(v.out.resume,"No previous send");
            for(auto& f:out.files){
                checkTree(f.src.parent_path());
                require(ordinary(f.src)&&fs::is_directory(f.src)==f.folder&&
                    (f.folder||(fs::is_regular_file(f.src)&&fs::file_size(f.src)==f.bytes&&
                    fs::last_write_time(f.src)==f.stamp)),"Source changed. Deny and send a new copy.");
            }
            v.out.resume=false;
            return;
        }
        require(v.in.resume,"No previous receipt");
        auto bytes=savedBytes(pendingStage,in);
        require(fs::space(pendingStage).available>=v.in.total-bytes+1024*1024,"Not enough free space");
        stage=pendingStage;
        final=stage.parent_path()/("Crane-"+utf8(stage.filename()).substr(12,12));
        in.boundary=0;in.partial=0;
        for(auto& f:in.files){
            auto file=stage/path(f.rel);
            if(!fs::exists(file))break;
            if(!f.folder&&fs::file_size(file)!=f.bytes){in.partial=fs::file_size(file);in.append=true;break;}
            ++in.boundary;
        }
        crypto_hash_sha256_init(&in.prefix);
        v.in.reused=bytes;v.in.resume=false;v.in.pending=false;v.in.checking=true;
    }

    // Re-read locally in bounded slices, leaving the network and UI responsive.
    // Keep the current file's hash state for the first appended packet.
    void verifySaved(bool incoming){
        auto& j=incoming?in:out;
        auto& status=incoming?v.in:v.out;
        auto& stream=incoming?partialReader:reader;
        std::array<unsigned char,65536> buf;
        for(int k=0;k<32;++k){
            if(j.index==j.boundary&&j.offset==j.partial){
                auto digest=finishPrefix(j);
                if(incoming){
                    send({{"op","accept"},{"id",j.id},{"progress",true},{"boundary",j.boundary},
                          {"partial",j.partial},{"prefix",digest}});
                }else{
                    if(digest!=j.expected){
                        cancel(false);
                        v.error="Saved bytes differ from the source. Send a fresh copy.";
                        return;
                    }
                }
                status.reused=status.confirmed=status.done;
                status.checking=false;j.active=true;
                return;
            }
            status.current=j.index;
            auto& f=j.files.at(j.index);
            if(f.folder){j.advance();continue;}
            auto file=incoming?stage/path(f.rel):f.src;
            if(!stream.is_open()){
                checkTree(file.parent_path());
                require(ordinary(file)&&fs::is_regular_file(file),"Missing saved file");
                stream.open(file,std::ios::binary);
                require(stream.good(),"Cannot read previous transfer");
                crypto_hash_sha256_init(&j.hash);
            }
            auto limit=j.index==j.boundary?j.partial:f.bytes;
            auto n=std::min<uint64_t>(buf.size(),limit-j.offset);
            if(n){
                stream.read((char*)buf.data(),n);
                require(stream.good(),"Previous transfer changed");
                crypto_hash_sha256_update(&j.prefix,buf.data(),n);
                crypto_hash_sha256_update(&j.hash,buf.data(),n);
                j.offset+=n;status.done+=n;
            }
            if(j.offset==limit){
                stream.close();
                if(j.index<j.boundary){
                    if(incoming)markInternet(file);
                    j.advance();
                }
            }
        }
    }
    void cancel(bool incoming) {
        auto& j=incoming?in:out;
        if(!j.id)return;
        if(!incoming&&out.restoring&&j.sent<j.manifest.size())send({{"op","forget"},{"id",j.id},{"ticket",j.ticket}});
        if(incoming||j.sent)send({{"op",incoming?"decline":"abort"},{"id",j.id}});
        if(incoming){
            if(v.in.resume)stage=pendingStage;
            discard();
        }else resetSend();
        v.notice="Transfer cancelled";
    }
    void pump() {
        int ch=net->channel();
        if(!out.id)return;
        if(!bulk.agreed()){
            require(Clock::now()-bulk.since()<10s,"The other person has an older version of Crane. Update both to the newest one.");
            return;
        }
        if(v.out.total-v.out.reused>=Big)bulk.want();   // while the other side is still deciding
        for(int k=0;k<256 && out.id && !out.waiting && (out.active?bulk.room():rtcGetBufferedAmount(ch)<1024*1024);++k) {
            if(v.out.resume||v.out.checking)return;
            if(out.sent<out.manifest.size()){
                auto slice=out.manifest.substr(out.sent,Part);
                out.sent+=slice.size();
                sendPacket(ch,(out.sent==out.manifest.size()?"M":"m")+slice);
                continue;
            }
            if(!out.active)return;
            // Bound bytes queued ahead of the receiver's disk progress.
            if(v.out.reports && v.out.done-v.out.confirmed>=Bulk::WindowBytes)return;
            if(out.index==out.files.size()){
                sendOrdered("J"+json{{"op","finish"},{"id",out.id}}.dump());out.waiting=true;v.out.verifying=true;return;
            }
            v.out.current=out.index;
            auto& f=out.files[out.index];
            if(f.folder){out.advance();continue;}
            announce.passed(out.index);
            if(f.bytes&&wait(out.index,out.offset))return;
            if(!out.offset&&f.bytes<=Small){if(!sendSmall())return;continue;}
            if(!reader.is_open()){
                checkTree(f.src.parent_path());
                require(ordinary(f.src),"Source replaced");
                reader.open(f.src,std::ios::binary);
                require(reader.good(),"Cannot open source");
                if(out.offset)reader.seekg(out.offset);
                else crypto_hash_sha256_init(&out.hash);
            }
            bool copy=theyHave(out.index,out.offset);
            // Up to the next block at most, so the ones the receiver has are met at their start.
            auto n=(size_t)std::min<uint64_t>({copy?Block:Bulk::PacketBytes,f.bytes-out.offset,Block-out.offset%Block});
            if(n){
                std::string data(9+n,0);data[0]='D';
                std::memcpy(data.data()+1,&out.id,8);
                reader.read(data.data()+9,n);
                require(reader.good(),"Source changed during transfer");
                crypto_hash_sha256_update(&out.hash,(unsigned char*)data.data()+9,n);
                if(copy)sendCopy((uint32_t)n);else sendOrdered(std::move(data));
                progress(v.out,out,n);
            }
            if(out.offset==f.bytes){
                require(fs::last_write_time(f.src)==f.stamp && fs::file_size(f.src)==f.bytes,"Source changed");
                reader.close();
                sendOrdered("J"+json{{"op","hash"},{"id",out.id},{"sha",out.finish()}}.dump());
                out.advance();
            }
        }
    }
    void directories(){
        while(in.index<in.files.size() && in.files[in.index].folder) {
            auto dir=stage/path(in.files[in.index].rel);
            checkTree(dir.parent_path());
            require(fs::create_directory(dir),"Cannot create directory");
            in.advance();
        }
    }
    void received(size_t n){
        progress(v.in,in,n);
        if(v.in.reports && (v.in.done-v.in.confirmed>=256*1024 || v.in.done==v.in.total)){
            v.in.confirmed=v.in.done;
            bulk.note({{"op","progress"},{"id",in.id},{"bytes",v.in.done}});
        }
        v.in.verifying=v.in.done==v.in.total;
    }
    // The sender says the next block is the same as in an older delivery here.
    void copyBlock(const std::string& msg){
        require(in.active&&msg.size()==13,"Invalid copy");
        directories();
        uint32_t n;std::memcpy(&n,msg.data()+9,4);
        auto it=older.find(in.index);
        require(it!=older.end()&&n&&n<=Block&&in.offset%Block==0&&n<=in.files[in.index].bytes-in.offset&&small.empty(),"Invalid copy");
        if(!copying.is_open()||copyingFile!=in.index){copying=std::ifstream(it->second,std::ios::binary);copyingFile=in.index;}
        std::string data(9+n,0);data[0]='D';
        copying.seekg(in.offset);copying.read(data.data()+9,n);
        require(copying.good()&&(uint32_t)copying.gcount()==n,"The earlier copy of a file changed during the transfer. Send it again.");
        v.in.reused+=n;
        writeFile(data);
    }
    void writeFile(const std::string& msg,const json* end=nullptr) {
        require(in.active,"Unaccepted data");
        directories();
        require(in.index<in.files.size(),"Unexpected file");
        v.in.current=in.index;
        auto& f=in.files[in.index];
        auto dst=stage/path(f.rel);
        if(!writing()&&!in.append&&!in.offset&&f.bytes<=Small||!small.empty()){
            if(!end){
                size_t n=msg.size()-9;
                require(n&&n<=f.bytes-small.size(),"Unexpected byte count");
                small.append(msg,9);
                received(n);in.offset=0;   // the file isn't started until all of it is here
            }else{
                require(small.size()==f.bytes,"SHA-256 verification failed");
                auto size=small.size();
                writers.add(size,64*1024*1024,[dst,data=std::exchange(small,{}),sha=end->at("sha").get<std::string>()]{storeSmall(dst,data,sha);});
                in.advance();
            }
            return;
        }
        if(!writing()){
            checkTree(dst.parent_path());
#ifdef _WIN32
            if(in.append)require(ordinary(dst)&&fs::hard_link_count(dst)==1&&fs::file_size(dst)==in.offset,"Partial file changed");
            writer=CreateFileW(dst.c_str(),FILE_APPEND_DATA,0,nullptr,in.append?OPEN_EXISTING:CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
#else
            if(in.append)require(ordinary(dst)&&fs::hard_link_count(dst)==1&&fs::file_size(dst)==in.offset,"Partial file changed");
            writer=::open(dst.c_str(),(in.append?O_APPEND:O_CREAT|O_EXCL)|O_NOFOLLOW|O_WRONLY|O_CLOEXEC,0600);
#endif
            require(writing(),"Cannot create received file");
            if(!in.offset)crypto_hash_sha256_init(&in.hash);
            in.append=false;
        }
        if(!end) {
            size_t n=msg.size()-9;
            require(n && n<=f.bytes-in.offset,"Unexpected byte count");
#ifdef _WIN32
            DWORD written=0;
            require(WriteFile(writer,msg.data()+9,(DWORD)n,&written,nullptr)&&written==n,"Write failed");
#else
            for(size_t written=0;written<n;){
                auto count=::write(writer,msg.data()+9+written,n-written);
                if(count<0&&errno==EINTR)continue;
                require(count>0,"Write failed");
                written+=count;
            }
#endif
            crypto_hash_sha256_update(&in.hash,(const unsigned char*)msg.data()+9,n);
            received(n);
        } else {
            require(in.offset==f.bytes && end->at("sha")==in.finish(),"SHA-256 verification failed");
            require(closeWriter(),"Cannot close received file");
            require(ordinary(dst),"Destination replaced");
            markInternet(dst);
            in.advance();
        }
    }
    void processOrdered(const std::string& packet){
        require(packet[0]=='D'||packet[0]=='C'||packet[0]=='J',"Unexpected numbered packet");
        process(packet);
    }
    void process(const std::string& data) {
        if(data=="P")return;
        if(data[0]=='S'){bulk.receiveNumbered(data,[this](const std::string& p){processOrdered(p);});return;}
        if(data[0]=='m'||data[0]=='M'){
            require(bulk.agreed(),"The other person has an older version of Crane. Update both to the newest one.");
            require(!in.id && manifest.size()+data.size()-1<=MaxManifest,"Unexpected manifest");
            manifest.append(data,1);
            if(data[0]=='m')return;
            auto obj=json::parse(manifest);manifest.clear();
            Job j;j.id=obj.at("id");
            require(j.id>lastOffer && obj.at("files").is_array(),"Invalid offer");
            for(auto& entry:obj.at("files")){
                require(entry.is_array() && entry.size()==3 && entry[1].is_number_unsigned(),"Invalid entry");
                j.files.push_back({entry[0].get<std::string>(),entry[1].get<uint64_t>(),entry[2].get<bool>()});
            }
            auto description=describe(j.files);
            description.reports=obj.value("progress",false);
            if(!v.resumeSession.empty())j.ticket=obj.value("ticket","");
            require(j.ticket.empty()||validTicket(j.ticket),"Invalid transfer ticket");
            j.restoring=obj.value("resume",false);
            if(j.restoring){
                require(advertised.erase(j.ticket)==1,"Unknown resume request");
                auto record=store.read(true,j.ticket);
                require(record.at("files")==obj.at("files"),"Resume manifest changed");
                pendingStage=stagePath(record);
                description.reused=savedBytes(pendingStage,j);
                description.resume=true;
            }else if(!j.ticket.empty()){
                require(!fs::exists(store.file(true,j.ticket)),"Duplicate transfer ticket");
                j.manifest=obj.dump();
            }
            v.in=std::move(description);
            v.receivedReceipt.clear();v.notice.clear();
            lastOffer=j.id;in=std::move(j);return;
        }
        if(data[0]=='D'||data[0]=='C'){
            require(data.size()>9,"Empty frame");
            uint64_t id;std::memcpy(&id,data.data()+1,8);
            if(id==in.id && id!=0){if(data[0]=='D')writeFile(data);else copyBlock(data);}
            else require(id && id<=lastOffer,"Unexpected file data");
            return;
        }
        require(data[0]=='J',"Unknown message");
        auto obj=json::parse(data.begin()+1,data.end());
        std::string op=obj.at("op");
        uint64_t id=obj.at("id");require(id!=0,"Missing transfer ID");
        if(bulk.handle(obj))return;
        if(op=="recover"){
            auto match=matches.find(obj.at("proof").get<std::string>());
            if(match!=matches.end()&&!out.id){
                auto ticket=match->second;
                matches.erase(match);
                restoreOffer(ticket);
            }
            return;
        }
        if(op=="forget"){
            auto ticket=obj.at("ticket").get<std::string>();
            if(advertised.erase(ticket)){
                auto dir=stagePath(store.read(true,ticket));
                checkTree(dir);
                store.erase(true,ticket);
                std::error_code ec;fs::remove_all(dir,ec);
            }
            return;
        }
        if(op=="old"){
            if(id!=out.id||!out.active)return;
            for(auto& x:obj.at("files")){
                auto i=x.get<size_t>();require(i<out.files.size()&&!out.files[i].folder,"Invalid file number");
                if(answered.emplace(i,0).second)announce.add(out.id,i,out.files[i].src);
            }
            stalled.reset();
            return;
        }
        if(op=="blocks"){
            if(id!=in.id||!in.active)return;
            auto it=older.find(obj.at("file").get<size_t>());
            auto sums=obj.at("list").get<std::vector<std::string>>();
            require(it!=older.end()&&sums.size()<=64&&!sums.empty(),"Invalid block list");
            match.add(in.id,it->first,it->second,obj.at("from").get<uint64_t>(),std::move(sums));
            return;
        }
        if(op=="have"){
            if(id!=out.id||!out.active)return;
            auto i=obj.at("file").get<size_t>();require(i<out.files.size(),"Invalid file number");
            auto& blocks=have[i];blocks.resize((size_t)((out.files[i].bytes+Block-1)/Block));
            auto it=answered.find(i);require(it!=answered.end(),"Unexpected block list");
            it->second=std::max(it->second,obj.at("to").get<uint64_t>());stalled.reset();
            for(auto& x:obj.at("list")){auto n=x.get<size_t>();require(n<blocks.size(),"Invalid block number");blocks[n]=true;}
            return;
        }
        if(op=="progress"){
            if(id!=out.id)return;
            uint64_t bytes=obj.at("bytes");
            require(v.out.reports && bytes<=v.out.done,"Invalid transfer progress");
            if(bytes<=v.out.confirmed)return;   // said again after a lost connection
            v.out.confirmed=bytes;
        }else if(op=="accept"||op=="decline"||op=="commit"){
            if(id!=out.id||v.out.resume)return;
            if(op=="accept"){
                require(v.out.pending&&!v.out.resume&&!v.out.checking,"Duplicate acceptance");
                if(out.restoring){
                    out.boundary=obj.at("boundary");out.partial=obj.at("partial");
                    require(out.boundary<=out.files.size()&&(!out.partial||
                        (out.boundary<out.files.size()&&out.partial<out.files[out.boundary].bytes)),
                        "Invalid resume position");
                    out.expected=obj.at("prefix");
                    crypto_hash_sha256_init(&out.prefix);
                    v.out.checking=true;v.out.pending=false;v.out.reports=true;
                    return;
                }
                if(!out.ticket.empty()){
                    json sources=json::array();
                    for(auto& f:out.files)sources.push_back({utf8(f.src),int64_t(f.stamp.time_since_epoch().count())});
                    store.save(false,out.ticket,{{"files",json::parse(out.manifest).at("files")},{"sources",sources}});
                }
                out.active=true;v.out.pending=false;
                v.out.reports=obj.value("progress",false);
                olderCount=std::min(obj.value("older",size_t(0)),out.files.size());
            } else {
                if(op=="commit"){
                    require(out.waiting,"Premature receipt");
                    v.sentReceipt=v.out.title;
                }
                v.notice=op=="commit"?"Delivered and verified":"Peer declined or cancelled";
                resetSend();
            }
        } else if(op=="abort"){
            manifest.clear();
            if(id==in.id){
                if(v.in.resume)stage=pendingStage;
                discard();v.notice="Sender cancelled";
            }
        } else if(id==in.id) {
            if(op=="hash")writeFile(data,&obj);
            else {
                require(op=="finish" && in.active,"Unexpected end");
                directories();
                require(in.index==in.files.size()&&small.empty(),"Incomplete batch");
                finishing=true;   // once the small files are written: tick()
            }
        }
    }
    void publish(){
        finishing=false;auto id=in.id;
        copying=std::ifstream();match.reset();
        checkTree(stage);
#ifdef _WIN32
        require(SetFileAttributesW(stage.c_str(),FILE_ATTRIBUTE_NORMAL) &&
                MoveFileExW(stage.c_str(),final.c_str(),MOVEFILE_WRITE_THROUGH),"Cannot publish files");
#elif defined(__APPLE__)
        require(renamex_np(stage.c_str(),final.c_str(),RENAME_EXCL)==0,"Cannot publish files");
#else
        require(renameat2(AT_FDCWD,stage.c_str(),AT_FDCWD,final.c_str(),RENAME_NOREPLACE)==0,"Cannot publish files");
#endif
        stage.clear(); v.received=final;v.receivedReceipt=v.in.title;v.notice="Received and verified";
        discard();send({{"op","commit"},{"id",id}});
    }
    Meter inSpeed,outSpeed;
    void tick(){
        moved=false;
        if(!net)return;
        bool connected=v.phase==View::Online;
        net->tick();
        if(v.phase!=View::Online)return;
        if(!connected){
            lastRx=ping=Clock::now();
            bulk.start(net->channel(),ice,net->host(),[this](json j){send(std::move(j));});
            if(!v.resumeSession.empty()){
                for(auto& ticket:store.tickets(false))matches.emplace(proof(ticket,v.resumeSession),ticket);
                for(auto& ticket:store.tickets(true)){
                    advertised.insert(ticket);
                    send({{"op","recover"},{"id",1},{"proof",proof(ticket,v.resumeSession)}});
                }
            }
        }
        for(int k=0;k<128;++k){
            auto data=receive(net->channel(),65536);if(data.empty())break;
            lastRx=Clock::now();moved=true;process(data);
        }
        if(bulk.tick([this](const std::string& p){processOrdered(p);},[this](const std::string& p){process(p);})){lastRx=Clock::now();moved=true;}
        if(bulk.dropped()&&in.active&&v.in.reports)send({{"op","progress"},{"id",in.id},{"bytes",v.in.done}});
        v.fast=bulk.fast();
        if(Clock::now()-ping>5s){sendPacket(net->channel(),"P");ping=Clock::now();}
        require(Clock::now()-lastRx<45s,"Peer timed out");
        for(auto& m:announce.take())bulk.note(m);
        for(auto& m:match.take())bulk.note(m);
        match.passed(in.index);
        writers.check();
        if(finishing&&writers.done()){writers.check();publish();}
        if(v.in.checking)verifySaved(true);
        if(v.out.checking)verifySaved(false);
        pump();
        inSpeed.measure(v.in,in.active,false);outSpeed.measure(v.out,out.active,v.out.reports);
    }
};
Peer::Peer(fs::path home):p(std::make_unique<Impl>(std::move(home),view)){}
Peer::~Peer(){p.reset();}
void Peer::start(Config cfg,std::string invite){
    close();
    p->ice=cfg.ice;
    p->net=std::make_unique<Tunnel>(cfg,invite,view);
}
void Peer::close(){
    p->bulk.reset();p->net.reset();p->pause();p->manifest.clear();p->lastOffer=0;
    auto last=view.received;view={};view.received=last;
}
void Peer::approve(){p->net->approve();}
void Peer::answer(const std::string& reply){require(p->net!=nullptr,"No tunnel is open");p->net->answer(reply);}
void Peer::offer(Paths sources){p->offer(std::move(sources));}
void Peer::accept(fs::path dest){p->accept(std::move(dest));}
void Peer::resume(bool incoming){p->resume(incoming);}
void Peer::cancel(bool incoming){p->cancel(incoming);}
bool Peer::tick(){
    try{
        p->tick();
        auto opaque=[](const std::string& ticket){
            if(ticket.empty())return std::string();
            static const char key[]="crane-resume-ref-v1";
            unsigned char d[12];char hex[25];
            crypto_generichash(d,sizeof d,(const unsigned char*)ticket.data(),ticket.size(),(const unsigned char*)key,sizeof key-1);
            sodium_bin2hex(hex,sizeof hex,d,sizeof d);return std::string(hex);
        };
        if(view.in)view.in.ref=opaque(p->in.ticket);
        if(view.out)view.out.ref=opaque(p->out.ticket);
    }
    catch(const std::exception& e){close();view.error=e.what();}
    return p->moved;
}
}
