// Stands in for Crane.exe in launcher tests: records the arguments it was started with, one per line,
// in the file named by CRANE_PROBE_OUT, then exits.
#include <cstdlib>
#include <fstream>
int main(int argc,char** argv){
    const char* out=std::getenv("CRANE_PROBE_OUT");
    if(!out)return 2;
    std::ofstream f(out,std::ios::binary);
    for(int i=1;i<argc;++i)f<<argv[i]<<"\n";
    return 0;
}
