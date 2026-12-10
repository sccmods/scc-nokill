// ConvictionNoKill - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe retail 1.04
// and the Ubisoft Connect 2015 build; addresses in the comments below are retail).
//
// Deniable Ops Hunter and Infiltration without having to kill anyone:
//   * While you stay undetected in an area, its exit gate opens even though enemies are still alive.
//   * If you get detected in Hunter (the alarm that calls in reinforcements), the area falls back to the
//     vanilla rule: every enemy, reinforcements included, must die before the gate opens.
//     Infiltration keeps its own rule: detection fails the mission.
//   * When you go through the gate into the next area with guards still alive, those guards are killed
//     (the same "Kill" the level scripts use: no killer, no reaction), the area counts as cleared through
//     the game's own code path, the next area's guards spawn as usual, and the game's no-backtrack gates
//     stop you going back.
//   * The final area (no gate leads further) is vanilla: clear it to win.
//   * Some areas are split in parts by one spawner (a multi-part spawner): the next part's doors and
//     scripts wait for the spawner's "part finished" event, which the game only raises once every guard
//     of the part is dead. While undetected, the mod raises it at once, so those doors open. When the
//     next part starts, the guards left behind are removed (RemovePreviousGuards), as at a gate.
//   * Optionally (HideEnemyCountUnlessRequired), the HUD's enemies-remaining panel is only shown where
//     kills are required: the final area, or a Hunter area you were detected in.
//
// How the game works (see notes\hunter-infiltration.md for the full write-up):
//   AEHunterMatchManager / AEPureStealthMatchManager (global at [0x141E8FC]):
//     +0x450 int   enemies remaining in the current black box (area)
//     +0x398 bit0  match ended
//     vfunc +0x504 CanOpenGates()        0x553772: remaining <= 0 && !ended
//     vfunc +0x508 OnGateSwitched(gate)   Hunter 0x553852 / PS 0x553C13 -> black box transition
//     vfunc +0x4E8 SetRemaining(n, bool)  0x553724: 0 reached -> vfunc +0x58C (area cleared) or +0x598
//     vfunc +0xA4  Tick(dt, type)         0x5536AD
//   AECoopGateBBLVolume::IsLocked (0x55DE64) asks CanOpenGates after its own no-backtrack / scripted locks.
//   The area's spawner = 0x550EA7(mm, blackBoxId) (the object the transition enables / disables):
//     +0x38C flags (bit0 enabled, bit1 detection reinforcements triggered), +0x430/+0x434 TArray of live
//     pawns, +0x444 pending wave size. Alarm flag: [0x5817C7() + 0x390] & 0x100000.
//   Pawn vfunc +0x5E0 Kill(killer, damageType, react, 0) (0x55558D) is what UESEQJobKill calls.
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::CheckBytes;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR)
// ---------------------------------------------------------------------------------------------
// scc::VA(retail 1.04, Ubisoft Connect 2015): the running build's address, 0 on any other build.
const DWORD VT_HunterMM = scc::VA(0x00FF2E74, 0x00FF2EAC);
const DWORD VT_StealthMM = scc::VA(0x00FF3414, 0x00FF344C);

constexpr DWORD SLOT_Tick = 0xA4;
constexpr DWORD SLOT_CanOpenGates = 0x504;
constexpr DWORD SLOT_OnGateSwitched = 0x508;
constexpr DWORD SLOT_SetRemaining = 0x4E8;

const DWORD FN_Tick = scc::VA(0x005536AD, 0x00553DEA);
const DWORD FN_CanOpenGates = scc::VA(0x00553772, 0x00553EAF);
const DWORD FN_HunterGate = scc::VA(0x00553852, 0x00553F8F);
const DWORD FN_StealthGate = scc::VA(0x00553C13, 0x00554350);
const DWORD FN_SetRemaining = scc::VA(0x00553724, 0x00553E61);
const DWORD FN_CurrentBlackBox = scc::VA(0x00550A93, 0x005511D7);  // int __cdecl()
const DWORD FN_NextBlackBox = scc::VA(0x00550E31, 0x0055156E);     // HoldVolume* __thiscall(mm, int bb)  (-1 = current)
const DWORD FN_BlackBoxSpawner = scc::VA(0x00550EA7, 0x005515E4);  // Actor* __thiscall(mm, int bb)
const DWORD FN_LevelInfo = scc::VA(0x005817C7, 0x00581D3F);        // EchelonLevelInfo* __cdecl()
const DWORD FN_PawnKill = scc::VA(0x0055558D, 0x00555CB1);         // void __thiscall(pawn, killer, type, react, int)
const DWORD FN_SpawnerSetEnabled = scc::VA(0x006AFE7A, 0x006B011E);
const DWORD VT_MultiBBHunterSpawner = scc::VA(0x0104E71C, 0x0104E784);
const DWORD FN_MultiPartFinished = scc::VA(0x006B09FA, 0x006B0C9E);  // MultiBB vf+0x4DC: non-final part -> flag 0x1000 + event
const DWORD FN_MultiReset = scc::VA(0x006B09C1, 0x006B0C65);         // MultiBB vf+0x4E8: ResetECoopSpawner (after vf+0x4EC IsFinalBB)
const DWORD FN_ArrayRemove = scc::VA(0x00824DB6, 0x00547B5B);        // int __thiscall TArray::RemoveItem(array, const T*)
constexpr DWORD VSLOT_PartFinished = 0x4DC;
constexpr DWORD VSLOT_Reset = 0x4E8;
constexpr DWORD SP_State = 0x388;      // byte: 0 init (sets the wave and count), 5 wait, 1 initial spawn, 2-4 running
constexpr DWORD SP_Finished = 0x1000;  // SP_Flags: part / spawner finished event sent

