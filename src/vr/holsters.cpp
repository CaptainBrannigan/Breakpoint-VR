#include "holsters.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace bpvr {

const char* ItemKindName(ItemKind k)
{
    switch (k)
    {
    case ItemKind::LongGun: return "long gun";
    case ItemKind::Sidearm: return "sidearm";
    case ItemKind::Throwable: return "throwable";
    case ItemKind::Explosive: return "explosive";
    case ItemKind::Gadget: return "gadget";
    default: return "other";
    }
}

std::vector<EquipSlot> DefaultEquipSlots()
{
    // The game's input action names (strings in GRB.exe from GRB.exe+456F9D0). Breakpoint carries two primaries.
    auto slot = [](const char* action, const char* label, ItemKind kind, bool isWeapon, int priority) {
        EquipSlot s;
        s.action = action;
        s.label = label;
        s.kind = kind;
        s.isWeapon = isWeapon;
        s.priority = priority;
        return s;
    };
    return {
        slot("selectPrimaryWeapon", "Primary weapon", ItemKind::LongGun, true, 10),
        slot("selectSecondaryWeapon", "Secondary weapon", ItemKind::LongGun, true, 20),
        slot("selectSidearm", "Sidearm", ItemKind::Sidearm, true, 30),
        slot("selectFragGrenades", "Frag grenades", ItemKind::Throwable, false, 40),
        slot("selectFlashBangs", "Flashbangs", ItemKind::Throwable, false, 50),
        slot("selectDiversionGrenades", "Diversion grenades", ItemKind::Throwable, false, 60),
        slot("selectC4", "C4", ItemKind::Explosive, false, 70),
        slot("selectMines", "Mines", ItemKind::Explosive, false, 80),
        slot("selectFlareGun", "Flare gun", ItemKind::Gadget, true, 90),
    };
}

std::vector<HolsterZone> DefaultHolsterZones()
{
    // Offsets from the head (m), right-handed layout; first-guess values to tune in the headset.
    auto zone = [](const char* name, float x, float y, float z, float radius, uint32_t accepts, const char* bone) {
        HolsterZone h;
        h.name = name;
        h.offset = V3(x, y, z);
        h.radius = radius;
        h.accepts = accepts;
        h.engineBone = bone;
        return h;
    };
    const uint32_t longGun = KindBit(ItemKind::LongGun), sidearm = KindBit(ItemKind::Sidearm),
                   throwable = KindBit(ItemKind::Throwable), explosive = KindBit(ItemKind::Explosive),
                   gadget = KindBit(ItemKind::Gadget);
    return {
        zone("back, dominant shoulder", 0.17f, -0.12f, -0.08f, 0.15f, longGun, ""),
        zone("back, off shoulder", -0.17f, -0.12f, -0.08f, 0.15f, longGun, ""),
        zone("hip, dominant side", 0.20f, 0.02f, -0.72f, 0.13f, sidearm | gadget, ""),
        zone("chest", 0.0f, 0.16f, -0.38f, 0.12f, throwable, "Holster_Chest"),
        zone("belt, off side", -0.20f, 0.10f, -0.66f, 0.12f, throwable | explosive, ""),
        zone("belt, front", 0.10f, 0.20f, -0.62f, 0.11f, throwable | explosive | gadget, ""),
        zone("thigh, off side", -0.20f, 0.04f, -0.85f, 0.12f, sidearm | gadget | explosive | throwable, ""),
        zone("belt, back", 0.0f, -0.16f, -0.66f, 0.12f, explosive | gadget | throwable, ""),
        zone("thigh, dominant side", 0.20f, 0.06f, -0.92f, 0.12f, sidearm | gadget | explosive, ""),
    };
}

HolsterSystem::HolsterSystem() : zones_(DefaultHolsterZones()) {}

namespace {

std::string SlotSignature(const std::vector<EquipSlot>& slots)
{
    std::string sig;
    for (const EquipSlot& s : slots)
        if (s.available)
            sig += s.action + ";";
    return sig;
}

void LogLine(IGameAdapter* game, const char* text)
{
    if (game)
        game->Log(text);
}

} // namespace

