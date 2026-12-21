// Maintenance commands are available even when all optional tools are disabled.
static std::string entryFor(const std::string& kind){
    check(kind=="core"||kind=="launcher","Expected core or launcher");
    std::string name=kind=="core"?"Crane":"CraneLauncher";
#ifdef _WIN32
    name+=".exe";
#endif
    return name;
}
int profileSchema(){
    auto file=engineHome/"journal.db";
    if(!fs::exists(file))return Journal::latestSchema();
    sqlite3* handle=nullptr;
    auto rc=sqlite3_open_v2(utf8(file).c_str(),&handle,SQLITE_OPEN_READONLY,nullptr);
    std::unique_ptr<sqlite3,decltype(&sqlite3_close)> db(handle,sqlite3_close);
    check(rc==SQLITE_OK,"Cannot inspect the profile database");
    sqlite3_stmt* statement=nullptr;
    rc=sqlite3_prepare_v2(handle,"PRAGMA user_version",-1,&statement,nullptr);
    std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> q(statement,sqlite3_finalize);
    check(rc==SQLITE_OK&&sqlite3_step(statement)==SQLITE_ROW,"Cannot read the database schema");
    int schema=sqlite3_column_int(statement,0);
    check(schema>0,"The profile database is uninitialized");
    return schema;
}
json offline(const Args& a){
    auto root=a.at(1);
    check(root.size()==64&&root.find_first_not_of("0123456789abcdef")==root.npos,"Invalid repository identity");
    auto path=home/"managed"/root;
    check(fs::is_directory(path),"No installation for this repository");
    tuf::Store guard(path/"maintenance");guard.lock();
    auto schema=profileSchema();
    launcher::Installation inst(path,launcher::Owner::User,schema);
    if(a.front()=="status"){
        auto current=inst.active();
        json report={{"root",root},{"current",current.current},{"previous",current.previous},{"profile_schema",schema},
                     {"phase",current.trial?"interrupted-trial":"ready"}};
        for(auto& [kind,version]:current.current){
            try{inst.resolve(kind);}catch(const launcher::Error& e){
                report["phase"]="read-only repair";report["problems"][kind]=e.what();
            }
        }
        return report;
    }
    inst.recover();
    if(a.front()=="rollback"){
        check(a.at(3)=="--confirm","Confirm rollback");
        inst.rollback(a.at(2));
    }
    if(a.front()=="start"){
        auto kind=a.at(2);
        auto entry=entryFor(kind);
        auto exe=(inst.resolve(kind)/entry).u8string();
        auto profile=home.u8string();
        const char* args[]={reinterpret_cast<const char*>(exe.c_str()),nullptr,nullptr,nullptr,nullptr,nullptr};
        int next=1;
        std::string caller;
        if(kind=="core"){
            auto base=SDL_GetBasePath();check(base,"Cannot locate launcher");
            caller=utf8(crane::path(base)/entryFor("launcher"));
            args[next++]="--managed-launcher";args[next++]=caller.c_str();
        }
        if(home==engineHome){args[next++]="--profile";args[next++]=reinterpret_cast<const char*>(profile.c_str());}
        auto process=SDL_CreateProcess(args,false);
        check(process,SDL_GetError());SDL_DestroyProcess(process);
    }
    auto state=inst.active();
    return {{"root",root},{"current",state.current},{"previous",state.previous}};
}
json maintain(const Args& a,const std::string& root,tuf::Repository& repo,const tuf::Session& session,
              release::ReleaseReader& reader,release::TargetSource& targets){
    auto kind=a.at(3),entry=entryFor(kind);
    auto manifest="apps/"+kind+"/manifest.json";
    auto candidate=reader.resolve(session,manifest);
    check(candidate.package=="crane."+kind&&candidate.artifact.entry==entry,"Unexpected Crane build identity");
    auto digest=tuf::sha256Hex(json::array({root,kind,candidate.manifest.sha256,candidate.build.sha256}).dump());
    json review={{"root",root},{"kind",kind},{"version",candidate.version},{"file",candidate.artifact.file},
                 {"bytes",candidate.build.length},{"sha256",candidate.build.sha256},{"approval",digest}};
    if(a.front()=="check-update")return review;
    check(a.at(4)==digest,"Update changed. Check again before applying.");
    auto path=home/"managed"/root;
    tuf::Store guard(path/"maintenance");guard.lock();
    launcher::Installation inst(path,launcher::Owner::User,profileSchema());inst.recover();
    launcher::ProcessProbe probe(entry,{"--smoke-test"},std::chrono::seconds(30));
    launcher::UpdateOptions options;
    auto custom=json::parse(candidate.build.custom.empty()?"{}":candidate.build.custom);
    options.schemaMin=custom.value("profile_schema_min",1);
    options.schemaMax=custom.value("profile_schema_max",1);
    options.kind=kind;options.manifestPath=manifest;options.stagingDir=path/"staging";
    auto result=launcher::updateFromRelease(inst,repo,session,reader,targets,probe,options);
    review["reused"]=result.reusedBytes;review["downloaded"]=result.fetchedBytes;
    review["status"]="Active";return review;
}
