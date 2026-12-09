// Mission retry and skip for the port.
//
// San Andreas has no mission checkpoints, so a retry restarts the mission from
// where it was triggered: the player is put back on the mission's marker and the
// main script's own trigger launches the mission again. The marker position is
// taken when the mission's intro turns the player's controls off, which is the
// last moment the player is still standing on it. Missions that launch without
// that intro fall back to the player's position at launch, which is the marker.
//
// The skip uses the debug branch Rockstar left in every mission script:
// `IF IS_PS2_KEYBOARD_KEY_PRESSED PS2_KEY_S` jumps to `mission_*_passed`. The
// mobile build has the same branch behind its "complete current mission" cheat.
// While a skip is armed, IS_PS2_KEYBOARD_KEY_PRESSED and ..._JUST_PRESSED report
// the S key (virtual-key code 0x53) for the mission script, so the mission takes
// its own pass path, with its own rewards and cleanup.
//
// The Android UI is GameActivity's dialog: this file only reports a failure and
// receives the player's choice (PortMissionRetry / PortMissionSkip).

#include "Core/World.h"
#include "Core/player.h"
#include "Core/Timer.h"
#include "Core/Camera.h"
#include "Core/dma.h"
#include "Control/gamelogic.h"
#include "Control/script.h"
#include "Peds/Ped.h"
#include "Peds/PlayerPed.h"
#include "Vehicles/Vehicle.h"

#include <stdio.h>
#include <string.h>

#if defined(__ANDROID__)
#include <SDL_system.h>
#endif

// PS2_KEY_S in the scripts is the Windows virtual-key code for S
#define MISSION_SKIP_KEY 0x53
// GTA V's "skip after failing" count
#define MISSION_SKIP_FAILURES 3
// the marker is remembered this long after the player's controls were turned off
#define MISSION_MARKER_LIFETIME 15000
// a skip that no mission script takes is dropped after this long
#define MISSION_SKIP_LIFETIME 180000
// a retry/skip request that no mission launch follows is dropped after this long
#define MISSION_REQUEST_LIFETIME 30000
// the failure dialog waits this long, so it does not cover the mission's own fade and message
#define MISSION_PROMPT_DELAY 2500
// ...and is dropped if the player is still in a fade, a menu or a load when it comes due
#define MISSION_PROMPT_LIFETIME 90000

// SDLActivity's COMMAND_USER is 0x8000; the pad uses +1
#define PORT_MESSAGE_MISSION_PROMPT 0x8002

// GameActivity's buttons arrive on the UI thread, so they only set a request
// bit; the game thread acts on it in PortMissionTick, next to the state it
// changes.
enum
{
    MISSION_REQUEST_RETRY = 1,
    MISSION_REQUEST_SKIP = 2,
    MISSION_REQUEST_DISMISS = 4
};

namespace
{
struct MissionState
{
    bool running;
    bool hasStart;
    bool startInVehicle;
    bool passed;
    Int32 index;
    UInt32 launchTime;
    UInt32 lastPassTime;
    CVector startPos;
    float startHeading;

    bool hasMarker;
    bool markerInVehicle;
    UInt32 markerTime;
    CVector markerPos;
    float markerHeading;

    bool hasLaunch;
    UInt32 launchRecordTime;
    CVector launchPos;
    float launchHeading;
    bool launchInVehicle;

    int failures[NUM_MULTI_SCRIPTS];

    bool retryPending;
    UInt32 retryTime;
    bool skipPending;
    UInt32 skipPendingTime;
    bool skipActive;
    UInt32 skipArmedTime;
    Int32 skipIndex;

    bool promptPending;
    UInt32 promptEligibleTime;
    UInt32 promptExpireTime;
    bool promptVisible;
    int promptFailures;
    bool promptSkipAvailable;

