#include "cache.hpp"
#include <iostream>
#include <fstream>
#include <thread>
#include <future>
#include <source_location>
#ifdef _WIN32
#include <windows.h>
#else
#include <spawn.h>
#include <unistd.h>
#include <sys/wait.h>
extern char** environ;
#endif
using namespace crane;

// Independent processes share just the invite through the child's stdin.
static int guestProcess(){
    std::string code;std::getline(std::cin,code);
    auto home=fs::canonical(fs::temp_directory_path())/("CraneReceiver-"+std::to_string(randombytes_random()));
    require(fs::create_directory(home),"test home");
    Peer peer(home);
    peer.start({"Receiver"},code);
    auto limit=Clock::now()+20s;
    while(Clock::now()<limit){
        peer.tick();
        if(peer.view.in.pending)peer.accept();
        if(!peer.view.received.empty() && peer.view.phase==View::Idle){
            std::string data;
            std::ifstream(peer.view.received/"proof.txt")>>data;
            require(data=="proof","incorrect transfer");
            fs::remove_all(home);return 0;
        }
        if(!peer.view.error.empty())throw std::runtime_error(peer.view.error);
        std::this_thread::sleep_for(2ms);
    }
    return 1;
}
static void twoProcesses(const fs::path& base,char* executable){
    Peer peer(base);
    peer.start({"Sender","","","127.0.0.1"});
    for(auto until=Clock::now()+20s;peer.view.phase!=View::Waiting;){   // a direct invite exists once candidates are gathered
        peer.tick();require(peer.view.error.empty()&&Clock::now()<until,"invite not ready");
        std::this_thread::sleep_for(2ms);
    }
    std::ofstream(base/"proof.txt")<<"proof";
    auto invite=peer.view.code+"\n";
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{sizeof sa,nullptr,TRUE};
    HANDLE r,w;require(CreatePipe(&r,&w,&sa,0),"test pipe");
    SetHandleInformation(w,HANDLE_FLAG_INHERIT,0);
    wchar_t exe[32768];GetModuleFileNameW(nullptr,exe,32768);
    STARTUPINFOW si{sizeof si};si.dwFlags=STARTF_USESTDHANDLES;
    si.hStdInput=r;si.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE);si.hStdError=GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    wchar_t args[]=L"crane_tests --guest";
    require(CreateProcessW(exe,args,nullptr,nullptr,TRUE,0,nullptr,nullptr,&si,&pi),"create guest");
    CloseHandle(pi.hThread);CloseHandle(r);
    DWORD written;
    WriteFile(w,invite.data(),(DWORD)invite.size(),&written,nullptr);CloseHandle(w);
#else
    int ends[2];
    require(pipe(ends)==0,"test pipe");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions,ends[0],STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions,ends[0]);
    posix_spawn_file_actions_addclose(&actions,ends[1]);
    char arg[]="--guest";
    char* args[]={executable,arg,nullptr};
    pid_t child;
    require(posix_spawnp(&child,executable,&actions,nullptr,args,environ)==0,"create guest");
    posix_spawn_file_actions_destroy(&actions);
    close(ends[0]);
    require(write(ends[1],invite.data(),invite.size())==(ssize_t)invite.size(),"send invite");
    close(ends[1]);
#endif
    bool sent=false;
    auto limit=Clock::now()+20s;
    while(Clock::now()<limit){
        peer.tick();
        if(peer.view.phase==View::Approval)peer.approve();
        if(peer.view.phase==View::Online){
            if(!sent){peer.offer({base/"proof.txt"});sent=true;}
            else if(!peer.view.out)break;
        }
        if(peer.view.phase==View::Idle)break;
        std::this_thread::sleep_for(2ms);
    }
    bool committed=peer.view.notice=="Delivered and verified";
    peer.close();
#ifdef _WIN32
    DWORD rc=1;
    WaitForSingleObject(pi.hProcess,22000);GetExitCodeProcess(pi.hProcess,&rc);CloseHandle(pi.hProcess);
#else
    int rc=1;
    require(waitpid(child,&rc,0)==child,"wait for guest");
