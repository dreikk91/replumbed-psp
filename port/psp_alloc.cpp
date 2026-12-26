/* Native PSP C++ allocator for Replumbed game objects.
 * Routes operator new/delete to the game's Memory::currentHeapPtr, while keeping
 * PSP newlib malloc/free completely intact for the C port layer, stdio and GE. */
#include "System/Heap.hpp"

void operator delete[](void* block) throw()
{
    Memory::deallocate(Memory::currentHeapPtr, block);
}

void operator delete(void* block) throw()
{
    Memory::deallocate(Memory::currentHeapPtr, block);
}

void* operator new[](__SIZE_TYPE__ size)
{
    return Memory::allocate(Memory::currentHeapPtr, (u32)size);
}

void* operator new(__SIZE_TYPE__ size)
{
    return Memory::allocate(Memory::currentHeapPtr, (u32)size);
}
