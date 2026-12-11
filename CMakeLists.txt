cmake_minimum_required(VERSION 3.14)
project(shm_ipc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra -pedantic)

# GCC/Clang 的 generic 调优会把 1 KiB 级常量尺寸 memcpy 展开成 rep movsq，写环时目标行
# 逐个 RFO，实测 batch 吞吐低约 20%；按构建机器调优后改走向量化/glibc 路径。库的使用者
# 应在自己的编译单元上为部署目标指定同样的 -mtune。设为空串可关闭，也可填具体架构。
set(SHM_IPC_TUNE "native" CACHE STRING "-mtune value for x86-64 builds (empty string disables)")
if(SHM_IPC_TUNE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_compile_options(-mtune=${SHM_IPC_TUNE})
endif()

# 可选 sanitizer 构建：-DSHM_IPC_SANITIZE=address,undefined 或 thread
set(SHM_IPC_SANITIZE "" CACHE STRING
    "Enable sanitizers (e.g. address,undefined or thread)")
if(SHM_IPC_SANITIZE)
    add_compile_options(-fsanitize=${SHM_IPC_SANITIZE} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${SHM_IPC_SANITIZE})
endif()

# 环容量缺省值（KiB，必须为 2 的幂）。两端必须用同一个值构建：握手会校验对端
# memfd 尺寸，不一致直接 kSizeMismatch。默认 4 MiB。环容量同时是"生产者最多能领先
# 消费者多少"的上限：调大能吸收更多突发，但工作集随之变大、缓存局部性变差（实测
# 8 MiB → 64 MiB 单向吞吐掉约一半）；调小则工作集更容易常驻缓存。
set(SHM_IPC_RING_CAPACITY_KB "4096" CACHE STRING "Default ring buffer capacity in KiB (power of two)")
math(EXPR SHM_IPC_RING_CAPACITY_BYTES "${SHM_IPC_RING_CAPACITY_KB} * 1024")
add_compile_definitions(SHM_IPC_RING_CAPACITY=${SHM_IPC_RING_CAPACITY_BYTES}ULL)

add_library(shm_ipc STATIC
    include/shm_ipc/common.cc
    include/shm_ipc/error.cc
    include/shm_ipc/channel.cc
    include/shm_ipc/reactor.cc
    include/shm_ipc/acceptor.cc
    include/shm_ipc/connection.cc
    include/shm_ipc/detail/fd_exchange.cc)
target_include_directories(shm_ipc PUBLIC include/)
# 库本身不使用异常；各使用方按需自行设置
target_compile_options(shm_ipc PRIVATE -fno-exceptions)
# 接口层只用系统头，保持无外部依赖
find_package(Threads REQUIRED)
target_link_libraries(shm_ipc INTERFACE Threads::Threads)

# --- 传输层基准（RingChannel / 帧层直接读写） ---
add_executable(bench_socket bench/bench_socket.cpp)
target_link_libraries(bench_socket PRIVATE shm_ipc)

add_executable(bench_shm bench/bench_shm.cpp)
target_link_libraries(bench_shm PRIVATE shm_ipc)

add_executable(bench_batch bench/bench_batch.cpp)
target_link_libraries(bench_batch PRIVATE shm_ipc)

add_executable(bench_oneway bench/bench_oneway.cpp)
target_link_libraries(bench_oneway PRIVATE shm_ipc)

add_executable(bench_shard bench/bench_shard.cpp)
target_link_libraries(bench_shard PRIVATE shm_ipc)

# IO 线程 → 队列 → 业务线程 的端到端对比；队列用 3rd/concurrentqueue（header-only）
add_executable(bench_pool bench/bench_pool.cpp)
target_include_directories(bench_pool PRIVATE 3rd/concurrentqueue)
target_link_libraries(bench_pool PRIVATE shm_ipc)

add_executable(bench_codec bench/bench_codec.cpp)
target_link_libraries(bench_codec PRIVATE shm_ipc)

# --- 传输层测试 ---
add_executable(test_codec test/test_codec.cpp)
target_link_libraries(test_codec PRIVATE shm_ipc)

add_executable(test_ringbuf_wrap test/test_ringbuf_wrap.cpp)
target_link_libraries(test_ringbuf_wrap PRIVATE shm_ipc)

add_executable(test_ringbuf_model test/test_ringbuf_model.cpp)
target_link_libraries(test_ringbuf_model PRIVATE shm_ipc)

add_executable(test_ringbuf_process test/test_ringbuf_process.cpp)
target_link_libraries(test_ringbuf_process PRIVATE shm_ipc)

add_executable(test_ringbuf_boundary test/test_ringbuf_boundary.cpp)
target_link_libraries(test_ringbuf_boundary PRIVATE shm_ipc)

# 测试使用 assert()，Release 构建的 -DNDEBUG 会将其全部编译掉，
# 必须显式恢复，否则测试形同虚设
foreach(t test_codec test_ringbuf_wrap test_ringbuf_boundary)
    target_compile_options(${t} PRIVATE -UNDEBUG)
endforeach()

# --- Protobuf（本地安装到 3rd/protobuf） ---
set(PROTOBUF_ROOT ${CMAKE_SOURCE_DIR}/3rd/protobuf)
list(APPEND CMAKE_PREFIX_PATH ${PROTOBUF_ROOT})
# protobuf 3.21 在 CentOS 上安装到 lib64
list(APPEND CMAKE_PREFIX_PATH ${PROTOBUF_ROOT}/lib64/cmake/protobuf)
find_package(Protobuf QUIET)

if(Protobuf_FOUND)
    message(STATUS "Protobuf found: ${Protobuf_VERSION}")

    # chain_bench.proto：异步接口的 protobuf 测试与基准共用
    set(CHAIN_PROTO_CC ${CMAKE_CURRENT_BINARY_DIR}/chain_bench.pb.cc)
    set(CHAIN_PROTO_H ${CMAKE_CURRENT_BINARY_DIR}/chain_bench.pb.h)
    add_custom_command(OUTPUT ${CHAIN_PROTO_CC} ${CHAIN_PROTO_H}
        COMMAND protobuf::protoc --cpp_out=${CMAKE_CURRENT_BINARY_DIR}
                --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto
                ${CMAKE_CURRENT_SOURCE_DIR}/proto/chain_bench.proto
        DEPENDS proto/chain_bench.proto protobuf::protoc
        VERBATIM)
    add_library(chain_proto STATIC ${CHAIN_PROTO_CC})
    target_include_directories(chain_proto PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(chain_proto PUBLIC protobuf::libprotobuf)
else()
    message(STATUS "Protobuf not found, skipping proto targets")
endif()

# Random-batch benchmark helper has no exception or allocation dependency.
add_executable(test_random_batch test/test_random_batch.cpp)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_random_batch PRIVATE -fno-exceptions)
endif()

# --- readiness 接口（Reactor / Acceptor / Connection） ---
# 无回调、无完成队列；测试与基准都不使用异常。
add_executable(test_reactor test/test_reactor.cpp)
add_executable(test_connection test/test_connection.cpp)
foreach(t test_reactor test_connection)
    target_link_libraries(${t} PRIVATE shm_ipc)
    target_compile_options(${t} PRIVATE -fno-exceptions -UNDEBUG)
endforeach()

foreach(t reactor_echo_server reactor_echo_client)
    add_executable(${t} src/${t}.cpp)
    target_link_libraries(${t} PRIVATE shm_ipc)
    target_compile_options(${t} PRIVATE -fno-exceptions)
endforeach()

add_executable(bench_reactor_echo bench/bench_reactor_echo.cpp)
target_link_libraries(bench_reactor_echo PRIVATE shm_ipc)
target_compile_options(bench_reactor_echo PRIVATE -fno-exceptions)
add_executable(bench_reactor_server src/reactor_echo_server.cpp)
target_link_libraries(bench_reactor_server PRIVATE shm_ipc)
target_compile_options(bench_reactor_server PRIVATE -fno-exceptions)
add_executable(bench_decoded_server src/reactor_echo_server.cpp)
target_link_libraries(bench_decoded_server PRIVATE shm_ipc)
target_compile_options(bench_decoded_server PRIVATE -fno-exceptions)
target_compile_definitions(bench_decoded_server PRIVATE SHM_ECHO_DECODE_REPLY)