#endif
    require(committed && rc==0,"two-process test failed");
    std::cout<<"Two-process transfer OK"<<std::endl;
}
static void recovery(const fs::path& base,std::string mode){
    Peer a(base/"sender"),b(base/(mode=="other"?"unrelated":"receiver"));
    auto wait=[&](auto pred){
        auto limit=Clock::now()+25s;
        while(!pred()){
            a.tick();b.tick();
            require(a.view.error.empty(),a.view.error.c_str());
            require(b.view.error.empty(),b.view.error.c_str());
            require(Clock::now()<limit,("resume timed out: received "+std::to_string(b.view.in.done)+"/"+std::to_string(b.view.in.total)+", reused "+
                    std::to_string(b.view.in.reused)+", sender \""+a.view.notice+"\", receiver \""+b.view.notice+"\"").c_str());
            std::this_thread::sleep_for(1ms);
        }
    };
    a.start({"Alice","","","127.0.0.1"});
    wait([&]{return a.view.phase==View::Waiting;});
    b.start({"Bob"},a.view.code);
    wait([&]{return a.view.phase==View::Approval;});
    a.approve();wait([&]{return a.view.phase==View::Online&&b.view.phase==View::Online;});
    if(mode=="interrupt"){
        a.offer({base/"first.txt",base/"folder"});
        wait([&]{return b.view.in.pending;});
        b.accept(base/"dest");
        wait([&]{return b.view.in.done>1024*1024;});
        require(b.view.in.done<b.view.in.total,"test must interrupt mid-file");
        std::cout<<"Interrupted after "<<b.view.in.done<<std::endl;
        std::_Exit(42); // Simulate process loss without destructors or a final checkpoint.
    }
    if(mode=="other"){
        for(int i=0;i<100;++i){a.tick();b.tick();std::this_thread::sleep_for(1ms);}
        require(!a.view.out&&!b.view.in,"disclosed to unrelated peer");
        return;
    }
    wait([&]{return a.view.out.resume;});
    require(!b.view.in,"sent without sender approval");
    if(mode=="deny-send"){
        a.cancel(false);
        wait([&]{return fs::is_empty(base/"receiver"/"Resume");});
        return;
    }
    a.resume(false);
    wait([&]{return b.view.in.resume;});
    auto saved=b.view.in.reused;
    require(!a.view.out.done,"received without approval");
    require(saved>1024*1024,("only "+std::to_string(saved)+" bytes were saved before the interruption").c_str());
    if(mode=="deny"){
        b.cancel(true);wait([&]{return !a.view.out;});
        return;
    }
    b.resume(true);
    if(mode=="damaged"){
        auto deadline=Clock::now()+20s;
        while(a.view.out||b.view.in){
            a.tick();b.tick();
            require(Clock::now()<deadline,"corruption check timed out");
        }
        require(a.view.error.starts_with("Saved bytes differ")&&b.view.received.empty(),"damaged file was published");
        return;
    }
    bool reused=false;
    wait([&]{
        if(a.view.out.reused==saved)reused=true;
        return !a.view.out&&!b.view.in;
    });
    require(reused&&b.view.received.parent_path()==base/"dest"&&!a.view.sentReceipt.empty(),"resume failed");
    std::cout<<"Reused "<<saved<<" bytes"<<std::endl;
}

