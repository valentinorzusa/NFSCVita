#ifndef LIB_HEAP_H_
#define LIB_HEAP_H_

#include <x86.h>

namespace win32
{

// Guest heap behind HeapAlloc and GlobalAlloc: 16-byte granular blocks in guest memory. Small and medium sizes
// come from size classes carved out of 1 MB chunks; large blocks are whole guest memory blocks. Any thread.
namespace heap
{

// Guest address of a new block (16-byte aligned, zeroed when asked), 0 when guest memory is exhausted.
x86::reg32 allocate(x86::reg32 size, bool zero);
// Non-fatal 4 KB-aligned high-arena block for TrackStreamer Pool 7 overflow (0 on exhaustion); freed by heap::release.
x86::reg32 tryAllocateOverflow(x86::reg32 size);
// Bytes currently held in live TrackStreamer overflow blocks.
x86::reg32 overflowUsed();
// False if the address is not a live block.
bool release(x86::reg32 address);
// Requested size of a live block, or 0xffffffff.
x86::reg32 size(x86::reg32 address);
// Called after each large block of 8 MB or more (diagnostics: who asks for it).
void setLargeHook(void (*hook)());
// Bytes the guest holds in live blocks (log statistics).
x86::reg32 used();

}

}

#endif
