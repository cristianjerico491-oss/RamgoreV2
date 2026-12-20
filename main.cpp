#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 4.3, Kamu)

#define OFF_CALC_DAMAGER        0x00
#define OFF_CALC_WEAPON         0x0C
#define OFF_ENTITY_MATRIX       0x14
#define OFF_ENTITY_RWOBJ        0x18
#define OFF_ENTITY_TYPE         0x36
#define OFF_PHYS_SPEED          0x44
#define WEAPON_RAMMEDBYCAR      51
#define WEAPON_RUNOVERBYCAR     52

#define MODEL_SEVERED_HEAD      2908
#define MODEL_SEVERED_ARM       2906
#define MODEL_SEVERED_LEG       2907

ConfigEntry* cfgMinSpeedKmh     = nullptr;
ConfigEntry* cfgHitCooldownMs   = nullptr;
ConfigEntry* cfgChancePercent   = nullptr;
ConfigEntry* cfgBloodCount      = nullptr;
ConfigEntry* cfgSpawnLimbObjs   = nullptr;

struct CVector { float x, y, z; };
struct RwMatrix {
    CVector right; uint32_t flags;
    CVector up;    uint32_t pad1;
    CVector at;    uint32_t pad2;
    CVector pos;   uint32_t pad3;
};

struct GorePedEntry {
    void* ped;
    void* clump;
    uint8_t severedMask;
    uint32_t lastHitTimeMs;
};

struct FallingLimbObject {
    void* obj;
    CVector pos;
    CVector vel;
    bool onGround;
    uint32_t spawnTimeMs;
};

#define MAX_GORE_PEDS 64
#define MAX_LIMB_OBJS 32

GorePedEntry g_GorePeds[MAX_GORE_PEDS];
FallingLimbObject g_LimbObjects[MAX_LIMB_OBJS];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void (*AddBlood)(void* g_fx, CVector& pos, CVector& dir, int amount, float fArg) = nullptr;
void* (*GetAnimHierarchyFromSkinClump)(void* clump) = nullptr;
int (*RpHAnimIDGetIndex)(void* hierarchy, int boneTag) = nullptr;
RwMatrix* (*RpHAnimHierarchyGetMatrixArray)(void* hierarchy) = nullptr;
float (*FindGroundZForCoord)(float x, float y) = nullptr;
void* (*CObject_Create)(int modelId, bool bUnused) = nullptr;
void (*CWorld_Add)(void* entity) = nullptr;
void (*CWorld_Remove)(void* entity) = nullptr;
void (*CEntity_SetPosn)(void* entity, float x, float y, float z) = nullptr;
void (*CStreaming_RequestModel)(int modelId, int flags) = nullptr;
void (*CStreaming_LoadAllRequestedModels)(bool bPriority) = nullptr;
void* g_fx = nullptr;

uint32_t GetTimeMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((ts.tv_sec * 1000ULL) + (ts.tv_nsec / 1000000ULL));
}

inline void* GetPedClump(void* ped) {
    if (!ped) return nullptr;
    return *(void**)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
}

inline CVector GetEntityPos(void* entity) {
    uintptr_t matrix = *(uintptr_t*)((uintptr_t)entity + OFF_ENTITY_MATRIX);
    if (matrix) return *(CVector*)(matrix + 0x30);
    return *(CVector*)((uintptr_t)entity + 0x04);
}