// The internet path: no local listener, so the joiner's reply travels back as a pasted code.
// slowHost waits past the point where ICE gives up on the joiner's side, which the joiner must survive.
static void replyCodes(const fs::path& base,bool slowHost=false,std::string ice={}){
    Peer a(base/"ra"),b(base/"rb"),c(base/"rc");
    auto wait=[&](auto pred,auto limit){
        auto deadline=Clock::now()+limit;
        while(!pred()){
            a.tick();b.tick();c.tick();
            require(a.view.error.empty(),("A: "+a.view.error).c_str());
            require(b.view.error.empty(),("B: "+b.view.error).c_str());
            require(Clock::now()<deadline,"reply code test timed out");
            std::this_thread::sleep_for(1ms);
        }
    };
    a.start({"Alice","",ice,"192.0.2.1"});   // a documentation address: binding fails, so no local delivery
    wait([&]{return a.view.phase==View::Waiting;},20s);
    require(a.view.endpoint.empty(),"local listener should be unavailable");
    auto invite=a.view.code;
    b.start({"Bob","",ice},invite);
    wait([&]{return !b.view.reply.empty();},20s);
    if(!ice.empty()){
        require(!a.view.publicAddress.empty() && !b.view.publicAddress.empty(),"STUN server reported no public address");
        std::cout<<"STUN public addresses: host "<<a.view.publicAddress<<", joiner "<<b.view.publicAddress<<std::endl;
    }
    auto reply=b.view.reply;
    require(b.view.peer=="Alice" && b.view.phase==View::Joining,"joiner state");
    // Mismatched codes are refused with a reason and change nothing.
    c.start({"Carol","","","192.0.2.1"});
    wait([&]{return c.view.phase==View::Waiting;},20s);
    bool refused=false;
    try{c.answer(reply);}catch(const std::exception& e){refused=std::string(e.what()).find("different invitation")!=std::string::npos;}
    require(refused && c.view.phase==View::Waiting,"foreign reply accepted");
    refused=false;
    try{a.answer(invite);}catch(const std::exception& e){refused=std::string(e.what()).find("invite code")!=std::string::npos;}
    require(refused,"invite accepted as reply");
    c.close();
    if(slowHost){
        std::cout<<"Holding the reply for 50 s, past the joiner's ICE timeout..."<<std::endl;
        auto until=Clock::now()+50s;
        while(Clock::now()<until){a.tick();b.tick();require(b.view.error.empty(),("B: "+b.view.error).c_str());std::this_thread::sleep_for(5ms);}
        require(b.view.phase==View::Joining && b.view.reply==reply,"reply changed while waiting");
    }
    a.answer(reply);
    require(a.view.phase==View::Approval && a.view.peer=="Bob","reply did not reach approval");
    a.approve();
    wait([&]{return a.view.phase==View::Online&&b.view.phase==View::Online;},30s);
    require(a.view.resumeSession==b.view.resumeSession && !a.view.resumeSession.empty(),"resume binding");
    a.offer({base/"reply.txt"});wait([&]{return b.view.in.pending;},20s);
    b.accept(base/"replied");wait([&]{return !a.view.out&&!b.view.in;},20s);
    require(fs::exists(b.view.received/"reply.txt"),"reply-code transfer");
    if(!ice.empty()){   // the fast connection has to find its own way with the same server
        auto big=base/"big.bin";
        std::ofstream(big,std::ios::binary).put(1);fs::resize_file(big,64*1024*1024);
        auto before=b.view.received;bool fast=false;
        a.offer({big});wait([&]{return b.view.in.pending;},20s);
        auto asked=Clock::now();
        for(;!a.view.fast&&Clock::now()-asked<15s;std::this_thread::sleep_for(1ms)){a.tick();b.tick();}
        std::cout<<"Fast connection after "<<std::chrono::duration<double>(Clock::now()-asked).count()<<" s: "<<a.view.fast<<std::endl;
        b.accept(base/"replied");wait([&]{fast|=a.view.fast;return b.view.received!=before&&!a.view.out;},40s);
        fs::remove(big);
        require(fast,"the file did not go over the fast connection");
        std::cout<<"Fast connection through "<<ice<<" OK"<<std::endl;
    }
    std::cout<<"Reply code connection "<<(slowHost?"after ICE timeout ":"")<<"OK ("<<invite.size()<<" + "<<reply.size()<<" characters)"<<std::endl;
}