    MissionState()
        : running(false), hasStart(false), startInVehicle(false), passed(false), index(-1), launchTime(0),
          lastPassTime(0), startPos(0.0f, 0.0f, 0.0f), startHeading(0.0f), hasMarker(false), markerInVehicle(false),
          markerTime(0), markerPos(0.0f, 0.0f, 0.0f), markerHeading(0.0f), hasLaunch(false), launchRecordTime(0),
          launchPos(0.0f, 0.0f, 0.0f), launchHeading(0.0f), launchInVehicle(false), retryPending(false), retryTime(0),
          skipPending(false), skipPendingTime(0), skipActive(false), skipArmedTime(0), skipIndex(-1),
          promptPending(false), promptEligibleTime(0), promptExpireTime(0), promptVisible(false), promptFailures(0),
          promptSkipAvailable(false)
    {
        memset(failures, 0, sizeof(failures));
    }
};

MissionState s_state;

// written by GameActivity's UI thread, read and cleared by the game thread
int s_request = 0;

void SendPrompt(int value)
{
#if defined(__ANDROID__)
    SDL_AndroidSendMessage(PORT_MESSAGE_MISSION_PROMPT, value);
#else
    (void)value;
#endif
}

CPlayerPed *PlayerPed()
{
    CPlayerInfo &player = CWorld::Players[CWorld::PlayerInFocus];
    return player.pPed;
}

// The marker, not the player's position at launch: the intro GOSUB starts
// walking the player away before LOAD_AND_LAUNCH_MISSION runs.
void RememberMarker()
{
    CPlayerPed *ped = PlayerPed();
    if (!ped || CTheScripts::bAlreadyRunningAMissionScript)
        return;

    if (ped->m_nPedFlags.bInVehicle && ped->m_pMyVehicle)
    {
        s_state.markerPos = ped->m_pMyVehicle->GetPosition();
        s_state.markerHeading = ped->m_pMyVehicle->GetHeading();
        s_state.markerInVehicle = true;
    }
    else
    {
        s_state.markerPos = ped->GetPosition();
        s_state.markerHeading = ped->GetHeading();
        s_state.markerInVehicle = false;
    }
    s_state.markerTime = CTimer::GetTimeInMilliseconds();
    s_state.hasMarker = true;
}

// A marker for an on-foot mission is not triggered while the player sits in a
// car, so a retry puts the player back on foot. The game's own script warp does
// the same by teleporting the ped, which only works once the ped has left the
// vehicle.
void WarpOutOfVehicle(CPlayerPed *ped)
{
    CVehicle *vehicle;

    if (!ped->m_nPedFlags.bInVehicle || !ped->m_pMyVehicle)
        return;

    vehicle = ped->m_pMyVehicle;

    if (vehicle->pDriver == ped)
    {
        TIDYREF(vehicle->pDriver, (CEntity **)&vehicle->pDriver);
        vehicle->pDriver = NULL;

        if (vehicle->GetStatus() != STATUS_WRECKED)
            vehicle->SetStatus(STATUS_ABANDONED);
    }
    else
    {
        vehicle->RemovePassenger(ped);
    }

    ped->m_nPedFlags.bInVehicle = false;
    TIDYREF(ped->m_pMyVehicle, (CEntity **)&ped->m_pMyVehicle);
    ped->m_pMyVehicle = NULL;
}

void TeleportToStart()
{
    CPlayerPed *ped = PlayerPed();
    if (!ped || !s_state.hasStart)
        return;

    CVector pos = s_state.startPos;

    if (!s_state.startInVehicle)
        WarpOutOfVehicle(ped);

    if (ped->m_nPedFlags.bInVehicle && ped->m_pMyVehicle)
    {
        CVehicle *vehicle = ped->m_pMyVehicle;
        CTheScripts::ClearSpaceForMissionEntity(pos, vehicle);
        vehicle->Teleport(pos, false);
        vehicle->SetHeading(s_state.startHeading);
        vehicle->SetMoveSpeed(0.0f, 0.0f, 0.0f);
    }
    else
    {
        CTheScripts::ClearSpaceForMissionEntity(pos, ped);
        ped->Teleport(pos, false);
        ped->SetHeading(s_state.startHeading);
        ped->SetMoveSpeed(0.0f, 0.0f, 0.0f);
    }

    TheCamera.RestoreWithJumpCut();

    fprintf(stderr, "mission: retry at %.2f %.2f %.2f\n", pos.x, pos.y, pos.z);
}

void MissionStarted()
{
    CPlayerPed *ped = PlayerPed();
    s_state.running = true;
    s_state.passed = false;
    s_state.launchTime = CTimer::GetTimeInMilliseconds();
    s_state.lastPassTime = CTheScripts::LastMissionPassedTime;
    s_state.retryPending = false;

    if (ped)
    {
        if (s_state.hasMarker && s_state.launchTime - s_state.markerTime < MISSION_MARKER_LIFETIME)
        {
            s_state.startPos = s_state.markerPos;
            s_state.startHeading = s_state.markerHeading;
            s_state.startInVehicle = s_state.markerInVehicle;
        }
        else if (s_state.hasLaunch && s_state.launchTime - s_state.launchRecordTime < MISSION_MARKER_LIFETIME)
        {
            s_state.startPos = s_state.launchPos;
            s_state.startHeading = s_state.launchHeading;
            s_state.startInVehicle = s_state.launchInVehicle;
        }
        else
        {
            s_state.startPos = ped->GetPosition();
            s_state.startHeading = ped->GetHeading();
            s_state.startInVehicle = ped->m_nPedFlags.bInVehicle != 0;
        }
        s_state.hasStart = true;
    }

    if (s_state.skipPending)
    {
        if (s_state.index == s_state.skipIndex)
        {
            s_state.skipActive = true;
            s_state.skipArmedTime = CTimer::GetTimeInMilliseconds();
            fprintf(stderr, "mission: skip armed for %d\n", s_state.index);
        }
        s_state.skipPending = false;
    }

    if (s_state.promptVisible)
    {
        SendPrompt(0);
        s_state.promptVisible = false;
    }
    s_state.promptPending = false;
}

void MissionEnded()
{
    bool passed = s_state.passed || CTheScripts::LastMissionPassedTime != s_state.lastPassTime;
    s_state.running = false;

    if (s_state.skipActive)
    {
        // the mission took its own pass path, so it counts as completed even if
        // it did not register a pass time (a few missions do not)
        passed = true;
        fprintf(stderr, "mission: %d skipped\n", s_state.index);
    }

    if (passed)
    {
        if (s_state.index >= 0 && s_state.index < NUM_MULTI_SCRIPTS)
            s_state.failures[s_state.index] = 0;
        if (!s_state.skipActive)
            fprintf(stderr, "mission: %d passed\n", s_state.index);
    }
    else if (s_state.index == 1 || s_state.index == 2)
    {
        fprintf(stderr, "mission: %d ambiguous intro termination; retry prompt suppressed\n", s_state.index);
    }
    else if (s_state.index >= 0 && s_state.index < NUM_MULTI_SCRIPTS)
    {
        int failures = ++s_state.failures[s_state.index];
        s_state.promptPending = true;
        s_state.promptEligibleTime = CTimer::GetTimeInMilliseconds() + MISSION_PROMPT_DELAY;
        s_state.promptExpireTime = CTimer::GetTimeInMilliseconds() + MISSION_PROMPT_LIFETIME;
        s_state.promptFailures = failures;
        s_state.promptSkipAvailable = failures >= MISSION_SKIP_FAILURES;
        fprintf(stderr, "mission: %d failed (%d)\n", s_state.index, failures);
    }

    s_state.skipActive = false;
    s_state.skipPending = false;
    s_state.retryPending = false;
}

// The UI thread's button presses, acted on here so the game thread owns every
// field of s_state.
void HandleRequests()
{
    int request = __atomic_exchange_n(&s_request, 0, __ATOMIC_SEQ_CST);

    if (!request)
        return;


    if (request & MISSION_REQUEST_DISMISS)
    {
        s_state.promptVisible = false;
        SendPrompt(0);
    }

    if (!(request & (MISSION_REQUEST_RETRY | MISSION_REQUEST_SKIP)))
        return;

    if (!s_state.hasStart)
        return;

    if (request & MISSION_REQUEST_SKIP)
    {
        s_state.skipPending = true;
        s_state.skipPendingTime = CTimer::GetTimeInMilliseconds();
        s_state.skipIndex = s_state.index;
        fprintf(stderr, "mission: skip requested for %d\n", s_state.index);
    }
    else
    {
        fprintf(stderr, "mission: retry requested\n");
    }

    s_state.retryPending = true;
    s_state.retryTime = CTimer::GetTimeInMilliseconds();
    SendPrompt(0);
    s_state.promptVisible = false;
}

} // namespace