bool HolsterSystem::SetSlots(const std::vector<EquipSlot>& slots, IGameAdapter* logTo)
{
    std::string sig = SlotSignature(slots);
    bool changed = sig != signature_ || slots.size() != slots_.size();
    slots_ = slots;
    if (!changed)
        return false;
    signature_ = sig;
    AutoAssign(logTo);
    return true;
}

void HolsterSystem::AutoAssign(IGameAdapter* logTo)
{
    for (HolsterZone& z : zones_)
        if (!z.pinned || z.slot >= static_cast<int>(slots_.size()) || (z.slot >= 0 && !slots_[z.slot].available))
            z.slot = -1;

    std::vector<int> order;
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i)
        order.push_back(i);
    std::stable_sort(order.begin(), order.end(),
                     [this](int a, int b) { return slots_[a].priority < slots_[b].priority; });

    char line[256];
    for (int i : order)
    {
        const EquipSlot& s = slots_[i];
        if (!s.available)
            continue;
        bool already = false;
        for (const HolsterZone& z : zones_)
            already = already || z.slot == i;
        if (already)
            continue;
        int chosen = -1;
        for (int zi = 0; zi < static_cast<int>(zones_.size()) && chosen < 0; ++zi)
            if (zones_[zi].slot < 0 && (zones_[zi].accepts & KindBit(s.kind)))
                chosen = zi;
        if (chosen >= 0)
        {
            zones_[chosen].slot = i;
            std::snprintf(line, sizeof(line), "holster: %s -> %s (%s)", s.label.c_str(), zones_[chosen].name.c_str(),
                          s.action.c_str());
        }
        else
            std::snprintf(line, sizeof(line), "holster: no free zone for %s (%s)", s.label.c_str(), ItemKindName(s.kind));
        LogLine(logTo, line);
    }
}

void HolsterSystem::UpdateBody(const Pose& head, bool leftHanded, const HolsterSettings& settings)
{
    headPosition_ = head.position;
    leftHanded_ = leftHanded;
    Vec3 f = ForwardOf(head.rotation);
    float horizontal = std::sqrt(f.x * f.x + f.y * f.y);
    if (horizontal < 0.1f) // looking straight up or down: keep the body where it was
        return;
    float headYaw = std::atan2(f.x, f.y);
    if (!haveBody_)
    {
        bodyYaw_ = headYaw;
        haveBody_ = true;
        return;
    }
    const float pi = 3.14159265f;
    float diff = std::remainder(headYaw - bodyYaw_, 2.0f * pi);
    float slack = settings.bodyYawSlackDegrees * pi / 180.0f;
    if (diff > slack)
        bodyYaw_ = std::remainder(bodyYaw_ + (diff - slack), 2.0f * pi);
    else if (diff < -slack)
        bodyYaw_ = std::remainder(bodyYaw_ + (diff + slack), 2.0f * pi);
}

Vec3 HolsterSystem::ZoneCentre(int zone) const
{
    const HolsterZone& z = zones_[zone];
    Vec3 forward = V3(std::sin(bodyYaw_), std::cos(bodyYaw_), 0.0f);
    Vec3 right = V3(std::cos(bodyYaw_), -std::sin(bodyYaw_), 0.0f);
    float x = leftHanded_ ? -z.offset.x : z.offset.x;
    return headPosition_ + right * x + forward * z.offset.y + V3(0.0f, 0.0f, z.offset.z);
}

int HolsterSystem::ZoneAt(const Vec3& handPosition) const
{
    if (!haveBody_)
        return -1;
    int best = -1;
    float bestDistance = 0.0f;
    for (int i = 0; i < static_cast<int>(zones_.size()); ++i)
    {
        float d = Distance(handPosition, ZoneCentre(i));
        if (d <= zones_[i].radius && (best < 0 || d < bestDistance))
        {
            best = i;
            bestDistance = d;
        }
    }
    return best;
}

const EquipSlot* HolsterSystem::SlotInZone(int zone) const
{
    if (zone < 0 || zone >= static_cast<int>(zones_.size()))
        return nullptr;
    int s = zones_[zone].slot;
    return s >= 0 && s < static_cast<int>(slots_.size()) ? &slots_[s] : nullptr;
}

} // namespace bpvr
