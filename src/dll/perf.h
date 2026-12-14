#pragma once
// FRAME TIMING (2026-12-14, user: AER "frame to frame it felt very choppy compared to how it used to be"; SteamVR showed 2-3 ms
// -- it only sees our worker's resubmits, never the game's own frame). Header only. Every 5 s while stereo runs (hooks.cpp
// HookedPresent): the game's frame interval (average, max, spread, frames over 1.5x the average), how long the real Present
// blocked (long = waiting on the GPU), the mod's own time per frame in its main per-frame work, and how many headset frames
// each new image stayed up (vr_runtime.cpp worker: 1 / 2 / 3 / 4 / 5+). Setting: kLogFrameTiming (Technical > Diagnostics).
#include <windows.h>

#include <atomic>

namespace perf
{
enum Bucket
{
    kPresentWork,  // the mod's work in Present (HUD per eye, SMAA / sharpen, optic windows, publishing the eyes)
    kView,         // stereo.cpp UpdateEyesLocked: the eyes' views
    kHeadPoint,    // game.cpp PlayerHeadPoint: the pose read, mesh hide, IK targets, grips
    kPoseEdits,    // game.cpp ApplyPoseEdits: the pose edits (head bone IK, arms, gun)
    kBucketCount
};
inline const char* const kBucketNames[kBucketCount] = {"present-side", "views", "pose read + IK", "pose edits"};

inline long long Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline double ToMs(long long ticks)
{
    static const double perTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / static_cast<double>(f.QuadPart);
    }();
    return static_cast<double>(ticks) * perTick;
}

inline std::atomic<long long> g_ticks[kBucketCount] = {};
inline std::atomic<int> g_held[6] = {}; // how many headset frames each new image stayed up: [1]..[4], [5] = 5 or more

struct Scope
{
    Bucket bucket;
    long long start;
    explicit Scope(Bucket b) : bucket(b), start(Now()) {}
    ~Scope() { g_ticks[bucket].fetch_add(Now() - start, std::memory_order_relaxed); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

// The worker (vr_runtime.cpp): a new image was taken after the previous one stayed up for `vsyncs` headset frames.
inline void NoteHeld(int vsyncs)
{
    if (vsyncs >= 1)
        g_held[vsyncs >= 5 ? 5 : vsyncs].fetch_add(1, std::memory_order_relaxed);
}
} // namespace perf