// The mission's intro turns the player's controls off while the player is still
// on the marker. Remember that position for a retry.
extern "C" void PortMissionNoteMarker(void)
{
    RememberMarker();
}

// COMMAND_REGISTER_MISSION_PASSED / COMMAND_REGISTER_ODDJOB_MISSION_PASSED: a
// dedicated pass signal, so the tick's pass/fail decision does not depend on
// LastMissionPassedTime, which the speech system can also touch.
extern "C" void PortMissionNotePassed(void)
{
    s_state.passed = true;
}

// COMMAND_LOAD_AND_LAUNCH_MISSION_INTERNAL: the mission script is about to be
// read, and the main script has already picked it. Take the player's position
// here, before the mission script's first frame can move them; the tick below
// sees the mission running and turns this into the retry's start point.
extern "C" void PortMissionRecordLaunch(int missionIndex)
{
    CPlayerPed *ped = PlayerPed();

    s_state.index = missionIndex;
    s_state.hasLaunch = false;

    if (ped)
    {
        if (ped->m_nPedFlags.bInVehicle && ped->m_pMyVehicle)
        {
            s_state.launchPos = ped->m_pMyVehicle->GetPosition();
            s_state.launchHeading = ped->m_pMyVehicle->GetHeading();
            s_state.launchInVehicle = true;
        }
        else
        {
            s_state.launchPos = ped->GetPosition();
            s_state.launchHeading = ped->GetHeading();
            s_state.launchInVehicle = false;
        }
        s_state.launchRecordTime = CTimer::GetTimeInMilliseconds();
        s_state.hasLaunch = true;
    }
}

