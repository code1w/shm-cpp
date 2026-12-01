"""Add symmetric counters to archived benchmark sources, never product headers."""
from pathlib import Path


def apply(source):
    header=source/'diagnostic.hpp'
    header.write_text('''#pragma once
#include <cstdio>
#include <cstdint>
namespace controlled_diag {
struct counters {
    uint64_t peeks=0,empty=0,snapshots=0,commits=0,read_bytes=0,flushes=0,write_bytes=0;
    ~counters() {
        std::fprintf(stderr,"DIAG peeks=%llu empty=%llu snapshots=%llu commits=%llu read_bytes=%llu flushes=%llu write_bytes=%llu\\n",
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
''')
    for directory in [source/'include/shm_ipc',source/'legacy/include/shm_ipc']:
        p=directory/'ring_channel.hpp';s=p.read_text()
        s=s.replace('#include "common.hpp"',f'#include "{header}"\n#include "common.hpp"')
        start=s.index('    int Peek(');end=s.index('    // ---- 批量写入',start)
        part=s[start:end].replace('return rc;', 'return controlled_diag::peek(rc);')
        part=part.replace('return Ring::Peek(read_region_.Get(), seg1, seg1_len, seg2, seg2_len);', 'return controlled_diag::peek(Ring::Peek(read_region_.Get(), seg1, seg1_len, seg2, seg2_len));')
        part=part.replace('Ring::CommitRead(read_region_.Get(), len);', 'if(len) { ++controlled_diag::stats.commits; controlled_diag::stats.read_bytes+=len; }\n        Ring::CommitRead(read_region_.Get(), len);')
        s=s[:start]+part+s[end:];p.write_text(s)
        p=directory/'ringbuf.hpp';s=p.read_text().replace('#include <atomic>',f'#include "{header}"\n#include <atomic>')
        s=s.replace('hdr_->write_pos.store(w_, std::memory_order_release);', '++controlled_diag::stats.flushes;\n            controlled_diag::stats.write_bytes+=w_-w_start_;\n            hdr_->write_pos.store(w_, std::memory_order_release);')
        p.write_text(s)
