#include "catalogue.h"

#include "ai_names.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace bpai::catalogue {

namespace {

const Row kRows[] = {
#include "ai_catalogue.inc"
};

const std::unordered_map<uint64_t, int>& IdIndex()
{
    static const std::unordered_map<uint64_t, int> index = [] {
        std::unordered_map<uint64_t, int> m;
        for (int i = 0; i < static_cast<int>(sizeof(kRows) / sizeof(kRows[0])); ++i)
            m.emplace(kRows[i].id, i);
        return m;
    }();
    return index;
}

} // namespace

int Count() { return static_cast<int>(sizeof(kRows) / sizeof(kRows[0])); }
const Row& At(int index) { return kRows[index]; }

int Find(uint64_t id)
{
    const auto& m = IdIndex();
    auto it = m.find(id);
    return it == m.end() ? -1 : it->second;
}

bool IsRootClass(uint32_t c) { return c == 0x2A1FF55D || c == 0xBEEE7A84 || c == 0x6B56BDE2 || c == 0x4F762778; }

bool IsTeammateRoot(const Row& row) { return row.classHash == 0x2A1FF55D && strncmp(row.name, "SC_TGT_Teammate", 15) == 0; }

const char* NameOf(uint32_t hash)
{
    const auto* begin = std::begin(names::kNames);
    const auto* end = std::end(names::kNames);
    const auto* it = std::lower_bound(begin, end, hash, [](const names::Entry& e, uint32_t h) { return e.hash < h; });
    return it != end && it->hash == hash ? it->name : nullptr;
}

std::string HashLabel(uint32_t hash)
{
    if (const char* n = NameOf(hash))
        return n;
    char b[12];
    snprintf(b, sizeof(b), "%08X", hash);
    return b;
}

std::string PathLabel(const std::string& path)
{
    std::string out;
    size_t i = 0;
    while (i < path.size())
    {
        // A hash starts a segment (the path's start or after a '.'), never inside "[...]".
        if (i + 8 <= path.size() && (i == 0 || path[i - 1] == '.'))
        {
            uint32_t h = 0;
            bool hex = true;
            for (size_t k = 0; k < 8 && hex; ++k)
            {
                const char c = path[i + k];
                int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
                if (d < 0)
                    hex = false;
                else
                    h = (h << 4) | static_cast<uint32_t>(d);
            }
            if (hex)
            {
                out += HashLabel(h);
                i += 8;
                continue;
            }
        }
        out += path[i++];
    }
    return out;
}

} // namespace bpai::catalogue
