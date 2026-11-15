#include "ipc.hpp"
#include "probe.hpp"
#include "selftest.hpp"
#include "runtime.hpp"
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string_view>

namespace {
bool number(const char* text,std::uint64_t& result) {
    if(!text || text[0]<'0' || text[0]>'9') return false;
    char* end=nullptr;
    errno=0;
    const auto value=std::strtoull(text,&end,0);
    if(errno || end==text || *end) return false;
    result=static_cast<std::uint64_t>(value);
    return true;
}
void usage() {
    std::cout<<"Usage:\n  ipc-cpp probe [--json]\n"
        "  ipc-cpp selftest pattern [--seed S] [--seq N] [--max-payload P] [--varlen]\n"
        "  ipc-cpp selftest corrupt [--seed S] [--iters N]\n"
        "  ipc-cpp run --out-dir DIR (--messages N | --duration-s F) [options]\n"
        "    --capacity N --max-payload N --notify poll|always|cond --spin N|auto\n"
        "    --api copy|lease --batch N --profile correctness|perf --varlen --latency\n"
        "    --warmup-s F --seed N --wait-slice-ms N --op-timeout-ms N --watchdog-s F\n"
        "    --rate N --burst N --burst-gap-us N\n"
        "    --producer-delay-us N --producer-delay-every N\n"
        "    --consumer-delay-us N --consumer-delay-every N\n"
        "    --cpu-producer N --cpu-consumer N --producer-exe PATH --consumer-exe PATH\n"
        "    --sessions N --initial-position N --initial-epoch N\n"
        "    --crash-at ROLE:POINT:N --crash-at-syscall ROLE:N --chaos N --hook NAME=VALUE\n"
        "  ipc-cpp worker ... (controller only; control fd 3, memfd 4)\n";
}
}
int main(int argc,char** argv) {
    using namespace std::literals;
    if(argc>=2 && (argv[1]=="run"sv || argv[1]=="worker"sv)) {
        try {return ipc::runtime::cli(argc,argv,argv[1]=="worker"sv);}
        catch(const std::exception& error) {std::cerr<<"ERROR: "<<error.what()<<'\n';return 4;}
    }
    if(argc==2 && argv[1]=="--help"sv) {usage();return 0;}
    if(argc==2 && argv[1]=="probe-child"sv) return ipc::probe_child();
    if(argc>=2 && argv[1]=="probe"sv) {
        if(argc==2) return ipc::probe(false);
        if(argc==3 && argv[2]=="--json"sv) return ipc::probe(true);
    } else if(argc>=3 && argv[1]=="selftest"sv) {
        const bool pattern=argv[2]=="pattern"sv;
        if(pattern || argv[2]=="corrupt"sv) {
            std::uint64_t seed=1,sequence=0,maximum=64,iterations=2000;
            bool varlen=false,valid=true;
            for(int i=3;i<argc;++i) {
                const auto key=std::string_view(argv[i]);
                if(pattern && key=="--varlen") {varlen=true;continue;}
                std::uint64_t value=0;
                if(++i>=argc || !number(argv[i],value)) {valid=false;break;}
                if(key=="--seed") seed=value;
                else if(pattern && key=="--seq") sequence=value;
                else if(pattern && key=="--max-payload") maximum=value;
                else if(!pattern && key=="--iters") iterations=value;
                else {valid=false;break;}
            }
            if(valid && pattern && maximum>=ipc::payload_min && maximum<=ipc::payload_max)
                return ipc::test::pattern_command(seed,sequence,static_cast<std::uint32_t>(maximum),varlen);
            if(valid && !pattern && iterations>0) return ipc::test::corrupt_command(seed,iterations);
        }
    }
    std::cerr<<"ERROR: invalid arguments\n";
    usage();
    return 1;
}
