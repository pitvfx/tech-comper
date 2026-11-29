#pragma once

#include <cstddef>

namespace tc::core {

// Memory for image planes (one channel of a tile or image). Fresh memory is expensive to touch
// the first time: every 4 KB page is a kernel page fault, and faults from many threads contend on
// one lock. A 1080p render of 5 channels (~41 MB of new tiles) spent ~23 ms in faults on one
// thread, against ~6 ms to rewrite memory already touched. So:
//   - Planes up to kPlaneBlockBytes (a 256x256 float tile plane) come from 2 MB slabs that are
//     never returned to the system. A freed block goes to a free list and the next plane reuses
//     it, already faulted in. The memory kept is the peak in use (bounded by the tile cache's budget).
//   - Slabs and larger planes (whole images) are 2 MB aligned. They were advised as transparent
//     huge pages until 2026-11-29 (one fault per 2 MB: 41 MB ~8 ms instead of ~23 on unfragmented
//     memory), but faults on advised memory stall in direct compaction once memory is fragmented
//     (see plane_memory.cpp): reuse is what keeps renders fast.
// Memory is 64-byte aligned at least and uninitialised. Thread-safe.
inline constexpr std::size_t kPlaneBlockBytes = std::size_t{256} * 256 * sizeof(float);

float* allocatePlane(std::size_t floats);
void freePlane(float* plane, std::size_t floats) noexcept;

struct PlaneMemoryStats {
    std::size_t slabBytes = 0;   // held in slabs (in use or free)
    std::size_t freeBlocks = 0;  // blocks ready for reuse
    std::size_t largeBytes = 0;  // larger planes currently allocated
};
PlaneMemoryStats planeMemoryStats();

}  // namespace tc::core
