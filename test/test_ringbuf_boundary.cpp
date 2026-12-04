/**
 * @file test_ringbuf_boundary.cpp
 * @brief RingBuf 边界条件测试（工业级审查补充）
 *
 * 与 test_ringbuf_wrap.cpp（回绕正确性）互补，本文件专测边界与误用防护：
 *
 * 1. 满环：填满至 Capacity，写 1 字节被拒，两段式 Peek 读全部内容并校验
 * 2. 满环循环：填满 → 读一半 → 写一半（跨环尾补满）→ 读全部校验
 * 3. BatchWriter 长度边界：len == kMaxWriteSize 成功 / +1 拒绝 / 0 拒绝
 * 4. Reserve 边界：len == tail 精确贴合成功 / tail+1 拒绝 / 0 拒绝 /
 *    超大拒绝 / 满环拒绝；Reserve 直写内容校验
 * 5. 空操作边界：Peek 空环 -1、TryRead 空环 0、TryRead max_len=0、
 *    ReadExact len=0，均不消费数据
 * 6. BatchWriter 杂项：空 Flush、重复 Flush、空指针拒绝、移动语义
 * 7. 死亡测试：CommitRead 越界提交触发 assert（SIGABRT）
 * 8. 死亡测试：RewindTo 越过 PendingBytes 触发 assert（SIGABRT）
 * 9. 读路径空指针防护：TryRead/ReadExact/Peek 不得崩溃、不得消费
 * 10. moved-from BatchWriter 必须惰性：拒绝写入，且不破坏活 writer 数据
 * 11. CommitReserve 校验：未 Reserve 或长度不符时不得推进写位置
 * 12. 双线程 SPSC 压测：并发生产者/消费者，校验消息顺序与内容
 * 13. 镜像映射连续拷贝：所有关键 tail 值下跨尾写/读/Peek 内容一致
 * 14. 镜像满环：phys 非零填满 Capacity，Peek 单段跨两圈、读回内容一致
 * 15. 镜像 BatchWriter：Reserve 跨尾直写 + CommitReserve + Flush
 * 16. Contig API 边界：0/超长/空指针/空环拒绝
 * 17. reader_wait 状态机：默认恒通知 / Arm 后一次通知 / Arm 复查撤销
 * 18. reader_wait 丢唤醒压测：eventfd+poll 读方 vs 突发/停顿写方
 *
 * 无测试框架，abort() 失败，打印 "=== TEST PASSED ===" 成功。
 */

#include <shm_ipc/common.hpp>
#include <shm_ipc/ringbuf.hpp>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <poll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// 使用小容量环以低成本覆盖边界
constexpr std::size_t kSmallCap = 4096;
using SmallRing                 = shm::RingBuf<kSmallCap>;

int g_pass_count = 0;

#define CHECK(cond, ...)                                    \
    do                                                      \
    {                                                       \
        if (!(cond))                                        \
        {                                                   \
            std::fprintf(stderr, "FAIL: " __VA_ARGS__);     \
            std::fprintf(stderr, " (line %d)\n", __LINE__); \
            std::abort();                                   \
        }                                                   \
    } while (0)

/// 分配并初始化一块 shm
void* AllocShm()
{
    void* shm = std::aligned_alloc(64, SmallRing::kShmSize);
    CHECK(shm != nullptr, "aligned_alloc");
    SmallRing::Init(shm);
    return shm;
}

/// 构造可预测内容的缓冲区：buf[i] = (seed + i) & 0xFF
void FillPattern(char* buf, uint32_t len, uint8_t seed)
{
    for (uint32_t i = 0; i < len; ++i)
    {
        buf[i] = static_cast<char>((seed + i) & 0xFF);
    }
}

/// 校验缓冲区内容
void VerifyPattern(const char* buf, uint32_t len, uint8_t seed, const char* ctx)
{
    for (uint32_t i = 0; i < len; ++i)
    {
        if (static_cast<uint8_t>(buf[i]) != static_cast<uint8_t>((seed + i) & 0xFF))
        {
            std::fprintf(stderr, "FAIL [%s]: byte[%u]\n", ctx, i);
            std::abort();
        }
    }
}

/// 推进 ring 到指定物理偏移（写入 advance 字节再读走）
void AdvanceRing(void* shm, uint32_t advance)
{
    char tmp[512];
    std::memset(tmp, 0, sizeof(tmp));
    uint32_t remaining = advance;
    while (remaining > 0)
    {
        const uint32_t chunk = (remaining > 512) ? 512 : remaining;
        CHECK(SmallRing::TryWrite(shm, tmp, chunk) == 0, "AdvanceRing write");
        CHECK(SmallRing::ReadExact(shm, tmp, chunk) == 0, "AdvanceRing read");
        remaining -= chunk;
    }
}

// =========================================================================
// 测试 1：满环 —— 填满至 Capacity，拒绝溢出写，两段式 Peek 校验全部内容
// =========================================================================

