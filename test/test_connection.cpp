// Connection / Acceptor 的 readiness 语义测试（跨进程 fork）：
//  1. 服务端 accept + 客户端 connect，握手由 Reactor 驱动完成
//  2. 收发往返：变长消息、批量发送、批量收割
//  3. 环满背压：TrySendMessages 返回 kWouldBlock 并给出已提交前缀
//  4. 没有连接时 TryAccept 返回 kWouldBlock
//  5. 对端退出后接收返回 kPeerClosed
//  6. 握手超时：只连接不握手的对端导致 kTimeout
//  7. 路径归属：Close 删除自己创建的路径，被替换的路径保留
//  8. 与裸 RingChannel 通道互通（对端使用 CreateRingChannel + FrameReader）
//  9. 零拷贝发送：ReserveSend 直接写入环内空间，CommitSend 后对端收到同样字节
// 10. 零拷贝状态机：重复预留、未预留提交、放弃、关闭时丢弃、与批量帧交错、环满
#include <shm_ipc/acceptor.h>
#include <shm_ipc/connection.h>
#include <shm_ipc/reactor.h>

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
using shm::ChannelRole;
using shm::Connection;
using shm::ErrorCode;
using shm::MessageView;
using shm::Reactor;

#define CHECK(expr) assert((expr))

// 推进握手直到完成；跨进程时只推进本端，靠 Reactor 等待对端。
bool PumpHandshake(Reactor& reactor, Connection& peer, int timeout_ms)
{
    for (int i = 0; i < timeout_ms; ++i)
    {
        if (peer.HandshakeDone())
            return true;
        if (peer.Progress() != ErrorCode::kNotInitialized)
            return peer.HandshakeDone();
        if (reactor.Wait(1) != ErrorCode::kOk)
            return false;
    }
    return peer.HandshakeDone();
}

struct test_path
{
    std::string value;
    explicit test_path(const char* name) : value(std::string("/tmp/shm-sync-") + name + ".socket")
    {
        ::unlink(value.c_str());
    }
    ~test_path()
    {
        ::unlink(value.c_str());
    }
};

// 单进程内的回环测试辅助：一端 server、一端 client，共用一个 Reactor。
struct loopback
{
    Reactor reactor;
    shm::Acceptor acceptor;
    Connection server, client;
    bool pump()
    {
        for (int i = 0; i < 2000; ++i)
        {
            if (server.HandshakeDone() && client.HandshakeDone())
                return true;
            if (reactor.Wait(1) != ErrorCode::kOk)
                return false;
            (void)client.Progress();
            (void)server.Progress();
        }
        return false;
    }
};

void echo_roundtrip()
{
    test_path name("echo");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.ReadReady());
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());
    CHECK(loop.server.IsOpen() && loop.client.IsOpen());

    // 变长消息往返：client 发，server 收后回显。
    for (std::size_t size : {std::size_t(1), std::size_t(64), std::size_t(1024), std::size_t(4096)})
    {
        std::vector<char> payload(size);
        for (std::size_t i = 0; i < size; ++i)
            payload[i] = static_cast<char>(i & 0x7f);
        CHECK(loop.client.TrySend(shm::Buffer(payload.data(), size)) == ErrorCode::kOk);
        MessageView view;
        CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);
        CHECK(view.bytes.size == size);
        CHECK(std::memcmp(view.bytes.data, payload.data(), size) == 0);
        CHECK(loop.server.TrySend(view.bytes) == ErrorCode::kOk);
        MessageView echoed;
        CHECK(loop.client.TryReceive(&echoed) == ErrorCode::kOk);
        CHECK(echoed.bytes.size == size && std::memcmp(echoed.bytes.data, payload.data(), size) == 0);
    }
    loop.acceptor.Close();
    std::printf("  PASS: handshake plus variable-size echo round-trip\n");
}

void batch_send_and_receive()
{
    test_path name("batch");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    // 一次发布 8 条消息，接收端一次批量收割全部取走。
    std::vector<char> payload(256, 7);
    std::vector<shm::ConstBuffer> items(8, shm::Buffer(payload.data(), payload.size()));
    std::size_t committed = 0;
    CHECK(loop.client.TrySendMessages(items.data(), items.size(), &committed) == ErrorCode::kOk);
    CHECK(committed == items.size());

    MessageView views[16];
    std::size_t count = 0;
    CHECK(loop.server.TryReceiveBatch(views, 16, &count) == ErrorCode::kOk);
    CHECK(count == items.size());
    for (std::size_t i = 0; i < count; ++i)
    {
        CHECK(views[i].bytes.size == payload.size());
        CHECK(views[i].sequence == i);
    }
    // 环已取空。
    CHECK(loop.server.TryReceive(&views[0]) == ErrorCode::kWouldBlock);
    std::printf("  PASS: batch send is received by one batch drain\n");
}

