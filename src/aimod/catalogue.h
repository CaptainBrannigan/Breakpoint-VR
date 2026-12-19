#pragma once
// The AI records the mod exposes (generated from the shipped DB container by tools\gen_catalogue.ps1): every AI data
// record plus the config roots (DBSoldierConfig and its civilian / drone / animal siblings), grouped by section and
// group, with the static count of teammate and other config roots that reference each record.

#include <cstdint>
#include <string>

namespace bpai::catalogue {

struct Row
{
    uint64_t id;
    uint32_t classHash;
    const char* name;
    const char* section; // "Teammates", "Enemies", "Drones and vehicles", "Animals", "Other"
    const char* group;   // e.g. "Follow", "Orders", "Visual detection"
    int staticTeamUsers;  // teammate config roots (SC_TGT_Teammate*) referencing it in the shipped data
    int staticOtherUsers; // other config roots referencing it
};

int Count();
const Row& At(int index);
int Find(uint64_t id); // index or -1

// The config root classes (their handle members tell which records each kind of NPC uses).
bool IsRootClass(uint32_t classHash);
bool IsTeammateRoot(const Row& row); // "SC_TGT_Teammate..."

// CRC32 name of a property / class hash (ai_names.h), or nullptr.
const char* NameOf(uint32_t hash);
// "Name" or "HASH" for display; for a path "HASH[i].HASH" every hash is replaced by its name where known.
std::string HashLabel(uint32_t hash);
std::string PathLabel(const std::string& path);

} // namespace bpai::catalogue