void TestFullRing()
{
    std::printf("--- Test 1: full ring (used == Capacity) ---\n");

    void* shm = AllocShm();

    // 让 phys_r 非零，使满环 Peek 走两段路径（r = w = 100）
    AdvanceRing(shm, 100);

    // 填满：2000 + 2000 + 96 = 4096 = Capacity
    std::vector<char> w1(2000), w2(2000), w3(96);
    FillPattern(w1.data(), 2000, 0x01);
    FillPattern(w2.data(), 2000, 0x02);
    FillPattern(w3.data(), 96, 0x03);
    CHECK(SmallRing::TryWrite(shm, w1.data(), 2000) == 0, "write w1");
    CHECK(SmallRing::TryWrite(shm, w2.data(), 2000) == 0, "write w2");
    CHECK(SmallRing::TryWrite(shm, w3.data(), 96) == 0, "write w3");

    // 满环状态：FreeSpace == 0，Available == Capacity
    CHECK(SmallRing::FreeSpace(shm) == 0, "FreeSpace on full ring");
    CHECK(SmallRing::Available(shm) == kSmallCap, "Available on full ring");

    // 满环再写 1 字节必须被拒绝
    CHECK(SmallRing::TryWrite(shm, "x", 1) == -1, "write to full ring");

    // 满环 Peek：phys_r=100 → seg1=3996（尾部），seg2=100（头部）
    const void *seg1 = nullptr, *seg2 = nullptr;
    uint32_t seg1_len = 0, seg2_len = 0;
    CHECK(SmallRing::Peek(shm, &seg1, &seg1_len, &seg2, &seg2_len) == 0, "Peek full ring");
    CHECK(seg1_len == kSmallCap - 100, "seg1_len=%u", seg1_len);
    CHECK(seg2_len == 100, "seg2_len=%u", seg2_len);

    // 拼接期望流：w1 + w2 + w3
    std::vector<char> expected;
    expected.insert(expected.end(), w1.begin(), w1.end());
    expected.insert(expected.end(), w2.begin(), w2.end());
    expected.insert(expected.end(), w3.begin(), w3.end());
    CHECK(expected.size() == kSmallCap, "expected size");
    CHECK(std::memcmp(seg1, expected.data(), seg1_len) == 0, "seg1 content");
    CHECK(std::memcmp(seg2, expected.data() + seg1_len, seg2_len) == 0, "seg2 content");

    // 全部读走，环恢复为空
    SmallRing::CommitRead(shm, kSmallCap);
    CHECK(SmallRing::Available(shm) == 0, "empty after full drain");
    CHECK(SmallRing::FreeSpace(shm) == kSmallCap, "FreeSpace after drain");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: full ring write reject + two-segment peek verified\n");
}

// =========================================================================
// 测试 2：满环循环 —— 填满 → 读一半 → 写一半（跨环尾）→ 读全部校验
// =========================================================================

void TestFullRingCycle()
{
    std::printf("--- Test 2: full ring cycle (fill/drain/refill) ---\n");

    void* shm = AllocShm();
    AdvanceRing(shm, 700);  // 非零物理偏移起步

    std::vector<char> wa(2048), wb(2048), wc(1500);
    FillPattern(wa.data(), 2048, 0xA1);
    FillPattern(wb.data(), 2048, 0xB1);
    FillPattern(wc.data(), 1500, 0xC1);

    // 填满
    CHECK(SmallRing::TryWrite(shm, wa.data(), 2048) == 0, "write A");
    CHECK(SmallRing::TryWrite(shm, wb.data(), 2048) == 0, "write B");
    CHECK(SmallRing::FreeSpace(shm) == 0, "full");

    // 读走 1500（A 的前 1500 字节）
    std::vector<char> rbuf(4096);
    CHECK(SmallRing::TryRead(shm, rbuf.data(), 1500) == 1500, "drain 1500");
    CHECK(std::memcmp(rbuf.data(), wa.data(), 1500) == 0, "drained content");

    // 补回 1500（写入跨环尾），再次填满
    CHECK(SmallRing::TryWrite(shm, wc.data(), 1500) == 0, "refill C");
    CHECK(SmallRing::FreeSpace(shm) == 0, "full again");

    // 读全部 4096：A[1500..2048) + B[0..2048) + C[0..1500)
    CHECK(SmallRing::TryRead(shm, rbuf.data(), 4096) == 4096, "drain all");
    CHECK(std::memcmp(rbuf.data(), wa.data() + 1500, 548) == 0, "A tail");
    CHECK(std::memcmp(rbuf.data() + 548, wb.data(), 2048) == 0, "B body");
    CHECK(std::memcmp(rbuf.data() + 548 + 2048, wc.data(), 1500) == 0, "C body");
    CHECK(SmallRing::Available(shm) == 0, "empty at end");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: fill/drain/refill cycle keeps content intact\n");
}

// =========================================================================
// 测试 3：BatchWriter 长度边界
// =========================================================================

