#ifndef SHM_IPC_DETAIL_NON_COPYABLE_HPP_
#define SHM_IPC_DETAIL_NON_COPYABLE_HPP_

namespace shm::detail {
/// @brief 禁止拷贝的混入基类，同 muduo::noncopyable。
///
/// 派生类仍可显式声明移动构造与移动赋值；I/O 对象、执行器与 Reactor
/// 都不允许拷贝。无依赖的叶子头，供 Channel 等底层类直接包含。
class NonCopyable
{
 public:
    NonCopyable(const NonCopyable&)            = delete;
    NonCopyable& operator=(const NonCopyable&) = delete;

 protected:
    NonCopyable() noexcept = default;
    ~NonCopyable()         = default;
};
}  // namespace shm::detail
#endif