constexpr DWORD MM_Remaining = 0x450;
constexpr DWORD MM_Flags = 0x398;
constexpr DWORD GATE_TargetSide = 0x3B0;
constexpr DWORD HOLD_BlackBoxId = 0x488;
constexpr DWORD LI_Flags = 0x390;
constexpr DWORD LI_Alarm = 0x100000;
constexpr DWORD SP_Flags = 0x38C;
constexpr DWORD SP_Pawns = 0x430;      // TArray<APawn*> {data, num, max}
constexpr DWORD SP_PendingWave = 0x444;
constexpr DWORD SP_IsFinalBB = 0x4E8;  // AECoopMultiBBHunterSpawner only
constexpr DWORD PAWN_Flags = 0xA58;    // bit 3: alive (the damage code ignores pawns without it)
constexpr DWORD VSLOT_SetEnabled = 0x490;
constexpr DWORD VSLOT_PawnKill = 0x5E0;

// FlashHudHunter: the Hunter / Infiltration HUD element ("HunterMod.HunterStatus" = enemies remaining).
const DWORD MM_Global = scc::VA(0x0141E8FC, 0x0141F9BC);
const DWORD VT_FlashHudHunter = scc::VA(0x011B70E4, 0x011B730C);
constexpr DWORD SLOT_HudUpdate = 0xD4;      // void __thiscall(hud, float dt)
constexpr DWORD SLOT_HudInvoke = 0x38;      // __cdecl(hud, result*, FString* path, const char* fmt, ...)
const DWORD FN_HudUpdate = scc::VA(0x00DB08E4, 0x00DB085A);
const DWORD FN_HudInvoke = scc::VA(0x008DF7FB, 0x008DFBF8);
const DWORD FN_StrCtor = scc::VA(0x0040C571, 0x0040C7B3);    // FString(const char*), __thiscall, ret 4
const DWORD FN_StrDtor1 = scc::VA(0x0040C431, 0x0040CB0B);   // ~FString (path, result+0x0C)
const DWORD FN_StrDtor2 = scc::VA(0x0040C412, 0x0040CAEC);   // ~FString (result+0x20)
const DWORD STR_DisplayStatus = scc::VA(0x011B731C, 0x011B7544);  // "_root.HunterDisplayStatus"
constexpr DWORD HUD_Ready = 0x28;           // update does nothing while 0
constexpr DWORD HUD_StatusShown = 0x70;     // HunterDisplayStatus(true) was sent
constexpr DWORD HUD_Count = 0x80;           // enemies remaining (copied from mm+0x450 each frame)
constexpr DWORD HUD_PrevCount = 0x84;       // last frame's; a difference sends HunterUpdateStatus
constexpr DWORD HUD_HideRequest = 0x78;     // vanilla hides the panel while set
constexpr DWORD HUD_ShowRequest = 0xB4;     // set on reset; the update then shows the panel

// hex = the retail 1.04 bytes; ubiHex = the Ubisoft Connect bytes where they differ (call targets and
// absolute addresses inside the instructions), null when they are the same.
struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
    const char* ubiHex = nullptr;
    const char* Hex() const { return ubiHex && scc::UbiLayout() ? ubiHex : hex; }
};

// "??" = wildcard.
const Sig kSigs[] = {
    {FN_Tick, "D9 44 24 04 56 FF 74 24 0C 8B F1 51 D9 1C 24 E8", "HunterMM::Tick"},
    {FN_CanOpenGates, "83 B9 50 04 00 00 00 7E 03 32 C0 C3 8A 81 98 03", "HunterMM::CanOpenGates"},
    {FN_HunterGate, "56 FF 74 24 08 8B F1 E8 95 D7 FF FF DD 86 D4 03", "HunterMM::OnGateSwitched"},
    {FN_StealthGate, "56 8B F1 8B 4C 24 08 E8 18 A2 00 00 FF B0 88 04", "PureStealthMM::OnGateSwitched",
     "56 8B F1 8B 4C 24 08 E8 A7 A1 00 00 FF B0 88 04"},
    {FN_SetRemaining, "33 D2 8D 81 50 04 00 00 39 10 56 0F 9F C2 8B F2", "HunterMM::SetRemaining"},
    {FN_CurrentBlackBox, "E8 CB 21 24 00 85 C0 74 0F E8 C2 21 24 00 8B 10", "GetCurrentBlackBox",
     "E8 F0 1C 24 00 85 C0 74 0F E8 E7 1C 24 00 8B 10"},
    {FN_NextBlackBox, "55 8B EC 51 51 83 7D 08 FF 53 56 8B F1 75 08 E8", "MM::GetNextBlackBox"},
    {FN_BlackBoxSpawner, "56 FF 74 24 08 8B F1 8B 8E 30 01 00 00 E8 9F 26", "MM::GetBlackBoxSpawner",
     "56 FF 74 24 08 8B F1 8B 8E 30 01 00 00 E8 D6 24"},
    {FN_LevelInfo, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "GetEchelonLevelInfo",
     "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3"},
    {FN_PawnKill, "55 8B EC 81 EC BC 00 00 00 83 3D FC 21 3A 01 00", "AEPawn::Kill",
     "55 8B EC 81 EC BC 00 00 00 83 3D B8 32 3A 01 00"},
    {FN_SpawnerSetEnabled, "8D 81 8C 03 00 00 8B 10 33 54 24 04 83 E2 01 31", "ECoopSpawner::SetEnabled"},
    // Field offsets, confirmed by the instructions that use them:
    {scc::VA(0x0055DE3E, 0x0055E50A), "8B 81 B0 03 00 00 C3", "gate+0x3B0 target hold volume"},
    {scc::VA(0x00551030, 0x0055176D), "FF B0 88 04 00 00", "hold volume+0x488 black box id"},
    {scc::VA(0x006AD528, 0x006AD7CC), "8B 8E 8C 03 00 00 F6 C1 02", "spawner+0x38C bit1 detection reinforcements"},
    {scc::VA(0x006AD537, 0x006AD7DB), "F7 80 90 03 00 00 00 00 10 00", "level info+0x390 alarm flag"},
    {scc::VA(0x006AF0F5, 0x006AF399), "8D 8E 30 04 00 00 E8", "spawner+0x430 live pawn array"},
    {scc::VA(0x004C23E3, 0x004C27E0), "F6 83 58 0A 00 00 08", "pawn+0xA58 alive bit"},
};