void SpawnFallingSeveredObject(int chosenBit, const CVector& spawnPos, float vx, float vy) {
    if ((cfgSpawnLimbObjs && !cfgSpawnLimbObjs->GetBool()) || !CObject_Create || !CWorld_Add) return;

    int modelId = (chosenBit == 0) ? MODEL_SEVERED_HEAD : (2 >= chosenBit ? MODEL_SEVERED_ARM : MODEL_SEVERED_LEG);
    if (CStreaming_RequestModel && CStreaming_LoadAllRequestedModels) {
        CStreaming_RequestModel(modelId, 2);
        CStreaming_LoadAllRequestedModels(false);
    }

    void* obj = CObject_Create(modelId, false);
    if (!obj) return;
    if (CEntity_SetPosn) CEntity_SetPosn(obj, spawnPos.x, spawnPos.y, spawnPos.z);
    CWorld_Add(obj);

    uint32_t now = GetTimeMs();
    int slot = -1, oldestSlot = 0;
    uint32_t oldestTime = now;
    for (int i = 0; MAX_LIMB_OBJS > i; i++) {
        if (!g_LimbObjects[i].obj) { slot = i; break; }
        if (oldestTime > g_LimbObjects[i].spawnTimeMs) { oldestTime = g_LimbObjects[i].spawnTimeMs; oldestSlot = i; }
    }
    if (slot == -1) {
        slot = oldestSlot;
        if (g_LimbObjects[slot].obj && CWorld_Remove) CWorld_Remove(g_LimbObjects[slot].obj);
    }

    g_LimbObjects[slot] = { obj, spawnPos, { vx * 0.45f, vy * 0.45f, 0.14f }, false, now };
}

void CollapseBone(void* hierarchy, RwMatrix* matrices, int boneTag) {
    int idx = RpHAnimIDGetIndex(hierarchy, boneTag);
    if (idx >= 0) {
        matrices[idx].right = { 0.0f, 0.0f, 0.0f };
        matrices[idx].up    = { 0.0f, 0.0f, 0.0f };
        matrices[idx].at    = { 0.0f, 0.0f, 0.0f };
    }
}

void ApplySeveredToClump(void* clump, uint8_t mask) {
    if (!clump || !GetAnimHierarchyFromSkinClump || !RpHAnimIDGetIndex || !RpHAnimHierarchyGetMatrixArray) return;
    void* hierarchy = GetAnimHierarchyFromSkinClump(clump);
    if (!hierarchy) return;
    RwMatrix* matrices = RpHAnimHierarchyGetMatrixArray(hierarchy);
    if (!matrices) return;

    if (mask & 0x02) for (int b = 21; 26 >= b; b++) CollapseBone(hierarchy, matrices, b); // Lengan Kanan
    if (mask & 0x04) for (int b = 31; 36 >= b; b++) CollapseBone(hierarchy, matrices, b); // Lengan Kiri
    if (mask & 0x08) for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b); // Kaki Kanan
    if (mask & 0x10) for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b); // Kaki Kiri
}

bool TrySeverSingleLimb(void* ped, float vx, float vy) {
    void* clump = GetPedClump(ped);
    if (!clump) return false;

    uint32_t now = GetTimeMs();
    uint32_t cooldown = (uint32_t)(cfgHitCooldownMs ? cfgHitCooldownMs->GetInt() : 650);

    int slot = -1;
    for (int i = 0; MAX_GORE_PEDS > i; i++) {
        if (g_GorePeds[i].ped == ped) { slot = i; break; }
        if (slot == -1 && (!g_GorePeds[i].ped || !GetPedClump(g_GorePeds[i].ped))) {
            slot = i;
            g_GorePeds[i] = { nullptr, nullptr, 0, 0 };
        }
    }
    if (slot == -1) return false;
    if (g_GorePeds[slot].ped == ped && cooldown > (now - g_GorePeds[slot].lastHitTimeMs)) return false;

    uint8_t curMask = (g_GorePeds[slot].ped == ped) ? g_GorePeds[slot].severedMask : 0;
    if ((curMask & 0x1F) == 0x1F) return false;

    int avail[5], count = 0;
    for (int bit = 0; 5 > bit; bit++) if (!(curMask & (1 << bit))) avail[count++] = bit;
    if (count == 0) return false;

    int chosen = avail[rand() % count];
    g_GorePeds[slot] = { ped, clump, (uint8_t)(curMask | (1 << chosen)), now };

    if (chosen == 0 && RemoveBodyPart) RemoveBodyPart(ped, 3, 0);

    CVector bPos = GetEntityPos(ped);
    bPos.z += (chosen == 0) ? 0.72f : (2 >= chosen ? 0.42f : 0.15f);
    SpawnFallingSeveredObject(chosen, bPos, vx, vy);

    if (AddBlood && g_fx) {
        int bloodAmt = cfgBloodCount ? cfgBloodCount->GetInt() : 25;
        CVector dir = { vx * 0.65f, vy * 0.65f, 0.38f };
        AddBlood(g_fx, bPos, dir, bloodAmt, 1.0f);
    }

    return (chosen == 0 || chosen == 3 || chosen == 4);
}

