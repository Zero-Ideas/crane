#pragma once
// Included inside namespace crane by transfer.cpp.
namespace {
bool validTicket(const std::string& s){
    return s.size()==48 && s.find_first_not_of("0123456789abcdef")==s.npos;
}
std::string proof(const std::string& ticket,const std::string& session){
    unsigned char digest[32];char hex[65];
    crypto_generichash(digest,sizeof digest,(const unsigned char*)session.data(),session.size(),
                       (const unsigned char*)ticket.data(),ticket.size());
    sodium_bin2hex(hex,sizeof hex,digest,sizeof digest);
    return hex;
}
std::string finishPrefix(Job& j){
    unsigned char digest[32];char hex[65];
    crypto_hash_sha256_final(&j.prefix,digest);
    sodium_bin2hex(hex,sizeof hex,digest,sizeof digest);
    return hex;
}

struct ResumeStore {
    fs::path dir;
    fs::path file(bool incoming,const std::string& ticket) const {
        require(validTicket(ticket),"Invalid resume ticket");
        return dir/((incoming?"in-":"out-")+ticket+".json");
    }
    void erase(bool incoming,const std::string& ticket) const {
        if(ticket.empty())return;
        std::error_code ec;fs::remove(file(incoming,ticket),ec);
    }
    void save(bool incoming,const std::string& ticket,const json& record) const {
        fs::create_directories(dir);checkTree(dir);
#ifndef _WIN32
        require(chmod(dir.c_str(),0700)==0,"Cannot protect resume records");
#endif
        auto dst=file(incoming,ticket);
        auto tmp=dir/(randomId()+".tmp");
        std::ofstream stream(tmp,std::ios::binary);
        stream<<record.dump();stream.close();
        require(stream.good(),"Cannot save resume information");
        fs::rename(tmp,dst);
    }
    json read(bool incoming,const std::string& ticket) const {
        auto src=file(incoming,ticket);
        checkTree(dir);
        require(ordinary(src)&&fs::is_regular_file(src)&&fs::file_size(src)<=128*1024*1024,
                "Invalid resume record");
        std::ifstream stream(src,std::ios::binary);
        return json::parse(stream);
    }
    std::vector<std::string> tickets(bool incoming) const {
        std::vector<std::string> result;
        std::string prefix=incoming?"in-":"out-";
        std::error_code ec;
        for(fs::directory_iterator it(dir,ec),end;!ec&&it!=end;it.increment(ec)){
            auto name=utf8(it->path().stem());
            if(it->path().extension()==".json"&&name.starts_with(prefix)&&validTicket(name.substr(prefix.size())))
                result.push_back(name.substr(prefix.size()));
        }
        return result;
    }
};

// The on-disk tree is the checkpoint. Never trust a saved byte counter after a crash.
// Small files are written several at once, so a crash can leave later ones without an earlier one. Those are sent again.
void trimSaved(const fs::path& stage,const Job& j){
    size_t i=0;
    for(;i<j.files.size();++i){
        auto p=stage/path(j.files[i].rel);
        if(!fs::exists(p))break;
        if(!j.files[i].folder&&(!ordinary(p)||fs::file_size(p)!=j.files[i].bytes)){++i;break;}
    }
    for(size_t k=j.files.size();k-->i;){
        auto p=stage/path(j.files[k].rel);
        if(!fs::exists(p))continue;
        require(ordinary(p)&&fs::is_directory(p)==j.files[k].folder&&(j.files[k].folder||fs::hard_link_count(p)==1),"Partial delivery changed");
        fs::remove(p);   // a folder is empty by now, or this fails
    }
}
uint64_t savedBytes(const fs::path& stage,const Job& j){
    checkTree(stage);
    trimSaved(stage,j);
    size_t count=0;
    for(auto& entry:fs::recursive_directory_iterator(stage)){
        require(ordinary(entry.path())&&++count<=j.files.size(),"Unexpected item in partial delivery");
    }
    uint64_t total=0;
    size_t found=0;
    for(auto& f:j.files){
        auto p=stage/path(f.rel);
        if(!fs::exists(p))break;
        require(ordinary(p)&&fs::is_directory(p)==f.folder,"Partial delivery changed");
        ++found;
        if(f.folder)continue;
        require(fs::is_regular_file(p)&&fs::hard_link_count(p)==1,"Unsafe partial file");
        auto size=fs::file_size(p);
        require(size<=f.bytes,"Partial file too large");
        total+=size;
        if(size!=f.bytes)break;
    }
    require(found==count,"Unexpected files in partial delivery");
    return total;
}
}
