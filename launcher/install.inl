// Installation. Crane installs per user, without administrator rights, into one folder:
//   Windows  %LOCALAPPDATA%\Programs\Crane     macOS  ~/Applications/Crane     Linux  ~/.local/opt/Crane
// holding CraneLauncher and releases/<os>/<cpu>/. On Windows it adds a Start menu shortcut, optionally a desktop
// shortcut, and an entry under Settings > Apps whose Uninstall opens the launcher's uninstall dialog.
// Tests redirect everything with CRANE_INSTALL_DIR, CRANE_SHORTCUT_DIR and CRANE_UNINSTALL_SUBKEY.
#ifdef _WIN32
#include <shobjidl.h>
#include <objbase.h>
#endif
#ifdef _WIN32
static const char* LauncherFile="CraneLauncher.exe";
static fs::path knownFolder(REFKNOWNFOLDERID id){
    PWSTR dir=nullptr;
    check(SUCCEEDED(SHGetKnownFolderPath(id,KF_FLAG_CREATE,nullptr,&dir)),"Cannot locate a system folder");
    fs::path p(dir);CoTaskMemFree(dir);return p;
}
#else
static const char* LauncherFile="CraneLauncher";
static fs::path homeDir(){const char* h=std::getenv("HOME");return fs::path(h&&*h?h:".");}
#endif
static fs::path envPath(const char* name){const char* v=std::getenv(name);return v&&*v?fs::u8path(v):fs::path{};}
static fs::path installDir(){
    if(auto p=envPath("CRANE_INSTALL_DIR");!p.empty())return fs::absolute(p);
#ifdef _WIN32
    return knownFolder(FOLDERID_UserProgramFiles)/"Crane";
#elif defined(__APPLE__)
    return homeDir()/"Applications"/"Crane";
#else
    return homeDir()/".local"/"opt"/"Crane";
#endif
}
static bool sameFolder(const fs::path& a,const fs::path& b){std::error_code ec;return fs::equivalent(a,b,ec);}
static bool runningInstalled(){return sameFolder(selfPath().parent_path(),installDir());}
#ifdef _WIN32
static fs::path shortcutFolder(const char* sub,REFKNOWNFOLDERID id){
    if(auto p=envPath("CRANE_SHORTCUT_DIR");!p.empty())return p/sub;
    return knownFolder(id);
}
static fs::path startShortcut(){return shortcutFolder("Start Menu",FOLDERID_Programs)/"Crane.lnk";}
static fs::path desktopShortcut(){return shortcutFolder("Desktop",FOLDERID_Desktop)/"Crane.lnk";}
static std::wstring uninstallKey(){
    if(auto p=envPath("CRANE_UNINSTALL_SUBKEY");!p.empty())return p.wstring();
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Crane";
}
static void makeShortcut(const fs::path& link,const fs::path& target){
    fs::create_directories(link.parent_path());
    HRESULT init=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    struct Done{HRESULT h;~Done(){if(SUCCEEDED(h))CoUninitialize();}} done{init};
    IShellLinkW* shell=nullptr;
    check(SUCCEEDED(CoCreateInstance(CLSID_ShellLink,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&shell))),"Cannot create a shortcut");
    struct Release{IUnknown* p;~Release(){if(p)p->Release();}} r1{shell};
    shell->SetPath(target.c_str());
    shell->SetWorkingDirectory(target.parent_path().c_str());
    shell->SetDescription(L"Crane: send files to people you trust");
    shell->SetIconLocation(target.c_str(),0);
    IPersistFile* file=nullptr;
    check(SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&file))),"Cannot save a shortcut");
    Release r2{file};
    check(SUCCEEDED(file->Save(link.c_str(),TRUE)),"Cannot save the shortcut "+utf8(link));
}
static void setString(HKEY key,const wchar_t* name,const std::wstring& value){
    RegSetValueExW(key,name,0,REG_SZ,(const BYTE*)value.c_str(),DWORD((value.size()+1)*sizeof(wchar_t)));
}
static void setNumber(HKEY key,const wchar_t* name,DWORD value){RegSetValueExW(key,name,0,REG_DWORD,(const BYTE*)&value,sizeof value);}
static void registerApp(const fs::path& dir,const std::string& version,uint64_t bytes){
    HKEY key=nullptr;
    check(RegCreateKeyExW(HKEY_CURRENT_USER,uninstallKey().c_str(),0,nullptr,0,KEY_SET_VALUE,nullptr,&key,nullptr)==ERROR_SUCCESS,
          "Cannot register Crane under Settings > Apps");
    auto launcher=(dir/LauncherFile).wstring();
    setString(key,L"DisplayName",L"Crane");
    setString(key,L"DisplayVersion",fs::u8path(version).wstring());
    setString(key,L"Publisher",L"Crane");
    setString(key,L"InstallLocation",dir.wstring());
    setString(key,L"DisplayIcon",launcher);
    setString(key,L"UninstallString",L"\""+launcher+L"\" --uninstall");
    setNumber(key,L"EstimatedSize",DWORD(bytes/1024));
    setNumber(key,L"NoModify",1);setNumber(key,L"NoRepair",1);
    RegCloseKey(key);
}
static fs::path registeredLocation(){
    HKEY key=nullptr;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,uninstallKey().c_str(),0,KEY_READ,&key)!=ERROR_SUCCESS)return {};
    wchar_t buf[2048];DWORD size=sizeof buf,type=0;
    LONG rc=RegQueryValueExW(key,L"InstallLocation",nullptr,&type,(LPBYTE)buf,&size);
    RegCloseKey(key);
    if(rc!=ERROR_SUCCESS||type!=REG_SZ)return {};
    std::wstring s(buf,size/sizeof(wchar_t));while(!s.empty()&&s.back()==L'\0')s.pop_back();
    return fs::path(s);
}
#endif
// Removes the shortcuts and the Settings > Apps entry, but only for the installation in `dir`: uninstalling a
// portable copy leaves a real installation's registration alone.
static void unregisterApp(const fs::path& dir,std::vector<std::string>& failed){
#ifdef _WIN32
    auto where=registeredLocation();
    if(where.empty()||!sameFolder(where,dir)&&where!=dir)return;
    std::error_code ec;
    for(auto& link:{startShortcut(),desktopShortcut()})
        if(fs::exists(link,ec)&&!fs::remove(link,ec))failed.push_back(utf8(link));
    if(RegDeleteKeyW(HKEY_CURRENT_USER,uninstallKey().c_str())!=ERROR_SUCCESS)failed.push_back("Settings > Apps entry");
#else
    (void)dir;(void)failed;
    std::error_code ec;fs::remove(homeDir()/".local"/"share"/"applications"/"crane.desktop",ec);
#endif
}
// Copies the active release set and this launcher into the installation folder. Every copied file is checked
// against release.json before it replaces the old one, so a failed install leaves a working older one.
// The launcher is the whole installer: sent on its own, it downloads the newest signed Crane for this computer
// from the update channel and installs that. A releases folder beside it is used when it is newer, or when the
// channel cannot be reached.
// `modules` are the modules chosen before installing: only their libraries are downloaded and copied, and they are
// switched on, so the installed Crane opens with exactly those tabs. Others can be added later from Crane.
static json installCrane(Console& c,bool desktop,const std::set<std::string>& modules={}){
    auto launcherHome=c.home;
    auto target=installDir(),self=selfPath();
    check(!runningInstalled(),"Crane is already installed in "+utf8(target)+".");
    for(auto& id:modules)check(modules::bundled(id)!=nullptr,"Unknown module "+id);
    c.countInstall=false;
    struct Restore{Console& c;~Restore(){c.countInstall=true;}} restore{c};
    json fetched=nullptr;
    std::string offline;
    if(updateSource()){
        Args download{"release-download"};download.insert(download.end(),modules.begin(),modules.end());
        try{fetched=c.run(download);}
        catch(const std::exception& e){offline=e.what();release::reportLog("Could not download: "+offline);}
    }else offline="this launcher has no update channel";
    auto set=activeSet(launcherHome);
    check(set.has_value(),"Could not download Crane ("+offline+"), and there is no releases/"+platformPath()+" folder beside the launcher.");
    // Crane itself and the chosen modules' libraries. A local releases folder may hold every module; only these are copied.
    auto libraries=libraryFiles(modules);
    std::map<std::string,ReleaseFile> files;
    std::error_code ec;
    for(auto& [name,f]:set->files){
        bool wanted=!isModuleFile(name)||libraries.count(name);
        if(wanted){
            check(fs::is_regular_file(set->file(name),ec),"Crane "+set->version+" is missing "+name+". Try again.");
            files[name]=f;
        }
    }
    uint64_t setSize=0;for(auto& [n,f]:files)setSize+=f.length;
    if(!release::current||!release::current->snapshot().total){   // nothing was downloaded: the files are here already
        release::reportTotal(setSize);release::reportDownloaded(setSize);
        release::reportLog("Using Crane "+set->version+" from "+utf8(set->dir));
    }
    release::reportInstallTotal(setSize);   // green fills as these files are copied into place
    release::reportLog("Installing Crane "+set->version+" into "+utf8(target));
    auto dest=target/"releases"/platformDir();
    fs::create_directories(dest);
    // Files an older installation had that are not part of this one: from older versions, or modules not chosen
    // now (a stale copy would not match this release.json).
    for(auto& e:fs::directory_iterator(dest,ec))
        if(e.is_regular_file()&&e.path().filename()!="release.json"&&!files.count(utf8(e.path().filename())))fs::remove(e.path(),ec);
    uint64_t bytes=0;
    auto place=[&](const fs::path& from,const fs::path& to,const std::string& sha){
        auto tmp=to;tmp+=".partial";
        std::error_code ec;
        fs::copy_file(from,tmp,fs::copy_options::overwrite_existing,ec);
        check(!ec,"Cannot copy "+utf8(from.filename())+": "+ec.message());
        check(sha.empty()||modules::sha256File(tmp)==sha,utf8(from.filename())+" does not match release.json");
        fs::rename(tmp,to,ec);
        if(ec){fs::remove(tmp,ec);throw std::runtime_error("Close Crane, then install again ("+utf8(to.filename())+" is in use).");}
#ifndef _WIN32
        fs::permissions(to,fs::perms::owner_exec,fs::perm_options::add,ec);
#endif
        bytes+=fs::file_size(to,ec);
    };
    for(auto& [name,f]:files){
        place(set->file(name),dest/fs::u8path(name),f.sha256);
        release::reportInstalled(f.length);
        release::reportLog("Installed "+name+" ("+release::byteText(f.length)+", verified)");
    }
    {std::ifstream in(set->dir/"release.json",std::ios::binary);std::ofstream out(dest/"release.json",std::ios::binary);out<<in.rdbuf();}
    // The launcher from the set when it has one, so an old launcher installs the new one; else this one.
    if(set->has(LauncherFile))place(set->file(LauncherFile),target/LauncherFile,set->files.at(LauncherFile).sha256);
    else place(self,target/LauncherFile,"");
    // Switch the chosen modules on, from the files just verified, so Crane starts with them.
    if(!modules.empty()){
        Args plan{"plan"};plan.insert(plan.end(),modules.begin(),modules.end());
        auto p=c.run(plan);
        if(!p["blockers"].empty())release::reportLog("Some modules could not be added: "+p["blockers"].dump());
        else if(!p["steps"].empty()){
            Args apply{"apply",p["approval"].get<std::string>()};apply.insert(apply.end(),modules.begin(),modules.end());
            c.run(apply);
        }
    }
    auto from=self.parent_path();
    if(fs::is_regular_file(from/"README.md",ec))place(from/"README.md",target/"README.md","");
    for(auto& e:fs::directory_iterator(from/"licenses",ec))
        if(e.path().extension()==".txt"){fs::create_directories(target/"licenses");place(e.path(),target/"licenses"/e.path().filename(),"");}
    json shortcuts=json::array();
#ifdef _WIN32
    makeShortcut(startShortcut(),target/LauncherFile);shortcuts.push_back(utf8(startShortcut()));
    release::reportLog("Added the Start menu shortcut");
    if(desktop){makeShortcut(desktopShortcut(),target/LauncherFile);shortcuts.push_back(utf8(desktopShortcut()));}
    registerApp(target,set->version,bytes);
    release::reportLog("Added Crane to Settings > Apps");
#else
    (void)desktop;
#ifndef __APPLE__
    auto entry=homeDir()/".local"/"share"/"applications"/"crane.desktop";
    fs::create_directories(entry.parent_path());
    std::ofstream(entry)<<"[Desktop Entry]\nType=Application\nName=Crane\nExec=\""<<(target/LauncherFile).string()<<"\"\nTerminal=false\n";
    shortcuts.push_back(utf8(entry));
#endif
#endif
    return {{"installed",utf8(target)},{"version",set->version},{"launcher",utf8(target/LauncherFile)},{"shortcuts",shortcuts},
            {"downloaded",set->downloaded},{"modules",modules},{"channel_problem",offline.empty()?json(nullptr):json(offline)}};
}
// Starts the installed launcher with the same profile choice. Returns an empty string on success.
static std::string startInstalled(const fs::path& root,bool customProfile){
    auto exe=utf8(installDir()/LauncherFile),prof=utf8(root);
    std::vector<const char*> args{exe.c_str()};
    if(customProfile){args.push_back("--profile");args.push_back(prof.c_str());}
    args.push_back(nullptr);
    auto* proc=SDL_CreateProcess(args.data(),false);
    if(!proc)return std::string("Crane is installed, but could not be started: ")+SDL_GetError();
    SDL_DestroyProcess(proc);
    return {};
}