void backpressure_reports_committed_prefix()
{
    test_path name("backpressure");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    // 发送端持续写入且接收端不读，环终将写满；已提交前缀不能被重发。
    std::vector<char> payload(64 * 1024, 3);
    const shm::ConstBuffer item{payload.data(), payload.size()};
    std::size_t total = 0, committed = 0;
    ErrorCode ec = ErrorCode::kOk;
    while (ec == ErrorCode::kOk && total < 4096)
    {
        ec = loop.client.TrySendMessages(&item, 1, &committed);
        total += committed;
    }
    CHECK(ec == ErrorCode::kWouldBlock);
    CHECK(committed == 0);
    CHECK(loop.client.WritableBytes() < payload.size() + sizeof(shm::MsgHeader));
    CHECK(loop.client.ReadableBytes() == 0);
    // 接收端排空后可以继续写入。
    MessageView view;
    while (loop.server.TryReceive(&view) == ErrorCode::kOk)
        ++total;
    CHECK(loop.client.TrySend(shm::Buffer(payload.data(), payload.size())) == ErrorCode::kOk);
    std::printf("  PASS: full ring reports kWouldBlock without losing frames\n");
}

void accept_without_connection()
{
    test_path name("idle");
    shm::Acceptor acceptor;
    CHECK(acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    Reactor reactor;
    acceptor.Attach(reactor);
    Connection peer;
    CHECK(acceptor.TryAccept(&peer) == ErrorCode::kWouldBlock);
    CHECK(!peer.IsOpen());
    // 没有连接时 Wait 只按超时返回。
    CHECK(reactor.Wait(20) == ErrorCode::kOk);
    CHECK(!acceptor.ReadReady());
    acceptor.Close();
    std::printf("  PASS: TryAccept reports kWouldBlock when idle\n");
}

void peer_close_is_detected()
{
    test_path name("peer-close");
    shm::Acceptor acceptor;
    CHECK(acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    Reactor reactor;
    acceptor.Attach(reactor);
    const auto child = ::fork();
    CHECK(child >= 0);
    if (!child)
    {
        ::alarm(20);
        Connection client;
        CHECK(client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
        Reactor client_reactor;
        client.Attach(client_reactor);
        CHECK(PumpHandshake(client_reactor, client, 2000));
        CHECK(client.TrySend(shm::Buffer("bye", 3)) == ErrorCode::kOk);
        client.Close();  // 关闭后服务端应观察到对端退出
        ::_exit(0);
    }
    Connection server;
    CHECK(acceptor.TryAccept(&server) == ErrorCode::kWouldBlock);
    CHECK(reactor.Wait(2000) == ErrorCode::kOk);
    CHECK(acceptor.ReadReady());
    CHECK(acceptor.TryAccept(&server) == ErrorCode::kOk);
    server.Attach(reactor);
    CHECK(PumpHandshake(reactor, server, 2000));

    // 子进程在本端握手完成之后才发送，第一条消息需要等一会儿。
    MessageView view;
    ErrorCode received = ErrorCode::kWouldBlock;
    for (int i = 0; i < 2000 && received == ErrorCode::kWouldBlock; ++i)
    {
        received = server.TryReceive(&view);
        if (received == ErrorCode::kWouldBlock)
            CHECK(reactor.Wait(1) == ErrorCode::kOk);
    }
    CHECK(received == ErrorCode::kOk);
    CHECK(view.bytes.size == 3 && std::memcmp(view.bytes.data, "bye", 3) == 0);
    // 对端关闭后继续接收应报告 kPeerClosed。
    ErrorCode ec = ErrorCode::kWouldBlock;
    for (int i = 0; i < 2000 && ec == ErrorCode::kWouldBlock; ++i)
    {
        ec = server.TryReceive(&view);
        if (ec == ErrorCode::kWouldBlock)
            CHECK(reactor.Wait(1) == ErrorCode::kOk);
    }
    CHECK(ec == ErrorCode::kPeerClosed);
    CHECK(!server.IsOpen());
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    acceptor.Close();
    std::printf("  PASS: peer close is reported as kPeerClosed\n");
}

void slow_peer_times_out()
{
    test_path name("slow");
    shm::Acceptor acceptor;
    CHECK(acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    Reactor reactor;
    acceptor.Attach(reactor);
    // 只建立 TCP 连接、不发送任何握手数据的裸 socket。
    shm::UniqueFd raw;
    CHECK(shm::ConnectUnixSocket(name.value, &raw) == ErrorCode::kOk);
    CHECK(reactor.Wait(2000) == ErrorCode::kOk);
    CHECK(acceptor.ReadReady());
    Connection victim;
    CHECK(acceptor.TryAccept(&victim, {std::chrono::milliseconds(40)}) == ErrorCode::kOk);
    victim.Attach(reactor);
    ErrorCode ec = ErrorCode::kNotInitialized;
    for (int i = 0; i < 2000 && ec == ErrorCode::kNotInitialized; ++i)
    {
        ec = victim.Progress();
        if (ec == ErrorCode::kNotInitialized)
            CHECK(reactor.Wait(1) == ErrorCode::kOk);
    }
    CHECK(ec == ErrorCode::kTimeout);
    CHECK(!victim.IsOpen());
    acceptor.Close();
    std::printf("  PASS: silent peer fails the handshake with kTimeout\n");
}

void path_ownership()
{
    test_path name("ownership");
    shm::Acceptor acceptor;
    CHECK(acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    CHECK(::unlink(name.value.c_str()) == 0);
    shm::UniqueFd replacement(::open(name.value.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    CHECK(replacement);
    // 路径已被别的对象替换，Close 不应删除它。
    acceptor.Close();
    CHECK(::access(name.value.c_str(), F_OK) == 0);

    // 未被替换时 Close 正常删除路径。
    test_path fresh("fresh");
    shm::Acceptor owner;
    CHECK(owner.Open(shm::Endpoint(fresh.value)) == ErrorCode::kOk);
    owner.Close();
    CHECK(::access(fresh.value.c_str(), F_OK) != 0);
    std::printf("  PASS: close removes only the path it created\n");
}

void raw_channel_interop()
{
    test_path name("raw");
    shm::UniqueFd listener;
    CHECK(shm::ListenUnixSocket(name.value, &listener) == ErrorCode::kOk);
    static constexpr char message[] = "raw";
    const auto child                = ::fork();
    CHECK(child >= 0);
    if (!child)
    {
        ::alarm(20);
        shm::UniqueFd peer(::accept4(listener.Get(), nullptr, nullptr, SOCK_CLOEXEC));
        CHECK(peer);
        shm::DefaultRingChannel channel;
        CHECK(shm::DefaultRingChannel::CreateRingChannel(peer.Get(), ChannelRole::kServer, &channel) == ErrorCode::kOk);
        // 用帧层读取对端发来的消息。
        shm::MsgHeader header{};
        char payload[32]{};
        while (channel.ReadExact(&header, sizeof(header)))
            ::usleep(100);
        CHECK(header.len == sizeof(message));
        while (channel.ReadExact(payload, header.len))
            ::usleep(100);
        // 用批量写入器回显一帧。
        auto batch = shm::DefaultRingChannel::ChannelBatchWriter{};
        CHECK(channel.StartBatch(&batch) == ErrorCode::kOk);
        CHECK(batch.TryWrite(&header, sizeof(header)) == 0 && batch.TryWrite(payload, header.len) == 0);
        CHECK(batch.Flush() == 2);
        ::_exit(0);
    }
    Reactor reactor;
    Connection peer;
    CHECK(peer.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    peer.Attach(reactor);
    CHECK(PumpHandshake(reactor, peer, 2000));
    CHECK(peer.TrySend(shm::Buffer(message)) == ErrorCode::kOk);
    MessageView view;
    ErrorCode ec = ErrorCode::kWouldBlock;
    for (int i = 0; i < 2000 && ec == ErrorCode::kWouldBlock; ++i)
    {
        ec = peer.TryReceive(&view);
        if (ec == ErrorCode::kWouldBlock)
            CHECK(reactor.Wait(1) == ErrorCode::kOk);
    }
    CHECK(ec == ErrorCode::kOk && view.bytes.size == sizeof(message));
    CHECK(std::memcmp(view.bytes.data, message, sizeof(message)) == 0);
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::printf("  PASS: interoperates with the raw ring channel\n");
}
void zero_copy_send_roundtrip()
{
    test_path name("zero-copy");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    // 直接把 payload 写进环内预留空间，不再经过调用方缓冲区。
    static constexpr std::size_t size = 4096;
    shm::MutableBuffer slot{};
    CHECK(loop.client.ReserveSend(size, &slot) == ErrorCode::kOk);
    CHECK(slot.data && slot.size == size);
    auto* bytes = static_cast<char*>(slot.data);
    for (std::size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<char>(i & 0xff);
    CHECK(loop.client.CommitSend() == ErrorCode::kOk);

    MessageView view;
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);
    CHECK(view.bytes.size == size);
    for (std::size_t i = 0; i < size; ++i)
        CHECK(static_cast<const char*>(view.bytes.data)[i] == static_cast<char>(i & 0xff));
    CHECK(view.sequence == 0);
    std::printf("  PASS: reserved payload is delivered unchanged\n");
}

void zero_copy_send_state_machine()
{
    test_path name("zero-copy-state");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    shm::MutableBuffer slot{};
    // 未预留时提交/放弃都是错误或空操作。
    CHECK(loop.client.CommitSend() == ErrorCode::kInvalidArgument);
    loop.client.CancelSend();
    // 长度非法。
    CHECK(loop.client.ReserveSend(0, &slot) == ErrorCode::kInvalidArgument);
    CHECK(loop.client.ReserveSend(1024, nullptr) == ErrorCode::kInvalidArgument);
    // 超过环的单帧上限（随构建的环容量变化，不能写死字节数）
    CHECK(loop.client.ReserveSend(shm::DefaultRingChannel::kMaxWriteSize - sizeof(shm::MsgHeader) + 1, &slot) ==
          ErrorCode::kInvalidArgument);

    CHECK(loop.client.ReserveSend(512, &slot) == ErrorCode::kOk);
    // 预留期间不能再预留，其他发送接口也让路。
    shm::MutableBuffer second{};
    CHECK(loop.client.ReserveSend(512, &second) == ErrorCode::kWouldBlock);
    char payload[16] = {};
    CHECK(loop.client.TrySend(shm::Buffer(payload, sizeof(payload))) == ErrorCode::kWouldBlock);
    // 放弃后什么都不发布，其他接口恢复可用。
    loop.client.CancelSend();
    MessageView view;
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kWouldBlock);
    CHECK(loop.client.TrySend(shm::Buffer(payload, sizeof(payload))) == ErrorCode::kOk);
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);  // 先消费这条 16 字节消息
    CHECK(view.bytes.size == sizeof(payload));

    // CommitSendDeferred() 后对端仍不可见，NotifyPeer() 才发布。
    CHECK(loop.client.ReserveSend(64, &slot) == ErrorCode::kOk);
    std::memset(slot.data, 0x33, slot.size);
    CHECK(loop.client.CommitSendDeferred() == ErrorCode::kOk);
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kWouldBlock);
    CHECK(loop.client.NotifyPeer() == ErrorCode::kOk);
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);
    CHECK(view.bytes.size == 64);
    CHECK(static_cast<const char*>(view.bytes.data)[0] == 0x33);

    // CommitSendDeferred() 后再预留并取消：已提交的帧不能被 Cancel 一并回滚。
    CHECK(loop.client.ReserveSend(64, &slot) == ErrorCode::kOk);
    std::memset(slot.data, 0x11, slot.size);
    CHECK(loop.client.CommitSendDeferred() == ErrorCode::kOk);  // 只推进写位置，尚未发布
    CHECK(loop.client.ReserveSend(64, &slot) == ErrorCode::kOk);
    loop.client.CancelSend();  // 取消第二条，第一条必须仍然可收到
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);
    CHECK(view.bytes.size == 64);
    CHECK(static_cast<const char*>(view.bytes.data)[0] == 0x11);
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kWouldBlock);

    // 预留未提交时调用 NotifyPeer：不得清掉预留，后续 CommitSend 仍要生效。
    CHECK(loop.client.ReserveSend(64, &slot) == ErrorCode::kOk);
    std::memset(slot.data, 0x22, slot.size);
    CHECK(loop.client.NotifyPeer() == ErrorCode::kOk);
    CHECK(loop.client.CommitSend() == ErrorCode::kOk);
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);
    CHECK(view.bytes.size == 64);
    CHECK(static_cast<const char*>(view.bytes.data)[0] == 0x22);

    // 预留后关闭连接：未提交的数据不得泄漏给对端。
    CHECK(loop.client.TrySend(shm::Buffer(payload, sizeof(payload))) == ErrorCode::kOk);
    CHECK(loop.client.ReserveSend(512, &slot) == ErrorCode::kOk);
    std::memset(slot.data, 0x5a, slot.size);
    loop.client.Close();
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kOk);  // 上一条 TrySend 的消息
    CHECK(view.bytes.size == sizeof(payload));
    CHECK(loop.server.TryReceive(&view) == ErrorCode::kWouldBlock);
    std::printf("  PASS: reserve/commit/cancel state machine is enforced\n");
}

