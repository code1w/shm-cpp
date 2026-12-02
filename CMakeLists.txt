cmake_minimum_required(VERSION 3.14)
project(shm_ipc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra -pedantic)

# 可选 sanitizer 构建：-DSHM_IPC_SANITIZE=address,undefined 或 thread
set(SHM_IPC_SANITIZE "" CACHE STRING
    "Enable sanitizers (e.g. address,undefined or thread)")
if(SHM_IPC_SANITIZE)
    add_compile_options(-fsanitize=${SHM_IPC_SANITIZE} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${SHM_IPC_SANITIZE})
endif()

add_library(shm_ipc INTERFACE)
target_include_directories(shm_ipc INTERFACE include/)
# io_context 内部持有握手/accept 线程（std::thread/mutex），接口依赖须传递给使用方
find_package(Threads REQUIRED)
target_link_libraries(shm_ipc INTERFACE Threads::Threads)

# --- 传输层基准（RingChannel / PodCodec 直接读写） ---
add_executable(bench_socket bench/bench_socket.cpp)
target_link_libraries(bench_socket PRIVATE shm_ipc)

add_executable(bench_shm bench/bench_shm.cpp)
target_link_libraries(bench_shm PRIVATE shm_ipc)

add_executable(bench_batch bench/bench_batch.cpp)
target_link_libraries(bench_batch PRIVATE shm_ipc)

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

add_executable(socket_server src/socket_server.cpp)
target_link_libraries(socket_server PRIVATE shm_ipc)

add_executable(socket_client src/socket_client.cpp)
target_link_libraries(socket_client PRIVATE shm_ipc)

# --- Protobuf（本地安装到 3rd/protobuf） ---
set(PROTOBUF_ROOT ${CMAKE_SOURCE_DIR}/3rd/protobuf)
list(APPEND CMAKE_PREFIX_PATH ${PROTOBUF_ROOT})
# protobuf 3.21 在 CentOS 上安装到 lib64
list(APPEND CMAKE_PREFIX_PATH ${PROTOBUF_ROOT}/lib64/cmake/protobuf)
find_package(Protobuf QUIET)

if(Protobuf_FOUND)
    message(STATUS "Protobuf found: ${Protobuf_VERSION}")

    add_library(shm_proto proto/shm_messages.pb.cc)
    target_include_directories(shm_proto PUBLIC
        ${CMAKE_SOURCE_DIR}/proto
        ${Protobuf_INCLUDE_DIRS})
    target_link_libraries(shm_proto PUBLIC protobuf::libprotobuf)

    add_executable(test_proto_codec test/test_proto_codec.cpp)
    target_link_libraries(test_proto_codec PRIVATE shm_ipc shm_proto)
    target_compile_options(test_proto_codec PRIVATE -UNDEBUG)

    add_executable(test_proto_wrap test/test_proto_wrap.cpp)
    target_link_libraries(test_proto_wrap PRIVATE shm_ipc shm_proto)
    target_compile_options(test_proto_wrap PRIVATE -UNDEBUG)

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

# --- Asio 风格接口（io_context / acceptor / connection / steady_timer） ---
# Native completion-based API, intentionally built without exception support.
add_executable(test_async_context test/test_async_context.cpp)
add_executable(test_async_connection test/test_async_connection.cpp)
foreach(t test_async_context test_async_connection)
    target_link_libraries(${t} PRIVATE shm_ipc)
    target_compile_options(${t} PRIVATE -fno-exceptions -UNDEBUG)
    target_link_options(${t} PRIVATE -Wl,--wrap=_ZnwmRKSt9nothrow_t)
endforeach()
target_link_options(test_async_context PRIVATE -Wl,--wrap=_ZnamRKSt9nothrow_t)
target_link_options(test_async_connection PRIVATE -Wl,--wrap=mmap)

foreach(t async_echo_server async_echo_client)
    add_executable(${t} src/${t}.cpp)
    target_link_libraries(${t} PRIVATE shm_ipc)
    target_compile_options(${t} PRIVATE -fno-exceptions)
endforeach()

if(Protobuf_FOUND)
    add_executable(test_async_protobuf test/test_async_protobuf.cpp)
    target_link_libraries(test_async_protobuf PRIVATE shm_ipc chain_proto)
    target_compile_options(test_async_protobuf PRIVATE -fno-exceptions -UNDEBUG)
endif()

add_executable(bench_async_echo bench/bench_async_echo.cpp)
target_link_libraries(bench_async_echo PRIVATE shm_ipc)
target_compile_options(bench_async_echo PRIVATE -fno-exceptions)
add_executable(bench_async_server src/async_echo_server.cpp)
target_link_libraries(bench_async_server PRIVATE shm_ipc)
target_compile_options(bench_async_server PRIVATE -fno-exceptions)
add_executable(bench_decoded_server src/async_echo_server.cpp)
target_link_libraries(bench_decoded_server PRIVATE shm_ipc)
target_compile_options(bench_decoded_server PRIVATE -fno-exceptions)
target_compile_definitions(bench_decoded_server PRIVATE SHM_ECHO_DECODE_REPLY)

add_executable(test_batched_receive test/test_batched_receive.cpp)
target_link_libraries(test_batched_receive PRIVATE shm_ipc)
target_compile_options(test_batched_receive PRIVATE -fno-exceptions -UNDEBUG)
target_link_options(test_batched_receive PRIVATE -Wl,--wrap=_ZnwmRKSt9nothrow_t -Wl,--wrap=mmap)

add_executable(test_batched_send test/test_batched_send.cpp)
target_link_libraries(test_batched_send PRIVATE shm_ipc)
target_compile_options(test_batched_send PRIVATE -fno-exceptions -UNDEBUG)
target_link_options(test_batched_send PRIVATE -Wl,--wrap=_ZnamRKSt9nothrow_t -Wl,--wrap=mmap -Wl,--wrap=write)
if(Protobuf_FOUND)
    add_executable(test_batched_send_protobuf test/test_batched_send.cpp)
    target_compile_definitions(test_batched_send_protobuf PRIVATE SHM_BATCH_TEST_PROTOBUF)
    target_link_libraries(test_batched_send_protobuf PRIVATE shm_ipc chain_proto)
    target_compile_options(test_batched_send_protobuf PRIVATE -fno-exceptions -UNDEBUG)
    target_link_options(test_batched_send_protobuf PRIVATE -Wl,--wrap=_ZnamRKSt9nothrow_t -Wl,--wrap=mmap -Wl,--wrap=write)
endif()
