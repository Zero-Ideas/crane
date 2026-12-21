// Maintenance commands are available even when all optional tools are disabled.
// Start at login. Off by default: only login-start install registers it, and the stub it registers starts
// nothing the installation has not already verified. Tests override the location with CRANE_LOGIN_RUN_SUBKEY
// and CRANE_LOGIN_VALUE_NAME so the real Run key is never touched.
static fs::path besideBootstrap(){
    auto base=SDL_GetBasePath();check(base,"Cannot locate the launcher executable");
    std::string name="CraneBootstrap";
#ifdef _WIN32
    name+=".exe";
#endif
    return crane::path(base)/name;
}
static fs::path defaultBootstrapRoot(){
#ifdef _WIN32
    PWSTR dir=nullptr;
    check(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&dir)),"Cannot locate LocalAppData");
    fs::path p=fs::path(dir)/"Crane"/"Launcher";CoTaskMemFree(dir);return p;
#else
    const char* x=std::getenv("XDG_DATA_HOME");
    fs::path base=x&&*x?fs::path(x):fs::path(std::getenv("HOME")?std::getenv("HOME"):".")/".local"/"share";
    return base/"Crane"/"Launcher";
#endif
}
json login(const Args& a){
    check(a.size()>=2,"Choose install, remove or status");
    auto action=a.at(1);
    check(action=="install"||action=="remove"||action=="status","Choose install, remove or status");
    fs::path registered;
    if(action=="install"){
        auto source=a.size()>2?fs::absolute(fs::u8path(a.at(2))):besideBootstrap();
        check(fs::is_regular_file(source),"No bootstrap executable at "+source.string());
        auto bytes=read(source,128u<<20);
        launcher::Installation inst(home,launcher::Owner::User,profileSchema());
        inst.replaceBootstrap(bytes,tuf::sha256Hex(bytes));   // digest computed from the file the caller named
        registered=inst.bootstrap();
    }
    const char* sub=std::getenv("CRANE_LOGIN_RUN_SUBKEY"),*val=std::getenv("CRANE_LOGIN_VALUE_NAME");
    fs::path subkey=fs::u8path(sub&&*sub?sub:"Software\\Microsoft\\Windows\\CurrentVersion\\Run");
    fs::path value=fs::u8path(val&&*val?val:"Crane");
    check(!value.empty(),"Choose a registration name");
#ifdef _WIN32
    auto wide=[](const fs::path& p){return p.wstring();};
    HKEY key=nullptr;
    if(action=="status"){
        if(RegOpenKeyExW(HKEY_CURRENT_USER,wide(subkey).c_str(),0,KEY_READ,&key)!=ERROR_SUCCESS)return {{"registered",false},{"path",nullptr}};
        wchar_t buf[1400];DWORD size=sizeof buf;
        LONG rc=RegQueryValueExW(key,wide(value).c_str(),nullptr,nullptr,(LPBYTE)buf,&size);
        RegCloseKey(key);
        if(rc!=ERROR_SUCCESS)return {{"registered",false},{"path",nullptr}};
        std::wstring data(buf,size/sizeof(wchar_t));while(!data.empty()&&data.back()==L'\0')data.pop_back();
        fs::path p;
        if(!data.empty()&&data.front()==L'"'){auto end=data.find(L'"',1);check(end!=std::wstring::npos,"Registered command is malformed");p=fs::path(data.substr(1,end-1));}
        else p=fs::path(data.substr(0,data.find(L' ')));
        return {{"registered",true},{"path",utf8(p)}};
    }
    if(action=="install"){
        std::wstring data=L"\""+wide(registered)+L"\" --login";
        if(home!=defaultBootstrapRoot())data+=L" --root \""+wide(home)+L"\"";   // the stub only finds the default root on its own
        check(RegCreateKeyExW(HKEY_CURRENT_USER,wide(subkey).c_str(),0,nullptr,0,KEY_SET_VALUE,nullptr,&key,nullptr)==ERROR_SUCCESS,"Cannot open the run registry key");
        LONG rc=RegSetValueExW(key,wide(value).c_str(),0,REG_SZ,(const BYTE*)data.c_str(),(DWORD)((data.size()+1)*sizeof(wchar_t)));
        RegCloseKey(key);
        check(rc==ERROR_SUCCESS,"Cannot write the run registry value");
        return {{"registered",true},{"path",utf8(registered)}};
    }
    if(RegOpenKeyExW(HKEY_CURRENT_USER,wide(subkey).c_str(),0,KEY_SET_VALUE,&key)!=ERROR_SUCCESS)return {{"registered",false},{"path",nullptr}};
    LONG rc=RegDeleteValueW(key,wide(value).c_str());
    RegCloseKey(key);
    check(rc==ERROR_SUCCESS||rc==ERROR_FILE_NOT_FOUND,"Cannot delete the run registry value");
    return {{"registered",false},{"path",nullptr}};
#else
    const char* cfg=std::getenv("XDG_CONFIG_HOME");
    fs::path file=(cfg&&*cfg?fs::path(cfg):fs::path(std::getenv("HOME")?std::getenv("HOME"):".")/".config")/"autostart"/"crane.desktop";
    if(action=="status"){
        if(!fs::exists(file))return {{"registered",false},{"path",nullptr}};
        return {{"registered",true},{"path",utf8(file)}};
    }
    if(action=="install"){
        fs::create_directories(file.parent_path());
        std::ofstream out(file);
        out<<"[Desktop Entry]\nType=Application\nName=Crane\nExec=\""<<registered.string()<<"\" --login\nX-GNOME-Autostart-enabled=true\n";
        check(bool(out),"Cannot write the autostart entry");
        return {{"registered",true},{"path",utf8(file)}};
    }
    std::error_code ec;fs::remove(file,ec);
    return {{"registered",false},{"path",nullptr}};
#endif
}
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
