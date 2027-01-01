#include "common.h"
#include "MemoryHeap.h"
#include "MemoryMgr.h"
#include "Streaming.h"

uint8 *pMemoryTop;

extern uint8 _end[];
extern uint8 _stack_size[];

void
InitMemoryMgr(void)
{
#ifdef USE_CUSTOM_ALLOCATOR
#ifdef GTA_PS2
	// not quite clear what the 0x1000s and 0x10 are exactly
	uint32 memUsed = (uint32)_end + (uint32)_stack_size + 0x1000 + 0x1000;
	uint32 heapSize = 32*1024*1024 - memUsed - 0x10;
printf("Heap size: %d\n", heapSize);
	gMainHeap.Init(heapSize);

#else
	// randomly allocate 128mb
	gMainHeap.Init(128*1024*1024);
#endif
#endif
}


RwMemoryFunctions memFuncs = {
	MemoryMgrMalloc,
	MemoryMgrFree,
	MemoryMgrRealloc,
	MemoryMgrCalloc
};

void *operator new(size_t sz) throw() { return MemoryMgrMalloc(sz); }
void *operator new[](size_t sz) throw() { return MemoryMgrMalloc(sz); }
void operator delete(void *ptr) throw() { MemoryMgrFree(ptr); }
void operator delete[](void *ptr) throw() { MemoryMgrFree(ptr); }

extern "C" void *__real_malloc(size_t size);
extern "C" void *__real_realloc(void *ptr, size_t size);
extern "C" void *__real_calloc(size_t num, size_t size);
extern "C" void __real_free(void *ptr);

static bool
TryFreeStreamingMemory(void)
{
	if (CStreaming::RemoveLeastUsedModel(0))
		return true;
	if (CStreaming::ms_memoryUsed > 1024 * 1024) {
		size_t before = CStreaming::ms_memoryUsed;
		CStreaming::DeleteRwObjectsBehindCamera(CStreaming::ms_memoryUsed / 2);
		return CStreaming::ms_memoryUsed < before;
	}
	return false;
}

extern "C" void *
__wrap_malloc(size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	if (gMainHeap.m_start != nil)
		return gMainHeap.Malloc(size);
#endif
	void *mem = __real_malloc(size);
#ifndef USE_CUSTOM_ALLOCATOR
	while (mem == nil && TryFreeStreamingMemory())
		mem = __real_malloc(size);
#endif
	return mem;
}

extern "C" void *
__wrap_realloc(void *ptr, size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	if (gMainHeap.m_start != nil)
		return gMainHeap.Realloc(ptr, size);
#endif
	void *mem = __real_realloc(ptr, size);
#ifndef USE_CUSTOM_ALLOCATOR
	while (mem == nil && TryFreeStreamingMemory())
		mem = __real_realloc(ptr, size);
#endif
	return mem;
}

extern "C" void *
__wrap_calloc(size_t num, size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	if (gMainHeap.m_start != nil) {
		void *mem = gMainHeap.Malloc(num * size);
		if (mem != nil)
			memset(mem, 0, num * size);
		return mem;
	}
#endif
	void *mem = __real_calloc(num, size);
#ifndef USE_CUSTOM_ALLOCATOR
	while (mem == nil && TryFreeStreamingMemory())
		mem = __real_calloc(num, size);
#endif
	return mem;
}

extern "C" void
__wrap_free(void *ptr)
{
	if (ptr == nil)
		return;
#ifdef USE_CUSTOM_ALLOCATOR
	if (gMainHeap.m_start != nil && (uint8 *)ptr >= (uint8 *)gMainHeap.m_start && (uint8 *)ptr <= (uint8 *)gMainHeap.m_end) {
		gMainHeap.Free(ptr);
		return;
	}
#endif
	__real_free(ptr);
}

void*
MemoryMgrMalloc(size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	void *mem = gMainHeap.Malloc(size);
	while (mem == nil && TryFreeStreamingMemory())
		mem = gMainHeap.Malloc(size);
#else
	void *mem = __wrap_malloc(size);
#endif
	if(mem != nil && (uint8*)mem + size > pMemoryTop)
		pMemoryTop = (uint8*)mem + size ;
	return mem;
}

void*
MemoryMgrRealloc(void *ptr, size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	void *mem = gMainHeap.Realloc(ptr, size);
	while (mem == nil && TryFreeStreamingMemory())
		mem = gMainHeap.Realloc(ptr, size);
#else
	void *mem = __wrap_realloc(ptr, size);
#endif
	if(mem != nil && (uint8*)mem + size  > pMemoryTop)
		pMemoryTop = (uint8*)mem + size ;
	return mem;
}

void*
MemoryMgrCalloc(size_t num, size_t size)
{
#ifdef USE_CUSTOM_ALLOCATOR
	void *mem = gMainHeap.Malloc(num*size);
	while (mem == nil && TryFreeStreamingMemory())
		mem = gMainHeap.Malloc(num*size);
#else
	void *mem = __wrap_calloc(num, size);
#endif
	if(mem != nil && (uint8*)mem + size  > pMemoryTop)
		pMemoryTop = (uint8*)mem + size ;
#ifdef FIX_BUGS
	if (mem != nil)
		memset(mem, 0, num*size);
#endif
	return mem;
}

void
MemoryMgrFree(void *ptr)
{
#ifdef USE_CUSTOM_ALLOCATOR
#ifdef FIX_BUGS
	// i don't suppose this is handled by RW?
	if(ptr == nil) return;
#endif
	gMainHeap.Free(ptr);
#else
	free(ptr);
#endif
}

void *
RwMallocAlign(RwUInt32 size, RwUInt32 align)
{
#if defined (FIX_BUGS) || defined(FIX_BUGS_64)
	uintptr ptralign = align-1;
	void *mem = (void *)MemoryMgrMalloc(size + sizeof(uintptr) + ptralign);

	ASSERT(mem != nil);

	void *addr = (void *)((((uintptr)mem) + sizeof(uintptr) + ptralign) & ~ptralign);

	ASSERT(addr != nil);
#else
	void *mem = (void *)MemoryMgrMalloc(size + align);

	ASSERT(mem != nil);

	void *addr = (void *)((((uintptr)mem) + align) & ~(align - 1));

	ASSERT(addr != nil);
#endif

	*(((void **)addr) - 1) = mem;

	return addr;
}

void
RwFreeAlign(void *mem)
{
	ASSERT(mem != nil);

	void *addr = *(((void **)mem) - 1);

	ASSERT(addr != nil);

	MemoryMgrFree(addr);
}