// Multi-part areas. A mismatch only disables this part.
const Sig kPartSigs[] = {
    {FN_MultiPartFinished, "F6 81 E8 04 00 00 01 74 05 E9 C7 CA FF FF 81 89 8C 03 00 00 00 10 00 00", "MultiBBSpawner::PartFinished"},
    {FN_MultiReset, "56 57 8B F9 8D B7 8C 03 00 00 83 26 FD E8", "MultiBBSpawner::Reset"},
    {FN_ArrayRemove, "53 56 8B F1 8B 5E 04 57 33 FF 85 DB 7E 20 8B 06", "TArray::RemoveItem"},
    {scc::VA(0x006ADFCC, 0x006AE270), "66 F7 86 8C 03 00 00 00 10 75 1C 39 9E 34 04 00 00 75 14 39 9E 90 03 00 00", "spawner finished when 0x1000 clear, no pawn, no pool"},
    {scc::VA(0x006B096C, 0x006B0C10), "80 BE 88 03 00 00 00", "spawner+0x388 state"},
};

// Only needed for HideEnemyCountUnlessRequired.
const Sig kHudSigs[] = {
    {FN_HudUpdate, "55 8B EC 83 EC 70 56 57 8B F1 33 FF 39 7E 28 0F", "FlashHudHunter::Update (hud+0x28 ready)"},
    {scc::VA(0x00DB08F9, 0x00DB086F), "39 BE B4 00 00 00 74 4A 39 7E 70 75 45 68 1C 73", "hud+0xB4 show request, +0x70 shown",
     "39 BE B4 00 00 00 74 4A 39 7E 70 75 45 68 44 75"},
    {scc::VA(0x00DB0B26, 0x00DB0A9C), "39 7E 78 74 4C 39 7E 70 74 47 68 1C 73 1B 01", "hud+0x78 hide, +0x70 shown",
     "39 7E 78 74 4C 39 7E 70 74 47 68 44 75 1B 01"},
    {scc::VA(0x00DB094B, 0x00DB08C1), "8B 86 80 00 00 00 3B 86 84 00 00 00", "hud+0x80 count vs +0x84 previous"},
    {FN_HudInvoke, "55 8B EC 83 EC 34 56 8B 75 0C 8B CE E8", "FlashHud::Invoke"},
    {FN_StrCtor, "33 C0 56 8B F1 57 8B 7C 24 0C 89 46 04 89 46 08", "FString(const char*)"},
    {FN_StrDtor1, "56 8B F1 33 C0 39 46 08 89 46 04 74 0A 6A 01 89", "~FString (1)"},
    {FN_StrDtor2, "56 8B F1 33 C0 39 46 08 89 46 04 74 0A 6A 02 89", "~FString (2)"},
    {STR_DisplayStatus, "5F 72 6F 6F 74 2E 48 75 6E 74 65 72 44 69 73 70 6C 61 79 53 74 61 74 75 73 00", "string _root.HunterDisplayStatus"},
};

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
struct Config {
    bool hunter = true;
    bool infiltration = true;
    bool removeGuards = true;
    bool hideEnemyCount = true;
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

void LoadConfig() {
    char ini[MAX_PATH];
    snprintf(ini, sizeof(ini), "%s\\ConvictionNoKill.ini", g_dir);
    g_cfg.hunter = GetPrivateProfileIntA("MAIN", "Hunter", 1, ini) != 0;
    g_cfg.infiltration = GetPrivateProfileIntA("MAIN", "Infiltration", 1, ini) != 0;
    g_cfg.removeGuards = GetPrivateProfileIntA("MAIN", "RemovePreviousGuards", 1, ini) != 0;
    g_cfg.hideEnemyCount = GetPrivateProfileIntA("MAIN", "HideEnemyCountUnlessRequired", 1, ini) != 0;
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", 1, ini) != 0;
}

// ---------------------------------------------------------------------------------------------
// Game calls (__thiscall called through __fastcall with a dummy edx)
// ---------------------------------------------------------------------------------------------
using TickFn = int(__fastcall*)(BYTE* mm, void*, float dt, int type);
using CanOpenFn = bool(__fastcall*)(BYTE* mm, void*);
using GateFn = void(__fastcall*)(BYTE* mm, void*, BYTE* gate);
using SetRemainingFn = void(__fastcall*)(BYTE* mm, void*, int n, int notify);
using CurrentBBFn = int(__cdecl*)();
using NextBBFn = BYTE*(__fastcall*)(BYTE* mm, void*, int bb);
using BBSpawnerFn = BYTE*(__fastcall*)(BYTE* mm, void*, int bb);
using LevelInfoFn = BYTE*(__cdecl*)();
using KillFn = void(__fastcall*)(BYTE* pawn, void*, void* killer, int type, int react, int unk);
using SpawnerFn = void(__fastcall*)(BYTE* sp, void*);
using ArrayRemoveFn = int(__fastcall*)(void* array, void*, BYTE* const* item);

// Originals, per mode (index 0 = Hunter, 1 = Infiltration).
GateFn g_origGate[2];

inline int& I32(BYTE* p, DWORD off) { return *reinterpret_cast<int*>(p + off); }
inline DWORD& U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline DWORD VtSlot(BYTE* obj, DWORD slot) { return *reinterpret_cast<DWORD*>(*reinterpret_cast<DWORD*>(obj) + slot); }

int ModeOf(BYTE* mm) {
    DWORD vt = *reinterpret_cast<DWORD*>(mm);
    if (vt == VT_HunterMM) return 0;
    if (vt == VT_StealthMM) return 1;
    return -1;
}

bool ModeEnabled(int mode) { return mode == 0 ? g_cfg.hunter : mode == 1 ? g_cfg.infiltration : false; }
const char* ModeName(int mode) { return mode == 0 ? "Hunter" : "Infiltration"; }

int CurrentBB() { return reinterpret_cast<CurrentBBFn>(FN_CurrentBlackBox)(); }

bool IsFinalBB(BYTE* mm) { return reinterpret_cast<NextBBFn>(FN_NextBlackBox)(mm, nullptr, -1) == nullptr; }

// The spawner the game enables for this black box in the current mode, or null if it isn't one.
BYTE* SpawnerOf(BYTE* mm, int bb) {
    if (bb < 0) return nullptr;
    BYTE* sp = reinterpret_cast<BBSpawnerFn>(FN_BlackBoxSpawner)(mm, nullptr, bb);
    if (!sp || VtSlot(sp, VSLOT_SetEnabled) != FN_SpawnerSetEnabled) return nullptr;
    return sp;
}

bool AlarmRaised(BYTE* mm, int bb) {
    BYTE* li = reinterpret_cast<LevelInfoFn>(FN_LevelInfo)();
    if (li && (U32(li, LI_Flags) & LI_Alarm)) return true;
    BYTE* sp = SpawnerOf(mm, bb);
    return sp && (U32(sp, SP_Flags) & 2);  // detection reinforcements already sent
}

// ---------------------------------------------------------------------------------------------
// Per-area state (the game thread is the only caller)
// ---------------------------------------------------------------------------------------------
// The area is identified by match manager, black box, LevelInfo and the level's TimeSeconds: a restart,
// map load or checkpoint load can reuse the same addresses and black box id, but its level time starts
// again from an earlier value, so `detected` from the earlier run is dropped.
struct AreaState {
    BYTE* mm = nullptr;
    int bb = -2;
    BYTE* level = nullptr;
    float time = 0.0f;
    bool detected = false;
    bool loggedOpen = false;
    BYTE* partOpened = nullptr;  // multi-part spawner whose part the mod finished early
    BYTE* leftSp = nullptr;      // guards of a previous part, out of leftSp's list, killed at the area's gate
    int nLeft = 0;
    BYTE* left[64];
};
AreaState g_area;

constexpr DWORD ELI_LevelInfo = 0x130;   // EchelonLevelInfo (0x5817C7) -> LevelInfo
constexpr DWORD LI_TimeSeconds = 0x688;  // float, the level's game time

void Refresh(BYTE* mm) {
    int bb = CurrentBB();
    BYTE* eli = reinterpret_cast<LevelInfoFn>(FN_LevelInfo)();
    BYTE* level = eli ? *reinterpret_cast<BYTE**>(eli + ELI_LevelInfo) : nullptr;
    float time = level ? *reinterpret_cast<float*>(level + LI_TimeSeconds) : 0.0f;
    bool rewound = level == g_area.level && time < g_area.time;
    g_area.time = time;
    if (mm != g_area.mm || bb != g_area.bb || level != g_area.level || rewound) {
        if (rewound && mm == g_area.mm && bb == g_area.bb) Log("Level time went back (restart or checkpoint load)");
        g_area = AreaState{};
        g_area.mm = mm;
        g_area.bb = bb;
        g_area.level = level;
        g_area.time = time;
        Log("%s: area %d active, %d enemies%s", ModeName(ModeOf(mm)), bb, I32(mm, MM_Remaining),
            IsFinalBB(mm) ? " (final area: clear it to win)" : "");
    }
    if (!g_area.detected && AlarmRaised(mm, bb)) {
        g_area.detected = true;
        Log("Detected in area %d: its gate now needs every enemy dead (%d left)", bb, I32(mm, MM_Remaining));
    }
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
bool g_partHooked = false;
void Parts(BYTE* mm);

// Detection is tracked in both modes even while one is switched off, so turning it on mid-area
// still knows the area was detected.
int __fastcall Hook_Tick(BYTE* mm, void* edx, float dt, int type) {
    int r = reinterpret_cast<TickFn>(FN_Tick)(mm, edx, dt, type);
    if (ModeOf(mm) >= 0) {
        __try {
            Refresh(mm);
            if (g_partHooked) Parts(mm);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return r;
}

bool __fastcall Hook_CanOpenGates(BYTE* mm, void* edx) {
    bool vanilla = reinterpret_cast<CanOpenFn>(FN_CanOpenGates)(mm, edx);
    if (vanilla || !ModeEnabled(ModeOf(mm))) return vanilla;
    __try {
        if (U32(mm, MM_Flags) & 1) return false;  // match over
        Refresh(mm);
        if (g_area.detected || IsFinalBB(mm)) return false;
        if (!g_area.loggedOpen) {
            g_area.loggedOpen = true;
            Log("Area %d: undetected, gate opened with %d enemies alive", g_area.bb, I32(mm, MM_Remaining));
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return vanilla;
    }
}

// Copies the spawner's live pawn list (it shrinks when a death is handled). Returns the count, -1 if unreadable.
int CopyPawns(BYTE* sp, BYTE** out, int max) {
    __try {
        BYTE** data = *reinterpret_cast<BYTE***>(sp + SP_Pawns);
        int n = I32(sp, SP_Pawns + 4);
        if (n > max) n = max;
        if (n < 0) n = 0;
        for (int i = 0; i < n; ++i) out[i] = data[i];
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// Kills living pawns the way UESEQJobKill does (no killer, no reaction). Returns how many.
int KillPawns(BYTE* const* pawns, int n) {
    int killed = 0;
    for (int i = 0; i < n; ++i) {
        BYTE* p = pawns[i];
        if (!p) continue;
        // The checks are inside the __try too: a stale pawn only skips that pawn.
        __try {
            if (VtSlot(p, VSLOT_PawnKill) != FN_PawnKill || !(U32(p, PAWN_Flags) & 8)) continue;
            reinterpret_cast<KillFn>(FN_PawnKill)(p, nullptr, nullptr, 2, 0, 0);
            ++killed;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Kill of pawn %p faulted", p);
        }
    }
    return killed;
}

// Kills the area's remaining guards and lets the game register the area as cleared.
void SkipArea(BYTE* mm, int bb) {
    BYTE* sp = SpawnerOf(mm, bb);
    int killed = 0;
    if (sp && g_cfg.removeGuards) {
        I32(sp, SP_PendingWave) = 0;  // no wave is owed for these deaths
        BYTE* pawns[256];
        int n = CopyPawns(sp, pawns, 256);
        if (n < 0) Log("Area %d: unreadable pawn list; guards left in place", bb);
        else killed = KillPawns(pawns, n);
    } else if (!sp) {
        Log("Area %d: no spawner found; guards left in place", bb);
    }

    // If the deaths have not counted down yet, finish the count the way the spawner would.
    int left = I32(mm, MM_Remaining);
    if (left > 0) {
        bool multiNonFinal = sp && *reinterpret_cast<DWORD*>(sp) == VT_MultiBBHunterSpawner &&
                             !(U32(sp, SP_IsFinalBB) & 1);
        reinterpret_cast<SetRemainingFn>(FN_SetRemaining)(mm, nullptr, 0, multiNonFinal ? 0 : 1);
    }
    Log("Area %d skipped: %d guards removed, counter %d -> %d", bb, killed, left, I32(mm, MM_Remaining));
}

// ---------------------------------------------------------------------------------------------
// Multi-part areas (one AECoopMultiBBHunterSpawner reused for several parts of a black box)
// ---------------------------------------------------------------------------------------------
// The spawner's check (0x6ADEB1) calls vf+0x4DC once no pawn is alive and no reinforcement is left. For a
// non-final part (spawner+0x4E8 bit0 clear) that is 0x6B09FA: flag 0x1000 + event
// ECOOPSPAWNER_FINISHED_MINI_BB, which the level script waits for to open the next part (e.g. doors), then
// ResetECoopSpawner (vf+0x4EC IsFinalBB, vf+0x4E8 reset 0x6B09C1) starts the next part. The reset keeps
// the live pawn list, and the next part's first wave is capped by max active minus live pawns (0x6AD807).

BYTE* MultiSpawnerOf(BYTE* mm, int bb) {
    BYTE* sp = SpawnerOf(mm, bb);
    return sp && *reinterpret_cast<DWORD*>(sp) == VT_MultiBBHunterSpawner ? sp : nullptr;
}

// Every MM tick: finish a non-final part early while undetected.
void Parts(BYTE* mm) {
    int mode = ModeOf(mm);
    if (!ModeEnabled(mode) || g_area.detected || (U32(mm, MM_Flags) & 1)) return;
    BYTE* sp = MultiSpawnerOf(mm, g_area.bb);
    if (!sp || (U32(sp, SP_IsFinalBB) & 1)) return;
    DWORD f = U32(sp, SP_Flags);
    BYTE st = *(sp + SP_State);
    if (!(f & 1) || (f & SP_Finished) || st < 2 || st > 4 || I32(sp, SP_Pawns + 4) <= 0) return;
    if (VtSlot(sp, VSLOT_PartFinished) != FN_MultiPartFinished) return;
    reinterpret_cast<SpawnerFn>(FN_MultiPartFinished)(sp, nullptr);
    g_area.partOpened = sp;
    Log("Area %d: undetected, part finished early with %d guards alive", g_area.bb, I32(sp, SP_Pawns + 4));
}

void OnPartReset(BYTE* sp) {
    BYTE* mm = *reinterpret_cast<BYTE**>(MM_Global);
    if (ModeOf(mm) < 0) return;
    Refresh(mm);  // before the reset clears the alarm
    if (MultiSpawnerOf(mm, g_area.bb) != sp) return;
    bool early = g_area.partOpened == sp;
    g_area.partOpened = nullptr;
    if (!early) {
        // Vanilla: the part was cleared, and the reset clears its detection; the next part starts fresh.
        if (g_area.detected) Log("Area %d: part cleared, next part starts undetected", g_area.bb);
        g_area.detected = false;
        return;
    }
    if (g_area.detected) {
        Log("Area %d: detected after the part was finished early; its guards stay", g_area.bb);
        return;
    }
    if (!ModeEnabled(ModeOf(mm)) || !g_cfg.removeGuards) return;
    BYTE* pawns[64];
    int n = CopyPawns(sp, pawns, 64);
    if (n <= 0) return;
    auto remove = reinterpret_cast<ArrayRemoveFn>(FN_ArrayRemove);
    g_area.leftSp = sp;
    int taken = 0;
    for (int i = 0; i < n && g_area.nLeft < 64; ++i) {
        // Out of the list, so the next part's wave is full size and they don't count; killed at the gate,
        // out of sight. Out of the list their deaths never reach the count.
        if (remove(sp + SP_Pawns, nullptr, &pawns[i]) > 0) {
            g_area.left[g_area.nLeft++] = pawns[i];
            ++taken;
        }
    }
    Log("Area %d: next part started, %d guards left behind (removed at the gate)", g_area.bb, taken);
}

// Kills the guards taken out of a previous part, skipping any address now back in the spawner's list
// (a freed pawn's memory reused by a new guard).
void KillLeftBehind(BYTE* mm) {
    int n = g_area.nLeft;
    g_area.nLeft = 0;
    if (!n) return;
    BYTE* live[256];
    int nl = g_area.leftSp == MultiSpawnerOf(mm, g_area.bb) ? CopyPawns(g_area.leftSp, live, 256) : 0;
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < nl; ++j)
            if (g_area.left[i] == live[j]) g_area.left[i] = nullptr;
    Log("Area %d: %d guards left behind in an earlier part removed", g_area.bb, KillPawns(g_area.left, n));
}

void __fastcall Hook_PartReset(BYTE* sp, void* edx) {
    __try {
        OnPartReset(sp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Part reset hook faulted");
    }
    reinterpret_cast<SpawnerFn>(FN_MultiReset)(sp, edx);
}

void OnGate(int mode, BYTE* mm, BYTE* gate) {
    if (!ModeEnabled(mode)) return;
    __try {
        int cur = CurrentBB();
        BYTE* side = *reinterpret_cast<BYTE**>(gate + GATE_TargetSide);
        int next = side ? I32(side, HOLD_BlackBoxId) : -1;
        if (next <= cur) return;  // backwards, or not a black box change
        if (g_area.mm == mm && g_area.bb == cur && g_cfg.removeGuards) KillLeftBehind(mm);
        if (I32(mm, MM_Remaining) <= 0) return;
        Log("Gate %p: area %d -> %d with %d enemies alive", gate, cur, next, I32(mm, MM_Remaining));
        SkipArea(mm, cur);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Gate hook faulted; continuing with the game's own handling");
    }
}

void __fastcall Hook_HunterGate(BYTE* mm, void* edx, BYTE* gate) {
    OnGate(0, mm, gate);
    g_origGate[0](mm, edx, gate);
}

void __fastcall Hook_StealthGate(BYTE* mm, void* edx, BYTE* gate) {
    OnGate(1, mm, gate);
    g_origGate[1](mm, edx, gate);
}

// ---------------------------------------------------------------------------------------------
// HUD: enemies-remaining panel only where kills are required
// ---------------------------------------------------------------------------------------------
// FlashHudHunter::Update (0xDB08E4) shows the panel with _root.HunterDisplayStatus(true) when
// hud+0xB4 (set on reset) is on and hud+0x70 (shown) is off, and hides it with (false) when hud+0x78 is on.
// Whenever the count changes (hud+0x80 != hud+0x84) it sends _root.HunterUpdateStatus("ENEMIES
// REMAINING n"), which brings the text up on its own.
// While the panel should be hidden, the hook:
//   * sends HunterDisplayStatus(false) when hiding starts and whenever the count changes,
//   * makes the update see no count change (hud+0x84 = hud+0x80), so HunterUpdateStatus is not sent,
//   * keeps hud+0xB4 off during the update, so the game does not show the panel.
// When the panel is allowed again, hud+0xB4 is back and hud+0x84 is made to differ, so the game's own
// update shows the panel and sends the current count.
using HudUpdateFn = void(__fastcall*)(BYTE* hud, void*, float dt);
using HudInvokeFn = void*(__cdecl*)(BYTE* hud, void* result, void* path, const char* fmt, ...);
using StrCtorFn = void*(__fastcall*)(void* str, void*, const char* s);
using StrDtorFn = void(__fastcall*)(void* str, void*);

bool g_hudHooked = false;
int g_hudLogged = -1;  // last logged state: 1 hidden, 0 shown

// Per HUD instance (split screen has more than one): whether the hook is currently hiding its panel.
struct HudState {
    BYTE* hud;
    bool hidden;
};
HudState g_huds[4];
int g_hudNext = 0;

HudState* StateOf(BYTE* hud) {
    for (HudState& s : g_huds)
        if (s.hud == hud) return &s;
    HudState* s = &g_huds[g_hudNext];
    g_hudNext = (g_hudNext + 1) % 4;
    *s = HudState{hud, false};
    return s;
}

void HudDisplayStatus(BYTE* hud, int show) {
    alignas(8) BYTE path[0x20] = {};
    alignas(8) BYTE result[0x40] = {};
    reinterpret_cast<StrCtorFn>(FN_StrCtor)(path, nullptr, reinterpret_cast<const char*>(STR_DisplayStatus));
    reinterpret_cast<HudInvokeFn>(FN_HudInvoke)(hud, result, path, "B", show);
    reinterpret_cast<StrDtorFn>(FN_StrDtor2)(result + 0x20, nullptr);
    reinterpret_cast<StrDtorFn>(FN_StrDtor1)(result + 0x0C, nullptr);
    reinterpret_cast<StrDtorFn>(FN_StrDtor1)(path, nullptr);
}

// True when killing is not needed to move on from the current area. Read-only: HideEnemyCount is a
// local setting, so the HUD must never change the area state the gate decision reads.
bool KillsOptional(BYTE* mm) {
    if (!mm || !ModeEnabled(ModeOf(mm))) return false;
    if (U32(mm, MM_Flags) & 1) return false;  // match over
    int bb = CurrentBB();
    bool same = g_area.mm == mm && g_area.bb == bb;
    if ((same && g_area.detected) || AlarmRaised(mm, bb)) return false;
    return !IsFinalBB(mm);
}

void __fastcall Hook_HudUpdate(BYTE* hud, void* edx, float dt) {
    auto orig = reinterpret_cast<HudUpdateFn>(FN_HudUpdate);
    bool hide = false;
    __try {
        hide = g_cfg.hideEnemyCount && I32(hud, HUD_Ready) != 0 && KillsOptional(*reinterpret_cast<BYTE**>(MM_Global));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hide = false;
    }
    if (g_hudLogged != (hide ? 1 : 0)) {
        g_hudLogged = hide ? 1 : 0;
        Log(hide ? "HUD: enemy count hidden (kills not required here)"
                 : "HUD: enemy count allowed (final area, detected, or mode not modified)");
    }
    HudState* st = StateOf(hud);
    if (!hide) {
        if (st->hidden) {
            st->hidden = false;
            I32(hud, HUD_PrevCount) = I32(hud, HUD_Count) + 1;  // resend the current count
        }
        orig(hud, edx, dt);
        return;
    }
    int req = I32(hud, HUD_ShowRequest);
    bool shown = I32(hud, HUD_StatusShown) != 0;
    if (!st->hidden || shown || I32(hud, HUD_Count) != I32(hud, HUD_PrevCount)) {
        __try {
            HudDisplayStatus(hud, 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("HUD hide faulted");
        }
        if (shown) {
            I32(hud, HUD_StatusShown) = 0;
            req = 1;  // bring it back once it is allowed
        }
    }
    st->hidden = true;
    I32(hud, HUD_PrevCount) = I32(hud, HUD_Count);  // no count change seen: no HunterUpdateStatus
    I32(hud, HUD_ShowRequest) = 0;
    orig(hud, edx, dt);
    // The game drops the request when it hides the panel itself (hud+0x78); do the same.
    if (req && !I32(hud, HUD_HideRequest)) I32(hud, HUD_ShowRequest) = 1;
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool PatchSlot(DWORD vt, DWORD slot, DWORD expected, void* repl) {
    if (!vt || !expected) return false;
    auto p = reinterpret_cast<DWORD*>(vt + slot);
    if (*p != expected) {
        Log("vtable %08lX+%lX holds %08lX, expected %08lX", vt, slot, *p, expected);
        return false;
    }
    DWORD old;
    if (!VirtualProtect(p, 4, PAGE_READWRITE, &old)) return false;
    *p = reinterpret_cast<DWORD>(repl);
    VirtualProtect(p, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 4);
    return true;
}

// Optional part: a mismatch here only disables the HUD change. Tried once (at start-up, or on the first
// ConvictionReload that turns HideEnemyCountUnlessRequired on); the hook checks the setting every frame.
bool g_hudTried = false;

void InstallHud() {
    if (g_hudTried) return;
    g_hudTried = true;
    for (const Sig& s : kHudSigs) {
        if (!CheckBytes(s.va, s.Hex())) {
            Log("Signature mismatch at %08lX (%s); HUD left unchanged", s.va, s.what);
            return;
        }
    }
    if (*reinterpret_cast<DWORD*>(VT_FlashHudHunter + SLOT_HudInvoke) != FN_HudInvoke) {
        Log("FlashHudHunter Invoke slot mismatch; HUD left unchanged");
        return;
    }
    g_hudHooked = PatchSlot(VT_FlashHudHunter, SLOT_HudUpdate, FN_HudUpdate, reinterpret_cast<void*>(&Hook_HudUpdate));
    Log(g_hudHooked ? "HUD hook installed" : "HUD hook failed");
}

// Optional part, tried once with the main hooks: a mismatch only leaves multi-part areas vanilla.
bool g_partTried = false;

void InstallParts() {
    if (g_partTried) return;
    g_partTried = true;
    if (!VT_MultiBBHunterSpawner) { Log("Multi-part spawner is unmapped; multi-part areas left unchanged"); return; }
    for (const Sig& s : kPartSigs) {
        if (!CheckBytes(s.va, s.Hex())) {
            Log("Signature mismatch at %08lX (%s); multi-part areas left unchanged", s.va, s.what);
            return;
        }
    }
    if (*reinterpret_cast<DWORD*>(VT_MultiBBHunterSpawner + VSLOT_PartFinished) != FN_MultiPartFinished) {
        Log("MultiBB spawner slot mismatch; multi-part areas left unchanged");
        return;
    }
    g_partHooked = PatchSlot(VT_MultiBBHunterSpawner, VSLOT_Reset, FN_MultiReset, reinterpret_cast<void*>(&Hook_PartReset));
    Log(g_partHooked ? "Multi-part hook installed" : "Multi-part hook failed");
}

struct Slot { DWORD vt, slot, expected; void* repl; };
const Slot kSlots[] = {
    {VT_HunterMM, SLOT_Tick, FN_Tick, reinterpret_cast<void*>(&Hook_Tick)},
    {VT_HunterMM, SLOT_CanOpenGates, FN_CanOpenGates, reinterpret_cast<void*>(&Hook_CanOpenGates)},
    {VT_HunterMM, SLOT_OnGateSwitched, FN_HunterGate, reinterpret_cast<void*>(&Hook_HunterGate)},
    {VT_StealthMM, SLOT_Tick, FN_Tick, reinterpret_cast<void*>(&Hook_Tick)},
    {VT_StealthMM, SLOT_CanOpenGates, FN_CanOpenGates, reinterpret_cast<void*>(&Hook_CanOpenGates)},
    {VT_StealthMM, SLOT_OnGateSwitched, FN_StealthGate, reinterpret_cast<void*>(&Hook_StealthGate)},
};

// Signature / slot checks, done once (the first time a mode is enabled).
int g_verified = -1;  // -1 not checked, 0 mismatch, 1 ok

bool Verify() {
    if (g_verified >= 0) return g_verified == 1;
    g_verified = 0;
    if (scc::GameBuild() == scc::BUILD_UNKNOWN) {
        Log("Not available on this Conviction_game.exe build (%s); disabled", scc::BuildName(scc::GameBuild()));
        return false;
    }
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    bool ok = true;
    if (!VT_HunterMM || !VT_StealthMM) {
        Log("Match manager vtable is unmapped on this build; not installed");
        return false;
    }
    for (const Sig& s : kSigs) {
        if (!CheckBytes(s.va, s.Hex())) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    for (const Slot& s : kSlots) {
        DWORD cur = *reinterpret_cast<DWORD*>(s.vt + s.slot);
        if (cur != s.expected) {
            Log("vtable %08lX+%lX holds %08lX, expected %08lX", s.vt, s.slot, cur, s.expected);
            ok = false;
        }
    }
    if (*reinterpret_cast<DWORD*>(VT_HunterMM + SLOT_SetRemaining) != FN_SetRemaining ||
        *reinterpret_cast<DWORD*>(VT_StealthMM + SLOT_SetRemaining) != FN_SetRemaining) {
        Log("SetRemaining vtable slot mismatch");
        ok = false;
    }
    if (ok) g_verified = 1;
    return ok;
}

bool g_modePatched[2];  // per mode (0 Hunter, 1 Infiltration): its vtable slots point to the hooks
bool g_tickPatched[2];  // per mode: its Tick slot (patched for both modes, so detection is always tracked)

// Patches the slots of every enabled mode that is not patched yet (the hooks check the mode setting
// themselves, so a mode switched off later is simply passed through), and both modes' Tick. Safe to
// call again.
bool Install() {
    if (!Verify()) return false;
    g_origGate[0] = reinterpret_cast<GateFn>(FN_HunterGate);
    g_origGate[1] = reinterpret_cast<GateFn>(FN_StealthGate);
    for (int mode = 0; mode < 2; ++mode) {
        for (const Slot& s : kSlots) {
            if ((s.vt == VT_HunterMM ? 0 : 1) != mode) continue;
            bool tick = s.slot == SLOT_Tick;
            if (tick ? g_tickPatched[mode] : (g_modePatched[mode] || !ModeEnabled(mode))) continue;
            if (!PatchSlot(s.vt, s.slot, s.expected, s.repl)) return false;
            if (tick) g_tickPatched[mode] = true;
        }
        if (ModeEnabled(mode)) g_modePatched[mode] = true;
    }
    InstallParts();
    if (g_cfg.hideEnemyCount) InstallHud();
    return true;
}

void LogSettings(const char* what) {
    Log("%s: Hunter=%d Infiltration=%d RemovePreviousGuards=%d HideEnemyCountUnlessRequired=%d", what,
        g_cfg.hunter, g_cfg.infiltration, g_cfg.removeGuards, g_cfg.hideEnemyCount);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    if (!IsGameProcess()) return TRUE;

    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) {
        g_log = OpenLog(g_dir, "ConvictionNoKill");
    }
    LogSettings("ConvictionNoKill loaded");
    Log("Game build: %s", scc::BuildName(scc::GameBuild()));
    if (!g_cfg.hunter && !g_cfg.infiltration) return TRUE;
    if (Install())
        Log("Hooks installed");
    else
        Log("Unsupported game build; nothing was changed");
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// Log is start-up only (the log file is opened at load).
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not loaded into the game
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    LogSettings("Settings reloaded (Conviction.Sync)");
    if ((g_cfg.hunter || g_cfg.infiltration) && !Install()) Log("Unsupported game build; nothing was changed");
    return 1;
}