// Short codes through the meeting point (CRANE_RENDEZVOUS, a local stand-in here): the host shows a UUID, the
// joiner pastes only that, and the joiner's reply reaches the host by itself. Nobody pastes a reply code.
static void shortCodes(const fs::path& base){
    Peer a(base/"sa"),b(base/"sb"),c(base/"sc"),d(base/"sd");
    auto wait=[&](auto pred,auto limit,const char* what){
        auto deadline=Clock::now()+limit;
        while(!pred()){
            a.tick();b.tick();c.tick();d.tick();
            require(a.view.error.empty(),("A: "+a.view.error).c_str());
            require(b.view.error.empty(),("B: "+b.view.error).c_str());
            require(Clock::now()<deadline,what);
            std::this_thread::sleep_for(1ms);
        }
    };
    a.start({"Alice","","","192.0.2.1"});   // no local listener: only the meeting point can carry the reply
    wait([&]{return a.view.phase==View::Waiting;},20s,"host did not get a short code");
    auto code=a.view.code;
    require(code.size()==36&&code[8]=='-'&&code[14]=='4'&&a.view.automatic,("not a UUID code: "+code).c_str());
    // A code nobody created is refused with a reason.
    d.start({"Dan"},"00000000-0000-4000-8000-000000000000");
    b.start({"Bob"},code);
    wait([&]{return a.view.phase==View::Approval;},30s,"the reply did not reach the host by itself");
    require(a.view.peer=="Bob"&&b.view.reply.empty()&&b.view.automatic,"joiner should not need a reply code");
    // The code is used up: a second person with it is turned away.
    c.start({"Carol"},code);
    a.approve();
    wait([&]{return a.view.phase==View::Online&&b.view.phase==View::Online;},30s,"short-code peers did not connect");
    a.offer({base/"reply.txt"});wait([&]{return b.view.in.pending;},20s,"offer");
    b.accept(base/"got");wait([&]{return !a.view.out&&!b.view.in;},20s,"transfer");
    require(fs::exists(b.view.received/"reply.txt"),"short-code transfer");
    auto deadline=Clock::now()+60s;
    while(c.view.error.empty()||d.view.error.empty()){
        a.tick();b.tick();c.tick();d.tick();
        require(Clock::now()<deadline,"used and unknown codes were not refused");
        std::this_thread::sleep_for(5ms);
    }
    require(c.view.error.find("already used")!=std::string::npos,("second joiner: "+c.view.error).c_str());
    require(d.view.error.find("No invitation was found")!=std::string::npos,("unknown code: "+d.view.error).c_str());
    std::cout<<"Short code connection OK ("<<code<<"), used and unknown codes refused"<<std::endl;
}

// One host, one joiner, and an approval that takes a while, so whatever the meeting point says arrives before it.
static void onlyJoiner(const std::string& address){
    auto home=fs::canonical(fs::temp_directory_path())/("CraneJoiner-"+std::to_string(randombytes_random()));
    Peer a(home/"a"),b(home/"b");
    auto run=[&](auto pred,const char* what){
        for(auto until=Clock::now()+20s;!pred();std::this_thread::sleep_for(2ms)){
            a.tick();b.tick();
            require(a.view.error.empty(),("A: "+a.view.error).c_str());
            require(b.view.error.empty(),("B: "+b.view.error).c_str());
            require(Clock::now()<until,what);
        }
    };
    a.start({"Alice","","",address});
    run([&]{return a.view.phase==View::Waiting;},"no code");
    b.start({"Bob"},a.view.code);
    run([&]{return a.view.phase==View::Approval;},"no reply");
    auto thinking=Clock::now()+3s;
    run([&]{return Clock::now()>thinking;},"");
    require(b.view.reply.empty(),"joiner was asked to paste a reply");
    a.approve();
    run([&]{return a.view.phase==View::Online&&b.view.phase==View::Online;},"did not connect");
    std::cout<<"Only joiner OK ("<<address<<")"<<std::endl;
}

