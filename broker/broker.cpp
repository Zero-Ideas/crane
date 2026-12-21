#include "crane.hpp"
#include <iostream>
#include <map>
#include <thread>
using namespace crane;

// Run behind a TLS WebSocket reverse proxy. Only opaque room hashes and
// encrypted offer/answer messages pass through this process.
struct Room {
    int host=-1,guest=-1;
    int steps=0;
    Clock::time_point joined;
    bool poll(){
        if(guest<0)return !rtcIsClosed(host);
        if(Clock::now()-joined>100s)return false;
        if(steps<3){
            int from=steps%2?host:guest,to=steps%2?guest:host;
            auto data=receive(from,65536);
            if(!data.empty()){
                sendPacket(to,data);++steps;
            } else if(rtcIsClosed(from)||rtcIsClosed(to))return false;
        } else if(rtcIsClosed(host)||rtcIsClosed(guest))return false;
        return true;
    }
    ~Room(){if(host>=0)rtcDeleteWebSocket(host);if(guest>=0)rtcDeleteWebSocket(guest);}
};
int main(int argc,char** argv){
    rtcPreload();
    Listener server(argc>1?(uint16_t)std::stoi(argv[1]):8791,"127.0.0.1");
    std::cout<<"Crane signaling on 127.0.0.1:"<<server.port()<<std::endl;
    std::map<std::string,Room> rooms;
    for(;;){
        for(int i=0;i<32;++i){
            int ws=server.accept();if(ws<0)break;
            char buf[128]={};
            bool ok=rtcGetWebSocketPath(ws,buf,sizeof buf)>0;
            std::string s=buf;
            if(ok && s.size()==49 && (s.starts_with("/host/")||s.starts_with("/join/"))){
                auto id=s.substr(6);
                if(s.starts_with("/host/") && !rooms.contains(id) && rooms.size()<512){
                    rooms[id].host=ws;continue;
                }
                auto r=rooms.find(id);
                if(s.starts_with("/join/") && r!=rooms.end() && r->second.guest<0){
                    r->second.guest=ws;r->second.joined=Clock::now();continue;
                }
            }
            rtcDeleteWebSocket(ws);
        }
        for(auto it=rooms.begin();it!=rooms.end();){
            bool alive=false;
            try{alive=it->second.poll();}catch(const std::exception&){}
            if(!alive)it=rooms.erase(it);else ++it;
        }
        std::this_thread::sleep_for(5ms);
    }
}
