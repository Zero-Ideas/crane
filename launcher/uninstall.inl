// Uninstall. A running program cannot delete its own executable on Windows, so the launcher copies itself to a
// temporary folder and starts that copy with --finish-uninstall. The copy waits until this launcher has exited and
// no Crane engine serves the profile, then removes Crane. Received files and user data stay unless asked for.
struct Removal {
    bool program=true;    // the files of this Crane folder, the installed modules and launcher state
    bool data=false;      // settings, transfer history, resume records, network replicas, installed applications
    bool received=false;  // the Received cache: files other people sent
};
static bool engineRunning(const fs::path& engineHome){
    try{ipc::Client probe(engineHome);return true;}
    catch(const std::exception& e){return std::string(e.what())!="ENGINE_NOT_RUNNING";}   // unsure counts as running
}
// Removes a path, retrying briefly: a just-closed process can hold files for a moment.
static void removePath(const fs::path& p,std::vector<std::string>& failed){
    std::error_code ec;
    for(int i=0;i<25;++i){
        ec.clear();
        if(!fs::exists(fs::symlink_status(p,ec)))return;
        fs::remove_all(p,ec);
        if(!ec&&!fs::exists(fs::symlink_status(p,ec)))return;
        std::this_thread::sleep_for(200ms);
    }
    failed.push_back(utf8(p));
}
// Only what a Crane archive or installation puts in its folder. Anything else the user keeps there is left alone,
// and a folder is removed only once it is empty.
static void removeProgram(const fs::path& dir,std::vector<std::string>& failed){
    std::error_code ec;
    for(auto name:{"Crane.exe","CraneLauncher.exe","CraneLauncher.exe.old","cranectl.exe","CraneBootstrap.exe","CraneBroker.exe",
                   "Crane","CraneLauncher","cranectl","CraneBootstrap","CraneBroker","README.md"})
        if(fs::is_regular_file(dir/name,ec))removePath(dir/name,failed);
    if(fs::is_directory(dir/"Crane.app",ec))removePath(dir/"Crane.app",failed);
    // releases/<os>/<cpu>/: the files each release.json lists, then the folders once empty.
    for(auto& os:fs::directory_iterator(dir/"releases",ec)){
        for(auto& arch:fs::directory_iterator(os.path(),ec)){
            try{
                auto doc=json::parse(read(arch.path()/"release.json",256*1024));
                for(auto& [name,meta]:doc.at("files").items())
                    if(plainFileName(name))removePath(arch.path()/fs::u8path(name),failed);
                removePath(arch.path()/"release.json",failed);
            }catch(const std::exception&){}
            fs::remove(arch.path(),ec);
        }
        fs::remove(os.path(),ec);
    }
    fs::remove(dir/"releases",ec);
    for(auto& e:fs::directory_iterator(dir/"modules",ec))
        if(utf8(e.path().filename()).starts_with("crane_module_"))removePath(e.path(),failed);
    for(auto& e:fs::directory_iterator(dir/"licenses",ec))
        if(e.path().extension()==".txt")removePath(e.path(),failed);
    for(auto name:{"launcher-preview.md","conformance.md"})removePath(dir/"docs"/"distribution"/name,failed);
    for(auto sub:{"modules","licenses","docs/distribution","docs"})fs::remove(dir/sub,ec);   // fails unless empty
    fs::remove(dir,ec);
}
// The launcher's own state and the installed modules. With a custom profile the launcher shares the profile
// folder with Crane's data, so only its own entries go.
static void removeLauncherState(const fs::path& root,bool customProfile,std::vector<std::string>& failed){
    if(!customProfile){removePath(root,failed);return;}
    for(auto name:{"modules","features.json","leases","launcher-seen","slots","objects","generations","home","releases","staging","trust","managed"})
        removePath(root/name,failed);
}
static void removeData(const fs::path& engineHome,const Removal& r,std::vector<std::string>& failed){
    std::error_code ec;
    if(r.data&&r.received){removePath(engineHome,failed);return;}
    if(r.received)removePath(engineHome/"Cache"/"Received",failed);
    if(!r.data)return;
    for(auto& e:fs::directory_iterator(engineHome,ec)){
        if(e.path().filename()!="Cache"){removePath(e.path(),failed);continue;}
        for(auto& c:fs::directory_iterator(e.path(),ec))if(c.path().filename()!="Received")removePath(c.path(),failed);
    }
}
static std::string flag(bool b){return b?"1":"0";}
// Starts the helper. Returns an empty string once it is running, else why not.
static std::string scheduleUninstall(const fs::path& root,const fs::path& engineHome,bool customProfile,
                                     const Removal& r,bool craneWillClose,const fs::path& log={}){
    if(!craneWillClose&&engineRunning(engineHome))return "Close Crane first, then uninstall.";
    auto self=selfPath();
    if(self.empty()||!fs::exists(self))return "Cannot locate the launcher executable.";
    auto temp=fs::temp_directory_path()/("CraneUninstall-"+std::to_string(randombytes_random()));
    std::error_code ec;
    fs::create_directories(temp,ec);
    auto helper=temp/self.filename();
    fs::copy_file(self,helper,fs::copy_options::overwrite_existing,ec);
    if(ec)return "Cannot prepare the uninstaller: "+ec.message();
#ifdef _WIN32
    auto pid=std::to_string(GetCurrentProcessId());
#else
    auto pid=std::to_string(getpid());
#endif
    std::vector<std::string> a{utf8(helper),"--finish-uninstall",pid,r.program?utf8(self.parent_path()):"-",
        utf8(root),utf8(engineHome),flag(customProfile),flag(r.data),flag(r.received),log.empty()?"-":utf8(log)};
    std::vector<const char*> args;for(auto& s:a)args.push_back(s.c_str());args.push_back(nullptr);
    auto* proc=SDL_CreateProcess(args.data(),false);
    if(!proc)return std::string("Cannot start the uninstaller: ")+SDL_GetError();
    SDL_DestroyProcess(proc);
    return {};
}
// The helper: argv after --finish-uninstall is PID PROGRAM_DIR|- ROOT ENGINE_HOME CUSTOM DATA RECEIVED LOG|-.
static int finishUninstall(const Args& a){
    check(a.size()==9,"Invalid uninstall request");
    auto pid=std::stoul(a[1]);
    fs::path program=a[2]=="-"?fs::path{}:fs::u8path(a[2]),root=fs::u8path(a[3]),engineHome=fs::u8path(a[4]);
    bool custom=a[5]=="1";Removal r{!program.empty(),a[6]=="1",a[7]=="1"};
    fs::path log=a[8]=="-"?fs::path{}:fs::u8path(a[8]);
    // Started from a double-click, the working folder is Crane's own folder, which Windows will not delete while
    // a process stands in it. Stand in this helper's temporary folder instead.
    {std::error_code ec;fs::current_path(selfPath().parent_path(),ec);}
#ifdef _WIN32
    if(HANDLE h=OpenProcess(SYNCHRONIZE,FALSE,(DWORD)pid)){WaitForSingleObject(h,60000);CloseHandle(h);}
#else
    for(int i=0;i<600&&::kill((pid_t)pid,0)==0;++i)std::this_thread::sleep_for(100ms);
#endif
    // This copy cannot delete itself; earlier copies are no longer running, so clear those out.
    {
        std::error_code ec;auto own=selfPath().parent_path();
        for(auto& e:fs::directory_iterator(fs::temp_directory_path(),ec))
            if(utf8(e.path().filename()).starts_with("CraneUninstall-")&&e.path()!=own)fs::remove_all(e.path(),ec);
    }
    json result;
    auto deadline=Clock::now()+120s;
    while(engineRunning(engineHome)&&Clock::now()<deadline)std::this_thread::sleep_for(250ms);
    if(engineRunning(engineHome)){
        result={{"removed",false},{"error","Crane is still running. Close it and uninstall again."}};
    }else{
        std::vector<std::string> failed;
        try{Console c(root,engineHome);c.run({"login-start","remove"});}catch(const std::exception&){}   // may not be registered
        removeLauncherState(root,custom,failed);
        removeData(engineHome,r,failed);
        if(r.program){unregisterApp(program,failed);removeProgram(program,failed);}
        result={{"removed",failed.empty()},{"failed",failed},{"kept_data",!r.data},{"kept_received",!r.received}};
    }
    if(!log.empty()){std::ofstream(log)<<result.dump();return result["removed"]?0:1;}
    std::string text;
    if(result.contains("error"))text=result["error"].get<std::string>();
    else if(result["removed"]){
        text="Crane was removed.";
        if(!r.data||!r.received)text+=std::string("\n\nKept: ")+(!r.data?"your Crane settings and history":"")+
            (!r.data&&!r.received?", and ":"")+(!r.received?"received files in "+utf8(engineHome/"Cache"/"Received"):"")+".";
    }else{
        text="Crane was mostly removed, but these could not be deleted:\n";
        for(auto& f:result["failed"])text+="\n"+f.get<std::string>();
    }
    SDL_ShowSimpleMessageBox(result["removed"]?SDL_MESSAGEBOX_INFORMATION:SDL_MESSAGEBOX_WARNING,"Uninstall Crane",text.c_str(),nullptr);
    return result["removed"]?0:1;
}