// Hook RpClumpRender: mengunci potongan lengan & kaki tepat sebelum GPU menggambar mesh ped!
DECL_HOOKv(ClumpRender, void* clump) {
    if (clump) {
        for (int i = 0; MAX_GORE_PEDS > i; i++) {
            if (g_GorePeds[i].ped && g_GorePeds[i].clump == clump) {
                ApplySeveredToClump(clump, g_GorePeds[i].severedMask);
                break;
            }
        }
    }
    ClumpRender(clump);
}

DECL_HOOKv(RenderEffects) {
    RenderEffects();
    uint32_t now = GetTimeMs();
    for (int i = 0; MAX_LIMB_OBJS > i; i++) {
        void* obj = g_LimbObjects[i].obj;
        if (!obj) continue;
        if ((now - g_LimbObjects[i].spawnTimeMs) > 25000) {
            if (CWorld_Remove) CWorld_Remove(obj);
            g_LimbObjects[i].obj = nullptr;
            continue;
        }
        if (!g_LimbObjects[i].onGround) {
            g_LimbObjects[i].vel.z -= 0.012f;
            g_LimbObjects[i].pos.x += g_LimbObjects[i].vel.x;
            g_LimbObjects[i].pos.y += g_LimbObjects[i].vel.y;
            g_LimbObjects[i].pos.z += g_LimbObjects[i].vel.z;
            float gz = FindGroundZForCoord ? FindGroundZForCoord(g_LimbObjects[i].pos.x, g_LimbObjects[i].pos.y) : (g_LimbObjects[i].pos.z - 0.5f);
            if ((gz + 0.06f) >= g_LimbObjects[i].pos.z) {
                g_LimbObjects[i].pos.z = gz + 0.06f;
                if (-0.04f > g_LimbObjects[i].vel.z) {
                    g_LimbObjects[i].vel.z = -g_LimbObjects[i].vel.z * 0.35f;
                    g_LimbObjects[i].vel.x *= 0.65f;
                    g_LimbObjects[i].vel.y *= 0.65f;
                } else {
                    g_LimbObjects[i].vel = { 0.0f, 0.0f, 0.0f };
                    g_LimbObjects[i].onGround = true;
                }
            }
            if (CEntity_SetPosn) CEntity_SetPosn(obj, g_LimbObjects[i].pos.x, g_LimbObjects[i].pos.y, g_LimbObjects[i].pos.z);
        }
    }
}

DECL_HOOKv(ComputeDamageResponse, void* calc, void* ped, void* damageResponse, bool bSpeak) {
    bool forceLethal = false;
    if (calc && ped && damageResponse && (!FindPlayerPed || ped != FindPlayerPed(-1))) {
        void* damager = *(void**)((uintptr_t)calc + OFF_CALC_DAMAGER);
        int wType = *(int*)((uintptr_t)calc + OFF_CALC_WEAPON);
        if (damager) {
            uint8_t eType = (*(uint8_t*)((uintptr_t)damager + OFF_ENTITY_TYPE)) & 0x07;
            if (eType == 2 || wType == 49 || wType == 50 || wType == WEAPON_RAMMEDBYCAR || wType == WEAPON_RUNOVERBYCAR) {
                float vx = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED);
                float vy = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED + 4);
                float vz = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED + 8);
                float speedKmh = sqrtf(vx * vx + vy * vy + vz * vz) * 180.0f;
                float minSpeed = cfgMinSpeedKmh ? cfgMinSpeedKmh->GetFloat() : 65.0f;
                int chance = cfgChancePercent ? cfgChancePercent->GetInt() : 85;
                if (speedKmh >= minSpeed && chance > (rand() % 100)) {
                    forceLethal = TrySeverSingleLimb(ped, vx, vy);
                }
            }
        }
    }
    if (forceLethal && damageResponse) *(float*)((uintptr_t)damageResponse + 0x00) = 9999.0f;
    ComputeDamageResponse(calc, ped, damageResponse, bSpeak);
}

