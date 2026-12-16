#pragma once
// VIEW STEER (2026-12-16, user: "This should be a reusable mechanic that we can toggle, to allow other things to steer our view
// while active, so they all request a single place and we can control callers and overlap"). One place for every system that
// wants to turn the player's view (our yaw W, stereo.cpp CAMERA STEER) while it is active -- the game's hold-Y focus first.
//
// A caller REQUESTS while it wants the view (any thread, every frame; a request lapses 250 ms after its last Set, so a caller
// that stops calling can't hold the view), and CLEARS when done. stereo.cpp (UpdateEyesLocked, under the stereo lock) asks Pick()
// once a frame for the WINNER: the highest-priority request among the enabled callers (the master toggle and each caller's own;
// equal priorities: the earlier request keeps it). Only the winner turns the view; the others wait (logged once per overlap).
//
// What a request does (Kind):
//   kFollowGameCamera -- the game camera's yaw CHANGES go into W (a delta: the headset is never counted twice). Cuts over 45 deg
//                        in a frame are not taken (a teleport's are), the rate is capped (the excess carried, up to 45 deg).
//   kTurnTo           -- W turns toward targetYaw (world, radians) at rateDegPerSec; done when within 1 deg (the caller clears).
// Steering by the player's right stick pauses while a request wins (the stick reaches the game as itself).
#include <cstdint>

namespace bpvr::viewsteer {

enum Caller : int
{
    kFocus = 0, // the game's hold-Y focus (game.cpp focuswatch)
    kCallerCount
};

enum Kind : int
{
    kFollowGameCamera = 0,
    kTurnTo = 1,
};

struct Request
{
    int kind = kFollowGameCamera;
    float targetYaw = 0.0f;       // (kTurnTo) world yaw, radians
    float rateDegPerSec = 360.0f; // kFollowGameCamera: the cap; kTurnTo: the turn rate
    float maxSeconds = 10.0f;     // one hold ends after this (0 = no limit) until the caller clears and requests again
    const char* why = "";         // (a static string: logged)
};

// Any thread.
void Set(int caller, const Request& r);
void Clear(int caller);
const char* Name(int caller);
bool Enabled(int caller); // the master toggle and the caller's own

struct Winner
{
    int caller = -1;
    Request req;
    unsigned long long since = 0; // when this caller's current request began
    int waiting = 0;              // other fresh, enabled requests this frame (overlap)
};
// stereo.cpp, once a frame: false when no enabled, fresh request.
bool Pick(Winner* w);

} // namespace bpvr::viewsteer
