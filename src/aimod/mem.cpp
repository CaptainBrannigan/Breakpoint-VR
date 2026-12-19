#include "mem.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <vector>

namespace bpai::mem {

namespace {

// The copy itself, exception-guarded (callers check the pages first: a fault here is a first-chance exception every
// vectored handler in the process sees, the protection's and the VR mod's crash log included).
bool GuardedCopy(uintptr_t address, void* out, size_t size)
{
    __try
    {
        memcpy(out, reinterpret_cast<const void*>(address), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct Section
{
    uintptr_t begin = 0, end = 0;
    DWORD flags = 0;
};

std::vector<Section> g_sections;
uintptr_t g_imageEnd = 0;
uint32_t g_sizeOfImage = 0;

const Section* SectionOf(uintptr_t a)
{
    for (const Section& s : g_sections)
        if (a >= s.begin && a < s.end)
            return &s;
    return nullptr;
}

bool QueryReadable(uintptr_t address)
{
    MEMORY_BASIC_INFORMATION mbi{};
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                PAGE_EXECUTE_WRITECOPY;
    return VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
           (mbi.Protect & kReadable) != 0 && (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
}

bool QueryWritableHeap(uintptr_t address)
{
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
           mbi.Type == MEM_PRIVATE && (mbi.Protect & 0xFF) == PAGE_READWRITE && (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) == 0;
}

} // namespace

uintptr_t Base()
{
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    return base;
}

bool InitImage()
{
    if (!g_sections.empty())
        return true;
    const uintptr_t b = Base();
    IMAGE_DOS_HEADER dos{};
    if (!Read(b, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    IMAGE_NT_HEADERS64 nt{};
    if (!Read(b + dos.e_lfanew, &nt) || nt.Signature != IMAGE_NT_SIGNATURE)
        return false;
    g_sizeOfImage = nt.OptionalHeader.SizeOfImage;
    g_imageEnd = b + g_sizeOfImage;
    const uintptr_t first = b + dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections && i < 96; ++i)
    {
        IMAGE_SECTION_HEADER sh{};
        if (!Read(first + i * sizeof(IMAGE_SECTION_HEADER), &sh))
            return false;
        Section s;
        s.begin = b + sh.VirtualAddress;
        s.end = s.begin + (sh.Misc.VirtualSize ? sh.Misc.VirtualSize : sh.SizeOfRawData);
        s.flags = sh.Characteristics;
        g_sections.push_back(s);
    }
    return !g_sections.empty();
}

uint32_t SizeOfImage() { return g_sizeOfImage; }

bool InImage(uintptr_t a) { return a >= Base() && a < g_imageEnd; }

bool InCode(uintptr_t a)
{
    const Section* s = SectionOf(a);
    return s && (s->flags & IMAGE_SCN_MEM_EXECUTE);
}

bool InConstData(uintptr_t a)
{
    const Section* s = SectionOf(a);
    return s && !(s->flags & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_WRITE)) && (s->flags & IMAGE_SCN_MEM_READ);
}

bool InData(uintptr_t a)
{
    const Section* s = SectionOf(a);
    return s && (s->flags & IMAGE_SCN_MEM_WRITE) && !(s->flags & IMAGE_SCN_MEM_EXECUTE);
}

bool PageCache::Ok(uintptr_t address)
{
    if (address < 0x10000)
        return false;
    const uintptr_t page = address >> 12;
    auto it = m_pages.find(page);
    if (it != m_pages.end())
        return it->second;
    const bool ok = QueryReadable(address);
    m_pages.emplace(page, ok);
    return ok;
}

bool Read(uintptr_t address, void* out, size_t size)
{
    if (address < 0x10000 || size == 0)
        return false;
    if (!QueryReadable(address) || !QueryReadable(address + size - 1))
        return false;
    return GuardedCopy(address, out, size);
}

bool ReadHeap(uintptr_t address, void* out, size_t size, PageCache* pages)
{
    if (address < 0x10000 || size == 0)
        return false;
    if (pages)
    {
        if (!pages->Ok(address, size))
            return false;
    }
    else if (!QueryReadable(address) || !QueryReadable(address + size - 1))
        return false;
    return GuardedCopy(address, out, size);
}

namespace {

// GRB.exe's pages seen readable: one bit per 4 KB page, all forgotten every few seconds (the protection changes its
// pages' access while it unpacks; a page that turned unreadable is then seen again before it is read).
constexpr size_t kMaxImagePages = 0x40000000 >> 12; // images up to 1 GB (GRB.exe: 0x2038E000); larger ones: no cache
constexpr ULONGLONG kImageCacheMs = 5000;
std::atomic<uint64_t> g_imageReadable[kMaxImagePages / 64];
std::atomic<ULONGLONG> g_imageCacheAt{0};

bool ImagePageReadable(uintptr_t a)
{
    const uintptr_t page = (a - Base()) >> 12;
    const bool cached = page < kMaxImagePages;
    if (cached && ((g_imageReadable[page / 64].load(std::memory_order_relaxed) >> (page % 64)) & 1))
        return true;
    if (!QueryReadable(a))
        return false;
    if (cached)
        g_imageReadable[page / 64].fetch_or(1ull << (page % 64), std::memory_order_relaxed);
    return true;
}

} // namespace

bool ReadImage(uintptr_t address, void* out, size_t size)
{
    if (size == 0 || !InImage(address) || !InImage(address + size - 1))
        return false;
    const ULONGLONG now = GetTickCount64();
    if (now - g_imageCacheAt.load(std::memory_order_relaxed) > kImageCacheMs)
    {
        g_imageCacheAt.store(now, std::memory_order_relaxed);
        for (auto& w : g_imageReadable)
            w.store(0, std::memory_order_relaxed);
    }
    for (uintptr_t p = address & ~uintptr_t(0xFFF); p <= address + size - 1; p += 0x1000)
        if (!ImagePageReadable(p))
            return false; // (not readable yet / any more: not read, no exception raised)
    return GuardedCopy(address, out, size);
}

bool CodeLooksHooked(const void* fn)
{
    uint8_t b[12] = {};
    if (!fn || !Read(reinterpret_cast<uintptr_t>(fn), b, sizeof(b)))
        return false;
    return b[0] == 0xE9 || b[0] == 0xEB || (b[0] == 0xFF && b[1] == 0x25) || (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0);
}

bool PlausibleHeapPointer(uintptr_t p)
{
    return p >= 0x10000 && (p & 7) == 0 && p < 0x00007FFFFFFF0000ull && !InImage(p);
}

bool WriteHeap(uintptr_t address, const void* data, size_t size)
{
    if (address < 0x10000 || size == 0 || size > 8 || InImage(address) || InImage(address + size - 1))
        return false;
    if (!QueryWritableHeap(address) || !QueryWritableHeap(address + size - 1))
        return false;
    __try
    {
        memcpy(reinterpret_cast<void*>(address), data, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace bpai::mem