void TestBatchWriterLenBounds()
{
    std::printf("--- Test 3: BatchWriter length bounds ---\n");

    void* shm = AllocShm();
    std::vector<char> buf(SmallRing::kMaxWriteSize + 1, 'B');

    {
        SmallRing::BatchWriter batch(shm);

        // len == 0 拒绝
        CHECK(batch.TryWrite(buf.data(), 0) == -1, "len=0");
        // len == kMaxWriteSize + 1 拒绝
        CHECK(batch.TryWrite(buf.data(), SmallRing::kMaxWriteSize + 1) == -1, "len=max+1");
        // data == nullptr 拒绝
        CHECK(batch.TryWrite(nullptr, 10) == -1, "null data");
        CHECK(batch.Count() == 0 && batch.PendingBytes() == 0, "rejected writes must not count");

        // len == kMaxWriteSize 恰好成功
        CHECK(batch.TryWrite(buf.data(), SmallRing::kMaxWriteSize) == 0, "len=max");
        // 再写一个 kMaxWriteSize：恰好填满
        CHECK(batch.TryWrite(buf.data(), SmallRing::kMaxWriteSize) == 0, "len=max second (fills ring)");
        CHECK(batch.FreeBytes() == 0, "full after 2 x max");
        // 满环再写 1 字节拒绝
        CHECK(batch.TryWrite(buf.data(), 1) == -1, "full ring write");
        CHECK(batch.Flush() == 2, "flush count");
    }

    CHECK(SmallRing::Available(shm) == kSmallCap, "full ring published");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: len bounds 0 / max / max+1 / full-ring\n");
}

// =========================================================================
// 测试 4：Reserve 边界
// =========================================================================

void TestReserveBoundaries()
{
    std::printf("--- Test 4: Reserve boundaries ---\n");

    void* shm               = AllocShm();
    constexpr uint32_t kMax = SmallRing::kMaxWriteSize;  // 2048

    // phys=0：基本拒绝项 + 正常 Reserve/CommitReserve 直写校验
    {
        SmallRing::BatchWriter b(shm);
        CHECK(b.Reserve(0) == nullptr, "Reserve(0)");
        CHECK(b.Reserve(kMax + 1) == nullptr, "Reserve(max+1)");

        char* p = b.Reserve(kMax);
        CHECK(p != nullptr, "Reserve(max)");
        FillPattern(p, kMax, 0x55);  // 直写环内
        b.CommitReserve(kMax);
        CHECK(b.Flush() == 1, "flush");
    }
    {
        std::vector<char> rbuf(kMax);
        CHECK(SmallRing::ReadExact(shm, rbuf.data(), kMax) == 0, "read back");
        VerifyPattern(rbuf.data(), kMax, 0x55, "Reserve direct write");
    }
    // 当前 w = r = 2048，phys = 2048

    // 推进到 tail=100（phys=3996）：advance = 3996-2048 = 1948
    AdvanceRing(shm, 1948);
    {
        SmallRing::BatchWriter b(shm);
        // len == tail：精确贴合，允许（不跨环尾）
        char* p = b.Reserve(100);
        CHECK(p != nullptr, "Reserve(tail) exact fit");
        FillPattern(p, 100, 0x66);
        b.CommitReserve(100);
        // 现在 phys=0：继续 Reserve 50
        p = b.Reserve(50);
        CHECK(p != nullptr, "Reserve(50) at phys=0");
        FillPattern(p, 50, 0x77);
        b.CommitReserve(50);
        CHECK(b.Flush() == 2, "flush 2");
    }
    {
        std::vector<char> rbuf(150);
        CHECK(SmallRing::ReadExact(shm, rbuf.data(), 150) == 0, "read wrapped reserves");
        VerifyPattern(rbuf.data(), 100, 0x66, "reserve seg1");
        VerifyPattern(rbuf.data() + 100, 50, 0x77, "reserve seg2");
    }
    // 当前 w = r = 4146，phys = 50

    // 推进到 tail=50（phys=4046）：advance = 4046-50 = 3996
    AdvanceRing(shm, 3996);
    {
        SmallRing::BatchWriter b(shm);
        CHECK(b.Reserve(51) == nullptr, "Reserve(tail+1) must wrap-reject");
        CHECK(b.Reserve(50) != nullptr, "Reserve(tail) exact fit allowed");
        // 不 CommitReserve，析构 Flush 不应发布任何字节
    }

    // 满环时 Reserve 拒绝；Cancel 后环无变化
    {
        SmallRing::BatchWriter b(shm);
        std::vector<char> fill(kMax, 'F');
        CHECK(b.TryWrite(fill.data(), kMax) == 0, "fill 1");
        CHECK(b.TryWrite(fill.data(), kMax) == 0, "fill 2");
        CHECK(b.Reserve(1) == nullptr, "Reserve on full ring");
        b.Cancel();  // 丢弃全部未发布写入
    }
    CHECK(SmallRing::Available(shm) == 0, "Cancel leaves ring untouched");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: Reserve exact-fit / wrap / oversize / full-ring\n");
}

// =========================================================================
// 测试 5：空操作边界 —— 均不得消费数据
// =========================================================================