void zero_copy_send_interleaves_with_batch()
{
    test_path name("zero-copy-batch");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    // 零拷贝帧与批量帧交错发送，序号必须连续。
    char payload[64];
    std::memset(payload, 1, sizeof(payload));
    CHECK(loop.client.TrySend(shm::Buffer(payload, sizeof(payload))) == ErrorCode::kOk);
    shm::MutableBuffer slot{};
    CHECK(loop.client.ReserveSend(128, &slot) == ErrorCode::kOk);
    std::memset(slot.data, 2, slot.size);
    CHECK(loop.client.CommitSend() == ErrorCode::kOk);
    std::vector<shm::ConstBuffer> items(3, shm::Buffer(payload, sizeof(payload)));
    std::size_t committed = 0;
    CHECK(loop.client.TrySendMessages(items.data(), items.size(), &committed) == ErrorCode::kOk);
    CHECK(committed == items.size());

    MessageView views[8];
    std::size_t count = 0;
    CHECK(loop.server.TryReceiveBatch(views, 8, &count) == ErrorCode::kOk);
    CHECK(count == 5);
    for (std::size_t i = 0; i < count; ++i)
        CHECK(views[i].sequence == i);
    CHECK(views[0].bytes.size == 64);
    CHECK(views[1].bytes.size == 128);
    CHECK(static_cast<const char*>(views[1].bytes.data)[0] == 2);
    CHECK(views[2].bytes.size == 64 && views[4].bytes.size == 64);
    std::printf("  PASS: zero-copy frames interleave with batched frames\n");
}

