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
    std::vector<std::pair<int,Clock::time_point>> arriving;
    for(;;){
        for(int i=0;i<32&&arriving.size()<512;++i){
            int ws=server.accept();if(ws<0)break;
            arriving.push_back({ws,Clock::now()});
        }
        // A socket can be picked up just before its request is readable, and a joiner just before its host.
        std::erase_if(arriving,[&](auto& a){
            auto [ws,since]=a;
            char buf[128]={};
            bool ok=rtcGetWebSocketPath(ws,buf,sizeof buf)>0;
            std::string s=buf;
            bool host=s.starts_with("/host/"),known=ok&&s.size()==49&&(host||s.starts_with("/join/"));
            if(known){
                auto id=s.substr(6);
                auto r=rooms.find(id);
                if(host&&r==rooms.end()&&rooms.size()<512){rooms[id].host=ws;return true;}
                if(!host&&r!=rooms.end()&&r->second.guest<0){r->second.guest=ws;r->second.joined=Clock::now();return true;}
            }
            bool hopeless=ok&&(!known||host);
            if(!hopeless&&!rtcIsClosed(ws)&&Clock::now()-since<1s)return false;
            rtcDeleteWebSocket(ws);return true;
        });
        for(auto it=rooms.begin();it!=rooms.end();){
            bool alive=false;
            try{alive=it->second.poll();}catch(const std::exception&){}
            if(!alive)it=rooms.erase(it);else ++it;
        }
        std::this_thread::sleep_for(5ms);
    }
}