void TestEmptyOps()
{
    std::printf("--- Test 5: empty/zero-length ops ---\n");

    void* shm = AllocShm();
    char buf[128];

    // 空环
    const void *seg1 = nullptr, *seg2 = nullptr;
    uint32_t seg1_len = 0, seg2_len = 0;
    CHECK(SmallRing::Peek(shm, &seg1, &seg1_len, &seg2, &seg2_len) == -1, "Peek empty ring");
    CHECK(SmallRing::TryRead(shm, buf, sizeof(buf)) == 0, "TryRead empty");
    CHECK(SmallRing::ReadExact(shm, buf, 10) == -1, "ReadExact empty");

    // 写入 50 字节
    FillPattern(buf, 50, 0x99);
    CHECK(SmallRing::TryWrite(shm, buf, 50) == 0, "write 50");

    // max_len=0：返回 0 且不消费
    CHECK(SmallRing::TryRead(shm, buf, 0) == 0, "TryRead max_len=0");
    CHECK(SmallRing::Available(shm) == 50, "max_len=0 must not consume");

    // ReadExact len=0：成功且不消费
    CHECK(SmallRing::ReadExact(shm, buf, 0) == 0, "ReadExact len=0");
    CHECK(SmallRing::Available(shm) == 50, "len=0 must not consume");

    // CommitRead(0)：不推进
    SmallRing::CommitRead(shm, 0);
    CHECK(SmallRing::Available(shm) == 50, "CommitRead(0) must not consume");

    // 数据仍完整可读
    char out[50];
    CHECK(SmallRing::ReadExact(shm, out, 50) == 0, "read after zero ops");
    VerifyPattern(out, 50, 0x99, "zero ops preserve data");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: zero-length ops never consume\n");
}

// =========================================================================
// 测试 6：BatchWriter 杂项 —— 空 Flush、重复 Flush、空指针、移动语义
// =========================================================================

void TestBatchWriterMisc()
{
    std::printf("--- Test 6: BatchWriter misc ---\n");

    void* shm = AllocShm();

    {
        SmallRing::BatchWriter b(shm);
        // 空 Flush：返回 0 且不发布
        CHECK(b.Flush() == 0, "empty flush");
        CHECK(b.Flush() == 0, "double empty flush");

        // 全部拒绝项不计数
        CHECK(b.TryWrite(nullptr, 10) == -1, "null data");
        CHECK(b.TryWrite("x", 0) == -1, "len=0");
        CHECK(b.Flush() == 0, "flush after rejects");

        // 移动语义：移动后 Flush 生效，moved-from 安全
        CHECK(b.TryWrite("abc", 3) == 0, "write abc");
        SmallRing::BatchWriter b2(std::move(b));
        CHECK(b2.Flush() == 1, "moved flush publishes");
        CHECK(b.Flush() == 0, "moved-from flush is no-op");
    }  // 两个析构均安全

    CHECK(SmallRing::Available(shm) == 3, "moved batch published 3 bytes");
    char out[3];
    CHECK(SmallRing::ReadExact(shm, out, 3) == 0, "read moved batch data");
    CHECK(std::memcmp(out, "abc", 3) == 0, "moved batch content");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: empty flush / move semantics / moved-from safety\n");
}

// =========================================================================
// 死亡测试的子进程在触发断言前关闭 core dump：断言本身是预期结果，
// 不需要在工作目录留下 core 文件。
void DisableCoreDump()
{
    rlimit limit{};
    limit.rlim_cur = 0;
    limit.rlim_max = 0;
    (void)::setrlimit(RLIMIT_CORE, &limit);
}

// 测试 7（死亡测试）：CommitRead 越界提交必须触发 assert
// =========================================================================

void TestCommitReadOverrunAssert()
{
    std::printf("--- Test 7: CommitRead overrun assert (death test) ---\n");

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        std::perror("fork");
        std::abort();
    }
    if (pid == 0)
    {
        DisableCoreDump();
        void* shm    = AllocShm();
        char buf[10] = {};
        (void)SmallRing::TryWrite(shm, buf, 10);
        SmallRing::CommitRead(shm, 11);  // 越界提交 → assert → SIGABRT
        std::_Exit(0);                   // 不应到达
    }

    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "expected SIGABRT from overrun CommitRead, status=0x%x",
          status);

    ++g_pass_count;
    std::printf("  PASS: overrun CommitRead aborts in debug build\n");
}

// =========================================================================
// 测试 8（死亡测试）：RewindTo 越过 PendingBytes 必须触发 assert
// =========================================================================

void TestRewindOverrunAssert()
{
    std::printf("--- Test 8: RewindTo overrun assert (death test) ---\n");

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        std::perror("fork");
        std::abort();
    }
    if (pid == 0)
    {
        DisableCoreDump();
        void* shm = AllocShm();
        SmallRing::BatchWriter b(shm);
        char buf[10] = {};
        (void)b.TryWrite(buf, 10);
        // pending 最多为 10，回滚到 11 是调用方错误 → assert → SIGABRT
        b.RewindTo(11, 1);
        std::_Exit(0);  // 不应到达
    }

    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "expected SIGABRT from overrun RewindTo, status=0x%x",
          status);

    ++g_pass_count;
    std::printf("  PASS: overrun RewindTo aborts in debug build\n");
}

// =========================================================================
// 测试 9：读路径空指针防护 —— 不得崩溃、不得消费数据
// =========================================================================