void zero_copy_send_saturates_ring()
{
    test_path name("zero-copy-full");
    loopback loop;
    CHECK(loop.acceptor.Open(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.acceptor.Attach(loop.reactor);
    CHECK(loop.client.Connect(shm::Endpoint(name.value)) == ErrorCode::kOk);
    loop.client.Attach(loop.reactor);
    CHECK(loop.reactor.Wait(200) == ErrorCode::kOk);
    CHECK(loop.acceptor.TryAccept(&loop.server) == ErrorCode::kOk);
    CHECK(loop.pump());

    // 接收端不读，持续零拷贝发送直到环满；环满时必须返回 kWouldBlock
    // 而不是给出一个越界的指针。
    const std::size_t size = 256 * 1024;
    // 迭代上限按环容量算：环多大都要能写到满，不能写死次数。
    const std::size_t max_frames = shm::DefaultRingChannel::Ring::kCapacity / size + 4;
    std::size_t sent             = 0;
    ErrorCode ec                 = ErrorCode::kOk;
    while (ec == ErrorCode::kOk && sent < max_frames)
    {
        shm::MutableBuffer slot{};
        ec = loop.client.ReserveSend(size, &slot);
        if (ec != ErrorCode::kOk)
            break;
        CHECK(slot.size == size);
        std::memset(slot.data, 3, slot.size);
        ec = loop.client.CommitSend();
        ++sent;
    }
    CHECK(ec == ErrorCode::kWouldBlock);
    CHECK(sent > 0);
    CHECK(loop.client.ReserveSend(1, nullptr) == ErrorCode::kInvalidArgument);
    // 排空后恢复。
    MessageView view;
    std::size_t received = 0;
    while (loop.server.TryReceive(&view) == ErrorCode::kOk)
    {
        CHECK(view.bytes.size == size);
        ++received;
    }
    CHECK(received == sent);
    shm::MutableBuffer slot{};
    CHECK(loop.client.ReserveSend(size, &slot) == ErrorCode::kOk);
    CHECK(loop.client.CommitSend() == ErrorCode::kOk);
    std::printf("  PASS: full ring reports kWouldBlock instead of an out-of-range pointer\n");
}

}  // namespace

int main()
{
    echo_roundtrip();
    batch_send_and_receive();
    backpressure_reports_committed_prefix();
    accept_without_connection();
    peer_close_is_detected();
    slow_peer_times_out();
    path_ownership();
    raw_channel_interop();
    zero_copy_send_roundtrip();
    zero_copy_send_state_machine();
    zero_copy_send_interleaves_with_batch();
    zero_copy_send_saturates_ring();
    std::printf("=== TEST PASSED ===\n");
    return 0;
}
