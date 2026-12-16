#include "viewsteer.h"
#include "log.h"
#include "settings.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <mutex>

// VIEW STEER (viewsteer.h). The requests table: one slot per caller, under a small lock (Set may come from the game thread,
// Pick from the render thread's stereo update).
namespace bpvr::viewsteer {
namespace {

struct Slot
{
    bool on = false;
    Request req;
    unsigned long long lastSet = 0; // (the request lapses 250 ms after this)
    unsigned long long since = 0;   // (this request's start: the earlier one keeps an equal-priority overlap)
};

std::mutex g_mutex;
Slot g_slots[kCallerCount];
int g_lastWinner = -1;
unsigned g_lastWaitingMask = 0;
int g_logs = 0;
constexpr int kLogCap = 400;

constexpr const char* kNames[kCallerCount] = {"the game's focus"};
static_assert(sizeof(settings::kViewSteerPriority) / sizeof(settings::kViewSteerPriority[0]) == kCallerCount,
              "a priority setting per view-steer caller");

bool CallerToggle(int caller)
{
    switch (caller)
    {
    case kFocus:
        return settings::kFollowGameFocus;
    default:
        return true;
    }
}

} // namespace

const char* Name(int caller) { return caller >= 0 && caller < kCallerCount ? kNames[caller] : "?"; }

bool Enabled(int caller) { return settings::kViewSteer && caller >= 0 && caller < kCallerCount && CallerToggle(caller); }

void Set(int caller, const Request& r)
{
    if (caller < 0 || caller >= kCallerCount)
        return;
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_mutex);
    Slot& s = g_slots[caller];
    if (!s.on || now - s.lastSet > 250)
        s.since = now; // (a new request: a lapsed one counts as ended)
    s.on = true;
    s.req = r;
    s.lastSet = now;
}

void Clear(int caller)
{
    if (caller < 0 || caller >= kCallerCount)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_slots[caller].on = false;
}

bool Pick(Winner* w)
{
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_mutex);
    int best = -1, bestPri = -1;
    unsigned long long bestSince = 0;
    unsigned fresh = 0;
    for (int i = 0; i < kCallerCount; ++i)
    {
        const Slot& s = g_slots[i];
        if (!s.on || now - s.lastSet > 250 || !Enabled(i))
            continue;
        fresh |= 1u << i;
        const int pri = std::clamp(settings::kViewSteerPriority[i], 0, 10);
        if (pri > bestPri || (pri == bestPri && s.since < bestSince))
        {
            best = i;
            bestPri = pri;
            bestSince = s.since;
        }
    }
    const unsigned waiting = best >= 0 ? fresh & ~(1u << best) : 0;
    if (best != g_lastWinner)
    {
        if (g_logs < kLogCap)
        {
            ++g_logs;
            if (best >= 0)
                BPVR_LOG("view steer: %s has the view (priority %d, %s, %s)%s", kNames[best], bestPri,
                         g_slots[best].req.kind == kTurnTo ? "turn to a yaw" : "follows the game camera's turn", g_slots[best].req.why,
                         g_lastWinner >= 0 ? " -- over / after the last caller" : "");
            else
                BPVR_LOG("view steer: nobody has the view (%s ended / lapsed)", Name(g_lastWinner));
        }
        g_lastWinner = best;
    }
    if (waiting != g_lastWaitingMask)
    {
        if (waiting && best >= 0 && g_logs < kLogCap)
        {
            ++g_logs;
            for (int i = 0; i < kCallerCount; ++i)
                if (waiting & (1u << i))
                    BPVR_LOG("view steer: %s waits -- %s has the view (priority %d vs %d)", kNames[i], kNames[best], bestPri,
                             std::clamp(settings::kViewSteerPriority[i], 0, 10));
        }
        g_lastWaitingMask = waiting;
    }
    if (best < 0)
    {
        snprintf(settings::gViewSteerNote, sizeof(settings::gViewSteerNote), "%s", settings::kViewSteer ? "nobody now" : "off");
        return false;
    }
    snprintf(settings::gViewSteerNote, sizeof(settings::gViewSteerNote), "now: %s%s", kNames[best], waiting ? " (others waiting)" : "");
    if (w)
    {
        w->caller = best;
        w->req = g_slots[best].req;
        w->since = g_slots[best].since;
        w->waiting = 0;
        for (int i = 0; i < kCallerCount; ++i)
            if (waiting & (1u << i))
                ++w->waiting;
    }
    return true;
}

} // namespace bpvr::viewsteer
