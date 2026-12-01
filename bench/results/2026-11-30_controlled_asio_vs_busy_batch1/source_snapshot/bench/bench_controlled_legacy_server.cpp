#include "controlled_legacy.hpp"
#include <csignal>
#include <cstdio>
#include <cstdlib>
static shm::EventLoop* active_loop=nullptr;
static void stop(int) { if(active_loop) active_loop->Stop(); }
int main(int argc,char** argv) {
    if(argc!=3) return 2;
    shm::EventLoop loop;
    if(loop.SetBusyPolling(std::atoi(argv[2])!=0)!=shm::ErrorCode::kOk) return 2;
    controlled::codec wire;
    shm::ShmServer server(&loop,argv[1],"controlled");
    server.SetCodecFactory([&] { return controlled::codec_pointer(wire); });
    bool failed=false;
    server.SetMessageCallback([&](const comm::TcpConnPtr& peer,const std::any& pkg) {
        if(!peer->SendCmd(pkg)) { failed=true;peer->Close();loop.Stop(); }
    });
    if(!server.Start()) return 1;
    active_loop=&loop;std::signal(SIGTERM,stop);std::signal(SIGINT,stop);
    std::printf("listening on %s\n",argv[1]);std::fflush(stdout);
    const auto ec=loop.Run(100);
    server.Stop();active_loop=nullptr;
    return ec==shm::ErrorCode::kOk && !failed ? 0 : 1;
}
