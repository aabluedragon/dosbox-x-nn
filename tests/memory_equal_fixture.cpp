#include "nn_memory_equal.h"
#include <cassert>
#include <iostream>
#include <vector>
int main() {
    std::vector<uint8_t> a(8192+32), b(a.size());
    uint32_t random=1;
    for (auto &v:a) {random=random*1664525u+1013904223u;v=uint8_t(random>>24);}
    for (size_t offset=0;offset<16;offset++) {
        for (size_t bytes: {size_t(0),size_t(1),size_t(15),size_t(16),size_t(63),size_t(64),size_t(65),size_t(4096)}) {
            b=a;
            assert(NN_MemoryEqual(a.data()+offset,b.data()+offset,bytes));
            for (size_t p=0;p<bytes;p++) {
                b[offset+p]^=0x80;
                assert(!NN_MemoryEqual(a.data()+offset,b.data()+offset,bytes));
                b[offset+p]^=0x80;
            }
        }
    }
    std::cout<<"all offsets and changed bytes matched memcmp\n";
}