void TestNullReadBuffer()
{
    std::printf("--- Test 9: null read buffer guards ---\n");

    void* shm = AllocShm();
    char buf[50];
    FillPattern(buf, 50, 0x42);
    CHECK(SmallRing::TryWrite(shm, buf, 50) == 0, "write 50");

    // 有数据时传入空指针：TryRead 返回 0 且不消费
    CHECK(SmallRing::TryRead(shm, nullptr, 50) == 0, "TryRead null");
    CHECK(SmallRing::Available(shm) == 50, "TryRead null must not consume");

    // ReadExact 非零长度 + 空指针：返回 -1 且不消费
    CHECK(SmallRing::ReadExact(shm, nullptr, 50) == -1, "ReadExact null");
    CHECK(SmallRing::Available(shm) == 50, "ReadExact null must not consume");

    // Peek 输出参数为空：拒绝而不是解引用
    const void* seg1 = nullptr;
    const void* seg2 = nullptr;
    uint32_t l1 = 0, l2 = 0;
    CHECK(SmallRing::Peek(shm, nullptr, &l1, &seg2, &l2) == -1, "Peek null seg1 out");
    CHECK(SmallRing::Peek(shm, &seg1, &l1, &seg2, nullptr) == -1, "Peek null seg2_len out");
    CHECK(SmallRing::Available(shm) == 50, "Peek null out must not consume");

    // 数据仍完整可读
    char out[50];
    CHECK(SmallRing::ReadExact(shm, out, 50) == 0, "read back");
    VerifyPattern(out, 50, 0x42, "null guards preserve data");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: null buffers rejected without crash/consume\n");
}

// =========================================================================
// 测试 10：moved-from BatchWriter 必须惰性，不得覆写活 writer 数据
// =========================================================================

void TestMovedFromWriterInert()
{
    std::printf("--- Test 10: moved-from BatchWriter is inert ---\n");

    void* shm = AllocShm();
    {
        SmallRing::BatchWriter live(shm);
        CHECK(live.TryWrite("12345", 5) == 0, "live write");

        SmallRing::BatchWriter moved(std::move(live));

        // 旧实现：stale writer 仍会写入同一物理位置并返回成功，
        // 随后活 writer Flush 会发布被覆盖后的错误内容
        CHECK(live.TryWrite("XXXXX", 5) == -1, "moved-from TryWrite rejected");
        CHECK(live.Reserve(4) == nullptr, "moved-from Reserve rejected");
        CHECK(live.Flush() == 0, "moved-from Flush no-op");
        CHECK(live.PendingBytes() == 0, "moved-from pending is 0");

        CHECK(moved.Flush() == 1, "live writer flush");
    }

    char out[5];
    CHECK(SmallRing::ReadExact(shm, out, 5) == 0, "read back");
    CHECK(std::memcmp(out, "12345", 5) == 0, "stale writer did not corrupt");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: moved-from writer cannot write\n");
}

// =========================================================================
// 测试 11：CommitReserve 校验 —— 非法提交不得推进写位置
// =========================================================================

void TestCommitReserveValidation()
{
    std::printf("--- Test 11: CommitReserve validation ---\n");

    void* shm = AllocShm();
    {
        SmallRing::BatchWriter b(shm);

        // 未 Reserve 直接提交：必须被忽略
        b.CommitReserve(10);
        CHECK(b.PendingBytes() == 0, "commit without reserve must not publish");
        CHECK(b.Count() == 0, "commit without reserve must not count");

        // Reserve 后提交长度不符：必须被忽略
        char* p = b.Reserve(20);
        CHECK(p != nullptr, "Reserve(20)");
        b.CommitReserve(19);
        CHECK(b.PendingBytes() == 0, "mismatched len must not publish");
        CHECK(b.Count() == 0, "mismatched len must not count");

        // 正确提交
        b.CommitReserve(20);
        CHECK(b.PendingBytes() == 20, "valid commit publishes");
        CHECK(b.Count() == 1, "valid commit counts");
        CHECK(b.Flush() == 1, "flush");
    }

    CHECK(SmallRing::Available(shm) == 20, "only valid commit visible");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: illegal commits rejected in all build modes\n");
}

// =========================================================================
// 测试 12：双线程 SPSC 压测 —— 生产者/消费者并发，校验顺序与内容
// =========================================================================

