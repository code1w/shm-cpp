#pragma once
#include <cstdio>
#include <cstdint>
namespace controlled_diag {
struct counters {
    uint64_t peeks=0,empty=0,snapshots=0,commits=0,read_bytes=0,flushes=0,write_bytes=0;
    ~counters() {
        std::fprintf(stderr,"DIAG peeks=%llu empty=%llu snapshots=%llu commits=%llu read_bytes=%llu flushes=%llu write_bytes=%llu\n",
            (unsigned long long)peeks,(unsigned long long)empty,(unsigned long long)snapshots,
            (unsigned long long)commits,(unsigned long long)read_bytes,(unsigned long long)flushes,(unsigned long long)write_bytes);
    }
};
inline counters stats;
inline int peek(int rc) noexcept {
    ++stats.peeks;
    if(rc==-1) ++stats.empty;
    if(rc==0) ++stats.snapshots;
    return rc;
}
}