// The game calls this once a frame, after the scripts and the game logic.
extern "C" void PortMissionTick(void)
{
    CPlayerPed *ped = PlayerPed();
    UInt32 now = CTimer::GetTimeInMilliseconds();
    bool running = CTheScripts::bAlreadyRunningAMissionScript != 0;

    HandleRequests();

    if (running && !s_state.running)
        MissionStarted();
    else if (!running && s_state.running)
        MissionEnded();

    if (s_state.skipActive && now - s_state.skipArmedTime > MISSION_SKIP_LIFETIME)
    {
        s_state.skipActive = false;
        fprintf(stderr, "mission: skip timed out\n");
    }

    if (s_state.skipPending && now - s_state.skipPendingTime > MISSION_REQUEST_LIFETIME)
    {
        s_state.skipPending = false;
        fprintf(stderr, "mission: skip request expired\n");
    }

    if (s_state.retryPending && now - s_state.retryTime > MISSION_REQUEST_LIFETIME)
    {
        s_state.retryPending = false;
        fprintf(stderr, "mission: retry request expired\n");
    }

    if (!ped)
        return;

    bool playing = CGameLogic::GameState == CGameLogic::GAMESTATE_PLAYING &&
                   CWorld::Players[CWorld::PlayerInFocus].PlayerState == CPlayerInfo::PLAYERSTATE_PLAYING;

    if (s_state.retryPending && !running && playing)
    {
        s_state.retryPending = false;
        TeleportToStart();
    }

    if (s_state.promptPending && !running && playing && now >= s_state.promptEligibleTime)
    {
        s_state.promptPending = false;

        if (now <= s_state.promptExpireTime)
        {
            SendPrompt((s_state.promptFailures << 1) | (s_state.promptSkipAvailable ? 1 : 0));
            s_state.promptVisible = true;
        }
        else
        {
            fprintf(stderr, "mission: failure prompt expired\n");
        }
    }
    else if (s_state.promptPending && now > s_state.promptExpireTime)
    {
        s_state.promptPending = false;
        fprintf(stderr, "mission: failure prompt expired\n");
    }
}

// The script's IS_PS2_KEYBOARD_KEY_PRESSED / ..._JUST_PRESSED. Only a mission
// script takes the debug pass branch, so only it sees the key.
extern "C" int PortMissionSkipKeyPressed(int key, int isMissionScript)
{
    return isMissionScript && s_state.skipActive && key == MISSION_SKIP_KEY;
}

// GameActivity's "Retry" button.
extern "C" void PortMissionRetry(void)
{
    __atomic_fetch_or(&s_request, MISSION_REQUEST_RETRY, __ATOMIC_SEQ_CST);
}

// GameActivity's "Skip mission" button: retry, then let the mission pass itself.
extern "C" void PortMissionSkip(void)
{
    __atomic_fetch_or(&s_request, MISSION_REQUEST_SKIP, __ATOMIC_SEQ_CST);
}

// GameActivity's dialog was closed without a choice ("Not now").
extern "C" void PortMissionDismissPrompt(void)
{
    __atomic_fetch_or(&s_request, MISSION_REQUEST_DISMISS, __ATOMIC_SEQ_CST);
}