void TestSpscStress()
{
    std::printf("--- Test 12: two-thread SPSC stress ---\n");

    void* shm           = AllocShm();
    constexpr int kMsgs = 20000;

    std::atomic<bool> producer_done{false};
    std::atomic<bool> failed{false};

    std::thread producer([&] {
        uint32_t seed = 1;
        for (int i = 0; i < kMsgs && !failed.load(); ++i)
        {
            // 每帧一条完整消息：[len u32][payload]，单次 TryWrite 写入
            uint32_t len = 1 + (seed % 1000);
            std::vector<char> msg(4 + len);
            std::memcpy(msg.data(), &len, 4);
            FillPattern(msg.data() + 4, len, static_cast<uint8_t>(seed));

            while (SmallRing::TryWrite(shm, msg.data(), 4 + len) != 0)
            {
                if (failed.load())
                {
                    return;
                }
                std::this_thread::yield();
            }
            seed = seed * 1103515245u + 12345u;
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        uint32_t seed = 1;
        for (int i = 0; i < kMsgs; ++i)
        {
            uint32_t len = 0;
            while (SmallRing::ReadExact(shm, &len, 4) != 0)
            {
                if (producer_done.load(std::memory_order_acquire) && SmallRing::Available(shm) == 0)
                {
                    failed.store(true, std::memory_order_release);
                    return;
                }
                std::this_thread::yield();
            }
            if (len == 0 || len > 1500)
            {
                failed.store(true, std::memory_order_release);
                return;
            }

            std::vector<char> got(len);
            while (SmallRing::ReadExact(shm, got.data(), len) != 0)
            {
                std::this_thread::yield();
            }

            std::vector<char> expected(len);
            FillPattern(expected.data(), len, static_cast<uint8_t>(seed));
            if (std::memcmp(got.data(), expected.data(), len) != 0)
            {
                failed.store(true, std::memory_order_release);
                return;
            }
            seed = seed * 1103515245u + 12345u;
        }
    });

    producer.join();
    consumer.join();

    CHECK(!failed.load(), "SPSC content/order mismatch");
    CHECK(producer_done.load(), "producer did not finish");
    CHECK(SmallRing::Available(shm) == 0, "ring not empty after drain");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: %d messages across concurrent producer/consumer\n", kMsgs);
}

// =========================================================================
// 镜像映射测试辅助（RingChannel 实际使用的数据区布局）
// =========================================================================

struct MirroredRing
{
    shm::UniqueFd fd;
    shm::MmapRegion region;

    bool Init()
    {
        if (shm::CreateMemfd("ring-mirror-test", SmallRing::kShmSize, &fd) != shm::ErrorCode::kOk)
        {
            return false;
        }
        return region.MapMirrored(fd.Get(), SmallRing::kShmSize, shm::kRingDataOffset, SmallRing::kCapacity,
                                  PROT_READ | PROT_WRITE, MAP_SHARED) == shm::ErrorCode::kOk;
    }
    void* Get() { return region.Get(); }
};

void AdvanceMirrored(void* shm, uint32_t advance)
{
    char tmp[512]      = {};
    uint32_t remaining = advance;
    while (remaining > 0)
    {
        const uint32_t chunk = (remaining > sizeof(tmp)) ? static_cast<uint32_t>(sizeof(tmp)) : remaining;
        CHECK(SmallRing::TryWriteContig(shm, tmp, chunk) == 0, "AdvanceMirrored write");
        CHECK(SmallRing::ReadExactContig(shm, tmp, chunk) == 0, "AdvanceMirrored read");
        remaining -= chunk;
    }
}

// =========================================================================
// 测试 13：镜像映射连续拷贝跨环尾
// =========================================================================

void TestContigWrap()
{
    std::printf("--- Test 13: mirrored contig wrap ---\n");

    const uint32_t tails[] = {1, 2, 3, 7, 8, 15, 16, 100, 1024, 2047, 2048};
    for (const uint32_t tail : tails)
    {
        MirroredRing ring;
        CHECK(ring.Init(), "mirror map");
        void* shm = ring.Get();
        AdvanceMirrored(shm, static_cast<uint32_t>(SmallRing::kCapacity - tail));

        const uint32_t len = SmallRing::kMaxWriteSize;  // 2048
        std::vector<char> wbuf(len);
        FillPattern(wbuf.data(), len, static_cast<uint8_t>(tail & 0xFF));
        CHECK(SmallRing::TryWriteContig(shm, wbuf.data(), len) == 0, "contig write tail=%u", tail);

        const void* seg  = nullptr;
        uint32_t seg_len = 0;
        CHECK(SmallRing::PeekContig(shm, &seg, &seg_len) == 0, "peek contig");
        CHECK(seg_len == len, "peek len tail=%u got %u", tail, seg_len);
        VerifyPattern(static_cast<const char*>(seg), len, static_cast<uint8_t>(tail & 0xFF), "peek contig");

        std::vector<char> rbuf(len);
        CHECK(SmallRing::ReadExactContig(shm, rbuf.data(), len) == 0, "read contig tail=%u", tail);
        VerifyPattern(rbuf.data(), len, static_cast<uint8_t>(tail & 0xFF), "read contig");
        CHECK(SmallRing::Available(shm) == 0, "empty after contig read");

        const void* d = nullptr;
        uint32_t l    = 0;
        CHECK(SmallRing::PeekContig(shm, &d, &l) == -1, "peek empty contig");
    }

    ++g_pass_count;
    std::printf("  PASS: %zu tail offsets\n", sizeof(tails) / sizeof(tails[0]));
}

// =========================================================================
// 测试 14：镜像满环（phys 非零，Peek 单段跨两圈）
// =========================================================================

void TestContigFullRing()
{
    std::printf("--- Test 14: mirrored full ring across wrap ---\n");

    MirroredRing ring;
    CHECK(ring.Init(), "mirror map");
    void* shm = ring.Get();
    AdvanceMirrored(shm, 100);  // 非零物理起点，满环必然跨镜像边界

    const uint32_t half = SmallRing::kMaxWriteSize;  // 2048
    std::vector<char> a(half), b(half);
    FillPattern(a.data(), half, 0x31);
    FillPattern(b.data(), half, 0x32);

    CHECK(SmallRing::TryWriteContig(shm, a.data(), half) == 0, "write a");
    CHECK(SmallRing::TryWriteContig(shm, b.data(), half) == 0, "write b");
    CHECK(SmallRing::Available(shm) == SmallRing::kCapacity, "full");
    CHECK(SmallRing::TryWriteContig(shm, "x", 1) == -1, "full reject");

    const void* seg  = nullptr;
    uint32_t seg_len = 0;
    CHECK(SmallRing::PeekContig(shm, &seg, &seg_len) == 0, "peek full");
    CHECK(seg_len == SmallRing::kCapacity, "peek full len=%u", seg_len);
    VerifyPattern(static_cast<const char*>(seg), half, 0x31, "full a");
    VerifyPattern(static_cast<const char*>(seg) + half, half, 0x32, "full b");

    std::vector<char> out(SmallRing::kCapacity);
    CHECK(SmallRing::TryReadContig(shm, out.data(), SmallRing::kCapacity) == SmallRing::kCapacity, "read full");
    VerifyPattern(out.data(), half, 0x31, "read full a");
    VerifyPattern(out.data() + half, half, 0x32, "read full b");
    CHECK(SmallRing::Available(shm) == 0, "empty after full read");

    ++g_pass_count;
    std::printf("  PASS: full ring across mirror, single-segment peek\n");
}

// =========================================================================
// 测试 15：镜像 BatchWriter 跨尾 Reserve
// =========================================================================

void TestMirroredBatchWriter()
{
    std::printf("--- Test 15: mirrored BatchWriter cross-tail Reserve ---\n");

    MirroredRing ring;
    CHECK(ring.Init(), "mirror map");
    void* shm = ring.Get();
    AdvanceMirrored(shm, static_cast<uint32_t>(SmallRing::kCapacity - 100));

    {
        SmallRing::BatchWriter b(shm, true);
        char* p = b.Reserve(SmallRing::kMaxWriteSize);  // tail=100，跨尾
        CHECK(p != nullptr, "mirrored Reserve cross tail");
        FillPattern(p, SmallRing::kMaxWriteSize, 0x41);
        b.CommitReserve(SmallRing::kMaxWriteSize);

        char tailbuf[300];
        FillPattern(tailbuf, sizeof(tailbuf), 0x42);
        CHECK(b.TryWrite(tailbuf, sizeof(tailbuf)) == 0, "batch after reserve");
        CHECK(b.Flush() == 2, "flush count");
    }

    const uint32_t total = SmallRing::kMaxWriteSize + 300;
    std::vector<char> out(total);
    CHECK(SmallRing::ReadExactContig(shm, out.data(), total) == 0, "read reserve+write");
    VerifyPattern(out.data(), SmallRing::kMaxWriteSize, 0x41, "reserve part");
    VerifyPattern(out.data() + SmallRing::kMaxWriteSize, 300, 0x42, "tail part");
    CHECK(SmallRing::Available(shm) == 0, "empty after batch");

    ++g_pass_count;
    std::printf("  PASS: mirrored Reserve/CommitReserve across tail\n");
}

// =========================================================================
// 测试 16：Contig API 边界与空指针防护
// =========================================================================

void TestContigGuards()
{
    std::printf("--- Test 16: contig API guards ---\n");

    MirroredRing ring;
    CHECK(ring.Init(), "mirror map");
    void* shm = ring.Get();

    char x = 'x';
    CHECK(SmallRing::TryWriteContig(shm, nullptr, 10) == -1, "null src");
    CHECK(SmallRing::TryWriteContig(shm, &x, 0) == -1, "len 0");
    CHECK(SmallRing::TryWriteContig(shm, &x, SmallRing::kMaxWriteSize + 1) == -1, "oversize");
    CHECK(SmallRing::TryReadContig(shm, nullptr, 10) == 0, "read null");
    CHECK(SmallRing::ReadExactContig(shm, nullptr, 10) == -1, "read exact null");
    CHECK(SmallRing::ReadExactContig(shm, nullptr, 0) == 0, "read exact 0");

    const void* d = nullptr;
    uint32_t l    = 0;
    CHECK(SmallRing::PeekContig(shm, nullptr, &l) == -1, "peek null data");
    CHECK(SmallRing::PeekContig(shm, &d, nullptr) == -1, "peek null len");
    CHECK(SmallRing::PeekContig(shm, &d, &l) == -1, "peek empty");

    ++g_pass_count;
    std::printf("  PASS: contig zero/oversize/null/empty rejected\n");
}

// =========================================================================
// 测试 17：reader_wait 状态机
// =========================================================================

void TestReaderWaitStateMachine()
{
    std::printf("--- Test 17: reader_wait state machine ---\n");

    void* shm = AllocShm();

    // 读方未启用按需通知：写方每次都通知（兼容裸读方）
    CHECK(SmallRing::ShouldNotify(shm), "default notifies (1)");
    CHECK(SmallRing::ShouldNotify(shm), "default notifies (2)");

    SmallRing::SetReaderPolling(shm);
    CHECK(!SmallRing::ShouldNotify(shm), "polling reader needs no notification");
    CHECK(!SmallRing::ShouldNotify(shm), "polling remains awake");

    // 读空后武装：可睡眠；写方只通知一次
    CHECK(SmallRing::ArmReaderWait(shm, SmallRing::WritePos(shm)), "arm on empty ring -> may sleep");
    CHECK(SmallRing::ShouldNotify(shm), "waiting reader gets a notify");
    CHECK(!SmallRing::ShouldNotify(shm), "notify is one-shot per sleep");
    CHECK(!SmallRing::ShouldNotify(shm), "awake reader not notified");

    // 武装时基线已过期（write_pos 已推进）：拒绝睡眠且撤销标志
    const uint64_t stale = SmallRing::WritePos(shm);
    char b[8]            = {};
    CHECK(SmallRing::TryWrite(shm, b, sizeof(b)) == 0, "write");
    CHECK(!SmallRing::ArmReaderWait(shm, stale), "stale baseline -> no sleep");
    CHECK(!SmallRing::ShouldNotify(shm), "disarmed after failed arm");

    // 再次武装（基线最新）仍可睡眠
    CHECK(SmallRing::ReadExact(shm, b, sizeof(b)) == 0, "read");
    CHECK(SmallRing::ArmReaderWait(shm, SmallRing::WritePos(shm)), "re-arm");
    CHECK(SmallRing::ShouldNotify(shm), "notify after re-arm");

    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: always / one-shot / stale-baseline transitions\n");
}

// =========================================================================
// 测试 18：reader_wait 丢唤醒压测
//   读方模拟事件循环：读空 → Arm → poll(eventfd)；写方突发 + 随机停顿，
//   仅在 ShouldNotify 为真时写 eventfd。poll 超时但环里有数据 = 丢唤醒。
// =========================================================================

void TestReaderWaitNoLostWakeup()
{
    std::printf("--- Test 18: reader_wait lost-wakeup stress ---\n");

    constexpr uint64_t kMsgs = 400000;
    void* shm                = AllocShm();

    shm::UniqueFd efd;
    CHECK(shm::CreateEventfd(&efd) == shm::ErrorCode::kOk, "eventfd");

    std::atomic<bool> writer_done{false};
    std::atomic<uint64_t> notifies{0};

    std::thread writer([&] {
        uint64_t rng = 88172645463325252ULL;
        for (uint64_t i = 0; i < kMsgs; ++i)
        {
            while (SmallRing::TryWrite(shm, &i, sizeof(i)) != 0)
            {
                std::this_thread::yield();  // 环满：等读方消费
            }
            if (SmallRing::ShouldNotify(shm))
            {
                uint64_t one = 1;
                CHECK(::write(efd.Get(), &one, sizeof(one)) == sizeof(one), "eventfd write");
                notifies.fetch_add(1, std::memory_order_relaxed);
            }
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            // 约 1/512 的概率停顿，让读方真正进入睡眠
            if ((rng & 511) == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(20 + (rng >> 20) % 200));
            }
        }
        writer_done.store(true, std::memory_order_release);
    });

    uint64_t expect = 0, polls = 0;
    while (expect < kMsgs)
    {
        const uint64_t seen = SmallRing::WritePos(shm);
        uint64_t v;
        while (SmallRing::ReadExact(shm, &v, sizeof(v)) == 0)
        {
            CHECK(v == expect, "order: got %lu want %lu", (unsigned long)v, (unsigned long)expect);
            ++expect;
        }
        if (expect == kMsgs)
        {
            break;
        }
        if (!SmallRing::ArmReaderWait(shm, seen))
        {
            continue;  // 武装期间有新数据到达，不睡眠
        }

        pollfd pfd{efd.Get(), POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 3000);
        ++polls;
        if (pr == 0)
        {
            // 超时：环里有数据，或写方已全部写完但读方没被唤醒 = 丢唤醒
            CHECK(SmallRing::Available(shm) == 0 && !writer_done.load(std::memory_order_acquire),
                  "lost wakeup: poll timeout with data pending (expect=%lu)", (unsigned long)expect);
            continue;
        }
        uint64_t drained;
        (void)::read(efd.Get(), &drained, sizeof(drained));
    }

    writer.join();
    CHECK(notifies.load() > 0, "notifier never ran");
    CHECK(notifies.load() < kMsgs, "no notification suppression observed");
    std::free(shm);
    ++g_pass_count;
    std::printf("  PASS: %lu msgs, %lu notifies (%.2f%%), %lu sleeps\n", (unsigned long)kMsgs,
                (unsigned long)notifies.load(), 100.0 * notifies.load() / kMsgs, (unsigned long)polls);
}

}  // anonymous namespace

int main()
{
    std::printf("=== RingBuf boundary test suite (Capacity=%zu) ===\n\n", kSmallCap);

    TestFullRing();
    TestFullRingCycle();
    TestBatchWriterLenBounds();
    TestReserveBoundaries();
    TestEmptyOps();
    TestBatchWriterMisc();
    TestCommitReadOverrunAssert();
    TestRewindOverrunAssert();
    TestNullReadBuffer();
    TestMovedFromWriterInert();
    TestCommitReserveValidation();
    TestSpscStress();
    TestContigWrap();
    TestContigFullRing();
    TestMirroredBatchWriter();
    TestContigGuards();
    TestReaderWaitStateMachine();
    TestReaderWaitNoLostWakeup();

    std::printf("\n=== TEST PASSED === (%d sub-tests)\n", g_pass_count);
    return 0;
}