int main(int argc,char** argv){
    if(sodium_init()<0)return 1;
    rtcInitLogger(RTC_LOG_ERROR,nullptr);rtcPreload();
    int result=0;
    try{
        if(argc==4&&std::string(argv[1])=="--recovery"){
            recovery(fs::canonical(fs::path(argv[2])),argv[3]);rtcCleanup();return 0;
        }
        if(argc==3&&std::string(argv[1])=="--slow-reply"){
            auto base=fs::canonical(fs::path(argv[2]));
            std::ofstream(base/"reply.txt")<<"hello";
            replyCodes(base,true);rtcCleanup();return 0;
        }
        if(argc==3&&std::string(argv[1])=="--short-code"){
            auto base=fs::canonical(fs::path(argv[2]));
            std::ofstream(base/"reply.txt")<<"hello";
            shortCodes(base);rtcCleanup();return 0;
        }
        if(argc==3&&std::string(argv[1])=="--stun"){   // needs internet access: asks the default public STUN server
            auto base=fs::canonical(fs::path(argv[2]));
            std::ofstream(base/"reply.txt")<<"hello";
            replyCodes(base,false,DefaultIce);rtcCleanup();return 0;
        }
        if(argc==3&&std::string(argv[1])=="--only-joiner"){onlyJoiner(argv[2]);rtcCleanup();return 0;}
        if(argc>1 && std::string(argv[1])=="--guest"){
            auto rc=guestProcess();rtcCleanup();return rc;
        }
        for(auto name:{"..","../x","file:stream","x/NUL.txt","con .com","x/","C:/p","//host","x\\p","abc.","x//y","x/LPT1"})
            require(!safePath(name),"unsafe path accepted");
        require(!safePath("bad\\xff")&&!safePath("bad\\u202e.txt"),"invalid Unicode accepted");
        require(safePath("foo/hello world.txt"),"normal path rejected");
        auto base=fs::canonical(fs::temp_directory_path())/("CraneTest-"+std::to_string(randombytes_random()));
        require(fs::create_directory(base),"cannot create test folder");
        auto folder=base/path("Test \u6771"),file=folder/"data.bin";
        fs::create_directories(folder/"empty");
        std::string bytes(10*1024*1024+121,0);
        randombytes_buf(bytes.data(),bytes.size());
        std::ofstream(file,std::ios::binary).write(bytes.data(),bytes.size());
        std::ofstream(folder/"zero");
        for(int i=0;i<450;++i)std::ofstream(folder/("small-"+std::to_string(i)+".txt"))<<i;
        std::ofstream(base/"reply.txt")<<"hello";
        Config host{"Alice",argc>1?argv[1]:"","","127.0.0.1"},guest{"Bob",host.broker};
        Peer a(base/"a"),b(base/"b");
        auto wait=[&](auto pred,std::source_location at=std::source_location::current()){
            auto deadline=Clock::now()+25s;
            for(;;){
                a.tick();b.tick();
                if(!a.view.error.empty())throw std::runtime_error("A: "+a.view.error);
                if(!b.view.error.empty())throw std::runtime_error("B: "+b.view.error);
                if(pred())return;
                if(Clock::now()>=deadline){
                    auto state=[](const View& v){return " in "+std::to_string(v.in.done)+"/"+std::to_string(v.in.total)+", out "+std::to_string(v.out.confirmed)+"/"+
                        std::to_string(v.out.total)+", \""+v.notice+"\"";};
                    throw std::runtime_error("timed out at line "+std::to_string(at.line())+": A"+state(a.view)+"; B"+state(b.view));
                }
                std::this_thread::sleep_for(1ms);
            }
        };
        a.start(host);wait([&]{return a.view.phase==View::Waiting;});
        std::string invite=a.view.code;
        require(invite.find_first_of("#:")==std::string::npos,"combined address and code");
        if(host.broker.empty())require(invite.size()>100 && a.view.via=="direct" && a.view.endpoint.starts_with("127.0.0.1:"),"direct code");
        else require(invite.size()==22,"broker code");
        b.start(guest,invite);wait([&]{return a.view.phase==View::Approval;});
        require(a.view.peer=="Bob","bad display name");
        a.approve();wait([&]{return a.view.phase==View::Online&&b.view.phase==View::Online;});
        require(b.view.peer=="Alice" && a.view.code.empty(),"session not sealed");
        std::cout<<"Connected: "<<a.view.route<<std::endl;
        a.offer({folder});b.offer({base/"reply.txt"});
        wait([&]{return b.view.in.pending&&a.view.in.pending;});
        require(b.view.in.entries==454 && !fs::exists(base/"b"),"bad manifest or unsolicited writes");
        const auto& items=*b.view.in.items;
        require(items.size()==454&&items.front().folder&&a.view.in.items->front().bytes==5,"offer contents");
        require(std::any_of(items.begin(),items.end(),[&](auto& item){
            return item.path.ends_with("data.bin")&&!item.folder&&item.bytes==bytes.size();
        }),"incoming file size");
        b.accept();a.accept(base);
        bool reported=false,receivedBytes=false;
        wait([&]{
            if(b.view.in.done && b.view.in.done<b.view.in.total)receivedBytes=true;
            if(a.view.out.confirmed && a.view.out.confirmed<a.view.out.total){
                require(a.view.out.confirmed<=a.view.out.done,"impossible progress");
                reported=true;
            }
            return !b.view.in&&!a.view.out&&!a.view.in&&!b.view.out;
        });
        require(reported && receivedBytes && !a.view.sentReceipt.empty() && !a.view.receivedReceipt.empty() &&
                !b.view.sentReceipt.empty() && !b.view.receivedReceipt.empty(),"missing progress");
        std::cout<<"Both progress counters and both delivery receipts OK"<<std::endl;
        auto received=b.view.received/folder.filename();
        std::ifstream saved(received/"data.bin",std::ios::binary);
        std::string check(bytes.size(),0);
        saved.read(check.data(),check.size());saved.close();
        require(check==bytes&&fs::file_size(received/"zero")==0&&fs::is_empty(received/"empty")&&
                fs::exists(a.view.received/"reply.txt")&&fs::exists(received/"small-449.txt"),"bad files");
#ifndef _WIN32
        require((fs::status(received/"data.bin").permissions() &
                 (fs::perms::owner_exec|fs::perms::group_all|fs::perms::others_all))==fs::perms::none,
                 "received file permissions");
        fs::create_directory_symlink(base,b.view.received/"link");
#endif
        std::cout<<"Folder, empty files, binary, Unicode, bidirectional transfer OK"<<std::endl;
        auto first=b.view.received;
        a.offer({base/"reply.txt"});wait([&]{return b.view.in.pending;});
        b.accept();wait([&]{return !a.view.out&&!b.view.in;});
        auto root=base/"b"/"Cache"/"Received";
        fs::create_directory(root/".crane-part-test");
        std::vector<Delivery> history;
        require(first!=b.view.received&&readCache(root,history)&&history.size()==2,"cache delivery folders");
        for(auto& d:history){
            d.load();
            require(d.complete,"incomplete cache listing");
            if(d.dir==first)require(d.entries.size()==454&&d.files==452,"nested cache listing");
            else require(d.dir==b.view.received&&d.files==1&&d.entries.front().name=="reply.txt"&&
                         d.entries.front().type==".txt"&&d.bytes==5,"single file cache listing");
        }
        a.offer({file});wait([&]{return b.view.in.pending;});
        b.cancel(true);wait([&]{return !a.view.out;});
        auto large=base/"large.bin";   // more than can be on its way at once, so cancelling always lands in the middle
        std::ofstream(large,std::ios::binary).put(0);fs::resize_file(large,96*1024*1024);
        auto before=b.view.received;
        a.offer({large});wait([&]{return b.view.in.pending;});
        b.accept();wait([&]{return b.view.in.done>0;});
        b.cancel(true);wait([&]{return !a.view.out;});
        require(a.view.notice=="Peer declined or cancelled"&&b.view.received==before,"cancelled transfer was kept");
        a.close();
        for(int i=0;i<5000 && b.view.phase!=View::Idle;i++){b.tick();std::this_thread::sleep_for(1ms);}
        require(b.view.phase==View::Idle && fs::exists(received/"zero"),"disconnect or retention failed");
        b.start(guest,invite);
        if(host.broker.empty()){
            // Without a server a joiner cannot tell that the host has gone. It waits, sends nothing and never connects.
            for(auto until=Clock::now()+2s;Clock::now()<until;){b.tick();std::this_thread::sleep_for(1ms);}
            require(b.view.phase==View::Joining && !b.view.reply.empty() && b.view.error.empty(),"stale invite");
            b.close();
        }else{
            for(int i=0;i<5000 && b.view.phase!=View::Idle;i++){b.tick();std::this_thread::sleep_for(1ms);}
            require(b.view.phase==View::Idle,"expired invite");
        }
        std::cout<<"Decline, cancellation, disconnect, retention, expired code OK"<<std::endl;
        if(host.broker.empty())replyCodes(base);
        twoProcesses(base,argv[0]);
        fs::remove_all(base);
    }catch(std::exception& e){std::cerr<<e.what()<<std::endl;result=1;}
    rtcCleanup();return result;
}