extern "C" void OnModLoad() {
    srand(time(nullptr));
    logger->SetTag("RamGore");

    cfgMinSpeedKmh   = cfg->Bind("MinSpeedKmh", 65.0f, "General");
    cfgHitCooldownMs = cfg->Bind("HitCooldownMs", 650, "General");
    cfgChancePercent = cfg->Bind("SeverChancePercent", 85, "General");
    cfgSpawnLimbObjs = cfg->Bind("SpawnRollingLimbObjects", true, "General");
    cfgBloodCount    = cfg->Bind("BloodAmount", 25, "Effects");
    cfg->Save();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) return;

    SET_TO(FindPlayerPed,                    aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    SET_TO(RemoveBodyPart,                   aml->GetSym(hGTASA, "_ZN4CPed14RemoveBodyPartEia"));
    SET_TO(AddBlood,                         aml->GetSym(hGTASA, "_ZN4Fx_c8AddBloodER7CVectorS1_if"));
    SET_TO(GetAnimHierarchyFromSkinClump,    aml->GetSym(hGTASA, "_Z29GetAnimHierarchyFromSkinClumpP7RpClump"));
    SET_TO(RpHAnimIDGetIndex,                aml->GetSym(hGTASA, "_Z17RpHAnimIDGetIndexP16RpHAnimHierarchyi"));
    SET_TO(RpHAnimHierarchyGetMatrixArray,   aml->GetSym(hGTASA, "_Z30RpHAnimHierarchyGetMatrixArrayP16RpHAnimHierarchy"));
    SET_TO(FindGroundZForCoord,              aml->GetSym(hGTASA, "_ZN6CWorld19FindGroundZForCoordEff"));
    SET_TO(CObject_Create,                   aml->GetSym(hGTASA, "_ZN7CObject6CreateEib"));
    SET_TO(CWorld_Add,                       aml->GetSym(hGTASA, "_ZN6CWorld3AddEP7CEntity"));
    SET_TO(CWorld_Remove,                    aml->GetSym(hGTASA, "_ZN6CWorld6RemoveEP7CEntity"));
    SET_TO(CEntity_SetPosn,                  aml->GetSym(hGTASA, "_ZN7CEntity7SetPosnEfff"));
    SET_TO(CStreaming_RequestModel,          aml->GetSym(hGTASA, "_ZN10CStreaming12RequestModelEii"));
    SET_TO(CStreaming_LoadAllRequestedModels,aml->GetSym(hGTASA, "_ZN10CStreaming22LoadAllRequestedModelsEb"));
    SET_TO(g_fx,                             aml->GetSym(hGTASA, "g_fx"));

    uintptr_t symDamageCalc    = aml->GetSym(hGTASA, "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb");
    uintptr_t symClumpRender   = aml->GetSym(hGTASA, "_Z13RpClumpRenderP7RpClump");
    uintptr_t symRenderEffects = aml->GetSym(hGTASA, "_Z13RenderEffectsv");

    if (symDamageCalc)    HOOK(ComputeDamageResponse, symDamageCalc);
    if (symClumpRender)   HOOK(ClumpRender, symClumpRender);
    if (symRenderEffects) HOOK(RenderEffects, symRenderEffects);
}
