#pragma once
// Guarded memory access for the AI Tuner. GRB.exe has an anti-tamper layer that sabotages play when its code or
// read-only data is changed, so the rules here are hard:
//  - Reads: every page is first checked to be committed, readable and not a guard / no-access page (a guarded read
//    would clear a guard flag; a faulting one would reach every vectored exception handler first), then copied through
//    an exception guard.
//  - Writes: ONLY to committed private heap pages with PAGE_READWRITE (never MEM_IMAGE, so never anything inside
//    GRB.exe or any other module), through an exception guard. That is the same kind of write the game's own live
//    tuning (LGE) does to the same data objects.
// Nothing here calls into GRB.exe.

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace bpai::mem {

// GRB.exe's base and its section ranges, read from the in-memory PE headers.
uintptr_t Base();
bool InitImage();            // false: the host isn't a PE we can read
uint32_t SizeOfImage();
bool InImage(uintptr_t a);   // anywhere in GRB.exe's image
bool InCode(uintptr_t a);    // an executable section
bool InConstData(uintptr_t a); // a read-only, non-executable section (vtables live here)
bool InData(uintptr_t a);    // a writable, non-executable section (TypeInfos, globals)

// Readable heap check, cached per pass (VirtualQuery once per page).
class PageCache
{
public:
    bool Ok(uintptr_t address);
    bool Ok(uintptr_t address, size_t size) { return size == 0 || (Ok(address) && Ok(address + size - 1)); }

private:
    std::unordered_map<uintptr_t, bool> m_pages;
};

// Every read checks its pages first (committed, readable, not a guard or no-access page) and only then copies, through
// an exception guard: an unreadable page is a plain false, never an exception (which the protection's and the VR mod's
// vectored handlers would see first).
// Any address (its first and last page checked); false on an unreadable page or an address below 64 KB.
bool Read(uintptr_t address, void* out, size_t size);
template <typename T> bool Read(uintptr_t address, T* out) { return Read(address, out, sizeof(T)); }
// Heap read: page-checked first (pages may be nullptr: an uncached check).
bool ReadHeap(uintptr_t address, void* out, size_t size, PageCache* pages);
template <typename T> bool ReadHeap(uintptr_t address, T* out, PageCache* pages) { return ReadHeap(address, out, sizeof(T), pages); }
// Image read (GRB.exe's own sections): only inside the image; every page it touches checked (readable pages are
// remembered for a few seconds).
bool ReadImage(uintptr_t address, void* out, size_t size);
template <typename T> bool ReadImage(uintptr_t address, T* out) { return ReadImage(address, out, sizeof(T)); }
// A function whose first bytes are a jump (jmp rel32 / rel8, jmp [rip], mov rax + jmp rax): another module hooked it.
bool CodeLooksHooked(const void* fn);
// A pointer that may point to a game object: 8-aligned, above 64 KB, below the user-space top, outside GRB.exe.
bool PlausibleHeapPointer(uintptr_t p);

// The only write in the mod: size 1-8 bytes into a committed MEM_PRIVATE PAGE_READWRITE page (both ends checked),
// exception-guarded. Returns false (and writes nothing) for anything else.
bool WriteHeap(uintptr_t address, const void* data, size_t size);

} // namespace bpai::mem
