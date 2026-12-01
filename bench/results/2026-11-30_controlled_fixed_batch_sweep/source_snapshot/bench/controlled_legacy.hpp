#ifndef SHM_BENCH_CONTROLLED_LEGACY_HPP
#define SHM_BENCH_CONTROLLED_LEGACY_HPP
#include <shm_ipc/shm_server.hpp>
#include <shm_ipc/shm_async_client.hpp>
#include <shm_ipc/message_codec.hpp>
#include "../src/async_echo_message.hpp"

namespace controlled {
using E = shm::ErrorCode;
// Same native framing and same typed codec; any carries a stable pointer,
// avoiding per-message ownership/allocation unrelated to the transport API.
class codec final : public comm::codec::Codec {
    AsyncEchoMessage decoded{};
    uint32_t sequence=0;
public:
    int32_t EncodedSize(const std::any&) const override { return 1036; }
    int32_t Encode(const std::any& pkg, comm::byte* dst, size_t capacity, size_t* size) override {
        const auto p = std::any_cast<const AsyncEchoMessage*>(&pkg);
        if (!p || !*p) return comm::kCodecDisconnect;
        *size=1036;
        if (capacity<1036) return comm::kCodecNeedMoreBuffer;
        const shm::MsgHeader header{1028,sequence++};
        std::memcpy(dst,&header,8);
        return shm::pod_message_codec<AsyncEchoMessage>{}.encode(**p,{dst+8,1028})==E::kOk ? 1036 : comm::kCodecDisconnect;
    }
    int32_t Decode(const comm::byte* src, size_t available, std::any& pkg, size_t*) override {
        if (available<8) return 0;
        shm::MsgHeader header; std::memcpy(&header,src,8);
        if (header.len!=1028) return comm::kCodecDisconnect;
        if (available<1036) return 0;
        if (shm::pod_message_codec<AsyncEchoMessage>{}.decode({src+8,1028},decoded)!=E::kOk) return comm::kCodecDisconnect;
        pkg=static_cast<const AsyncEchoMessage*>(&decoded);
        return 1036;
    }
};
inline comm::codec::CodecPtr codec_pointer(codec& value) {
    return comm::codec::CodecPtr(comm::codec::CodecPtr{}, &value);
}
struct context {
    shm::EventLoop loop;
    E set_busy_polling(bool busy) { return loop.SetBusyPolling(busy); }
    E run() { return loop.Run(100); }
};
struct timer {
    context& ctx; int fd=-1; int64_t delay=0;
    explicit timer(context& c):ctx(c) {}
    ~timer() { cancel(); }
    template<class D> void expires_after(D duration) { delay=std::chrono::duration_cast<std::chrono::milliseconds>(duration).count(); }
    template<class F> E async_wait(F callback) {
        return ctx.loop.AddOneShotTimer(delay,[this,callback](int,short) { fd=-1;callback(E::kOk); },&fd);
    }
    void cancel() { if(fd>=0) { ctx.loop.RemoveTimer(fd);fd=-1; } }
};
struct endpoint { const char* path; explicit endpoint(const char* p):path(p) {} };
struct connection {
    context& ctx; codec wire; shm::ShmAsyncClient client; comm::TcpConnPtr peer;
    explicit connection(context& c):ctx(c),client(&c.loop) {
        client.SetCodecFactory([this] { return codec_pointer(wire); });
        client.SetCloseCallback([this](const comm::TcpConnPtr&) { ctx.loop.Stop(); });
    }
    template<class F> E async_connect(endpoint ep,F callback) {
        client.SetConnectionCallback([this,callback](const comm::TcpConnPtr& c) { peer=c; callback(E::kOk); });
        client.SetConnectErrorCallback([this,callback](bool,const std::string&) { callback(client.LastError()); });
        client.Connect(ep.path); return client.LastError();
    }
    E try_send_message(const AsyncEchoMessage& message) {
        const std::any pkg(static_cast<const AsyncEchoMessage*>(&message));
        return peer && peer->SendCmd(pkg) ? E::kOk : E::kSystem;
    }
    template<class F> E async_send_message(const AsyncEchoMessage&,F) { return E::kWouldBlock; }
    template<class F> E start_receive(AsyncEchoMessage&,F callback) {
        static_cast<shm::ShmConnection*>(peer.get())->SetMessageCallback([this,callback](const comm::TcpConnPtr&,const std::any& pkg) {
            const auto p=std::any_cast<const AsyncEchoMessage*>(&pkg);
            const auto ec = p && *p ? callback(E::kOk,**p) : E::kProtocol;
            if(ec!=E::kOk) { client.Close();ctx.loop.Stop(); }
        }); return E::kOk;
    }
    void close() { client.Close();ctx.loop.Stop(); }
};
}
#endif
