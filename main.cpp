#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 3.2, Kamu)

#define OFF_CALC_DAMAGER        0x00
#define OFF_CALC_WEAPON         0x0C
#define OFF_ENTITY_MATRIX       0x14
#define OFF_ENTITY_RWOBJ        0x18
#define OFF_ENTITY_TYPE         0x36
#define OFF_PHYS_SPEED          0x44
#define OFF_PED_HEALTH          0x544
#define WEAPON_RAMMEDBYCAR      51
#define WEAPON_RUNOVERBYCAR     52

ConfigEntry* cfgMinSpeedKmh     = nullptr;
ConfigEntry* cfgHitCooldownMs   = nullptr;
ConfigEntry* cfgChancePercent   = nullptr;
ConfigEntry* cfgBloodCount      = nullptr;
ConfigEntry* cfgSpawnLimbObjs   = nullptr;

struct CVector {
    float x, y, z;
};

struct RwMatrix {
    CVector right;    uint32_t flags;
    CVector up;       uint32_t pad1;
    CVector at;       uint32_t pad2;
    CVector pos;      uint32_t pad3;
};

struct GorePedEntry {
    void* ped;
    uint8_t severedMask;
    uint32_t lastHitTimeMs;
};

struct PhysicalLimbPiece {
    bool active;
    void* sourcePed;
    int limbType;       // 0=Kepala, 1=Lengan Kanan, 2=Lengan Kiri, 3=Kaki Kanan, 4=Kaki Kiri
    CVector pos;
    CVector vel;
    float yaw;
    float pitch;
    float spinYaw;
    float spinPitch;
    bool onGround;
    uint32_t spawnTimeMs;
};

#define MAX_GORE_PEDS   64
#define MAX_LIMB_PIECES 32

GorePedEntry g_GorePeds[MAX_GORE_PEDS];
PhysicalLimbPiece g_LimbPieces[MAX_LIMB_PIECES];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void (*AddBlood)(void* g_fx, CVector& pos, CVector& dir, int amount, float fArg) = nullptr;
void* (*GetAnimHierarchyFromSkinClump)(void* clump) = nullptr;
int (*RpHAnimIDGetIndex)(void* hierarchy, int boneTag) = nullptr;
RwMatrix* (*RpHAnimHierarchyGetMatrixArray)(void* hierarchy) = nullptr;
float (*FindGroundZForCoord)(float x, float y) = nullptr;
void (*RpClumpRender)(void* clump) = nullptr;
void* g_fx = nullptr;

uint32_t GetTimeMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((ts.tv_sec * 1000ULL) + (ts.tv_nsec / 1000000ULL));
}

inline bool IsPedValid(void* ped) {
    if (!ped) return false;
    uintptr_t rwObject = *(uintptr_t*)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
    return (rwObject != 0);
}

inline CVector GetEntityPos(void* entity) {
    uintptr_t matrix = *(uintptr_t*)((uintptr_t)entity + OFF_ENTITY_MATRIX);
    if (matrix) return *(CVector*)(matrix + 0x30);
    return *(CVector*)((uintptr_t)entity + 0x04);
}
void SpawnPhysicalLimbPiece(void* ped, int limbType, const CVector& origin, float vx, float vy)
{
    if (cfgSpawnLimbObjs && !cfgSpawnLimbObjs->GetBool()) return;
    if (!IsPedValid(ped)) return;

    uint32_t now = GetTimeMs();
    int slot = -1;
    uint32_t oldestTime = now;
    int oldestSlot = 0;

    for (int i = 0; MAX_LIMB_PIECES > i; i++) {
        if (!g_LimbPieces[i].active) {
            slot = i;
            break;
        }
        if (oldestTime > g_LimbPieces[i].spawnTimeMs) {
            oldestTime = g_LimbPieces[i].spawnTimeMs;
            oldestSlot = i;
        }
    }
    if (slot == -1) slot = oldestSlot;

    g_LimbPieces[slot].active = true;
    g_LimbPieces[slot].sourcePed = ped;
    g_LimbPieces[slot].limbType = limbType;
    g_LimbPieces[slot].pos = origin;
    g_LimbPieces[slot].vel = {
        (vx * 0.45f) + ((rand() % 100 - 50) * 0.0022f),
        (vy * 0.45f) + ((rand() % 100 - 50) * 0.0022f),
        0.13f + ((rand() % 60) * 0.0018f)
    };
    g_LimbPieces[slot].yaw = (float)(rand() % 360) * 0.0174533f;
    g_LimbPieces[slot].pitch = 0.0f;
    g_LimbPieces[slot].spinYaw = ((rand() % 200 - 100) * 0.0018f);
    g_LimbPieces[slot].spinPitch = 0.14f;
    g_LimbPieces[slot].onGround = false;
    g_LimbPieces[slot].spawnTimeMs = now;
}

void SpawnBloodEffect(const CVector& origin, float vx, float vy)
{
    if (!AddBlood || !g_fx) return;
    int count = cfgBloodCount ? cfgBloodCount->GetInt() : 24;

    CVector bPos = origin;
    CVector spreadDir = {
        vx * 0.65f + ((rand() % 100 - 50) * 0.005f),
        vy * 0.65f + ((rand() % 100 - 50) * 0.005f),
        0.38f + ((rand() % 50) * 0.006f)
    };
    AddBlood(g_fx, bPos, spreadDir, count, 1.0f);
}

void CollapseBone(void* hierarchy, RwMatrix* matrices, int boneTag)
{
    if (!hierarchy || !matrices || !RpHAnimIDGetIndex) return;
    int idx = RpHAnimIDGetIndex(hierarchy, boneTag);
    if (idx >= 0) {
        matrices[idx].right = { 0.0f, 0.0f, 0.0f };
        matrices[idx].up    = { 0.0f, 0.0f, 0.0f };
        matrices[idx].at    = { 0.0f, 0.0f, 0.0f };
    }
}

void ApplySeveredLimbsVisual(void* ped, uint8_t mask)
{
    if (!IsPedValid(ped) || !GetAnimHierarchyFromSkinClump || !RpHAnimHierarchyGetMatrixArray) return;

    void* clump = *(void**)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
    if (!clump) return;

    void* hierarchy = GetAnimHierarchyFromSkinClump(clump);
    if (!hierarchy) return;

    RwMatrix* matrices = RpHAnimHierarchyGetMatrixArray(hierarchy);
    if (!matrices) return;

    if (mask & (1 << 0)) {
        for (int b = 4; 8 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 1)) {
        for (int b = 21; 26 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 2)) {
        for (int b = 31; 36 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 3)) {
        for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 4)) {
        for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
}

// Perbaikan anti-garis melar: memindahkan RwFrame LTM induk clump, sementara tulang tetap di posisi lokalnya!
void RenderSingleDetachedPiece(const PhysicalLimbPiece& piece)
{
    if (!piece.active || !IsPedValid(piece.sourcePed)) return;
    if (!GetAnimHierarchyFromSkinClump || !RpHAnimHierarchyGetMatrixArray || !RpClumpRender) return;

    void* clump = *(void**)((uintptr_t)piece.sourcePed + OFF_ENTITY_RWOBJ);
    if (!clump) return;

    // Ambil RwFrame induk dari RpClump (offset 0x04 pada RpClump -> RwObjectHasFrame.lFrame)
    void* parentFrame = *(void**)((uintptr_t)clump + 0x04);
    if (!parentFrame) return;

    // LTM (Local Transformation Matrix) berada di offset 0x40 pada struct RwFrame
    RwMatrix* frameLTM = (RwMatrix*)((uintptr_t)parentFrame + 0x40);
    RwMatrix backupFrameLTM = *frameLTM;

    void* hierarchy = GetAnimHierarchyFromSkinClump(clump);
    if (!hierarchy) return;

    RwMatrix* matrices = RpHAnimHierarchyGetMatrixArray(hierarchy);
    if (!matrices) return;

    RwMatrix backupBones[32];
    for (int i = 0; 32 > i; i++) backupBones[i] = matrices[i];

    int keepMin = 5, keepMax = 8; // Kepala
    CVector localOffset = { 0.0f, 0.0f, -1.45f }; // Koreksi tinggi lokal agar menyentuh tanah

    if (piece.limbType == 1)      { keepMin = 21; keepMax = 26; localOffset = { -0.25f, 0.0f, -1.10f }; }
    else if (piece.limbType == 2) { keepMin = 31; keepMax = 36; localOffset = {  0.25f, 0.0f, -1.10f }; }
    else if (piece.limbType == 3) { keepMin = 41; keepMax = 44; localOffset = { -0.15f, 0.0f, -0.55f }; }
    else if (piece.limbType == 4) { keepMin = 51; keepMax = 54; localOffset = {  0.15f, 0.0f, -0.55f }; }

    // Setel posisi & rotasi RwFrame LTM induk di dunia 3D (tanpa merusak posisi lokal antar tulang!)
    float cy = cosf(piece.yaw), sy = sinf(piece.yaw);
    float cp = cosf(piece.pitch), sp = sinf(piece.pitch);

    frameLTM->right = { cy, sy, 0.0f };
    frameLTM->up    = { -sy * cp, cy * cp, sp };
    frameLTM->at    = { sy * sp, -cy * sp, cp };
    frameLTM->pos   = {
        piece.pos.x + localOffset.x,
        piece.pos.y + localOffset.y,
        piece.pos.z
    };

    // Kecilkan hanya tulang yang BUKAN bagian yang terputus ke pusat tulang yang disimpan (agar tidak ditarik ke 0,0,0!)
    int anchorIdx = RpHAnimIDGetIndex(hierarchy, keepMin);
    CVector anchorLocalPos = (anchorIdx >= 0 && 32 > anchorIdx) ? matrices[anchorIdx].pos : CVector{0.0f, 0.0f, 0.0f};

    int allBones[] = { 0,1,2,3,4,5,6,7,8, 21,22,23,24,25,26, 31,32,33,34,35,36, 41,42,43,44, 51,52,53,54 };
    int totalBones = sizeof(allBones) / sizeof(allBones[0]);

    for (int k = 0; totalBones > k; k++) {
        int tag = allBones[k];
        int idx = RpHAnimIDGetIndex(hierarchy, tag);
        if (0 > idx || idx >= 32) continue;

        if (!(tag >= keepMin && keepMax >= tag)) {
            matrices[idx].right = { 0.0f, 0.0f, 0.0f };
            matrices[idx].up    = { 0.0f, 0.0f, 0.0f };
            matrices[idx].at    = { 0.0f, 0.0f, 0.0f };
            matrices[idx].pos   = anchorLocalPos; // Kumpulkan vertex sisa ke dalam potongan (nol garis melar!)
        }
    }

    RpClumpRender(clump);

    // Kembalikan LTM induk & matriks tulang asli NPC
    *frameLTM = backupFrameLTM;
    for (int i = 0; 32 > i; i++) matrices[i] = backupBones[i];
}

void SeverSingleRandomLimb(void* ped, float vx, float vy)
{
    if (!IsPedValid(ped)) return;

    uint32_t now = GetTimeMs();
    uint32_t cooldown = (uint32_t)(cfgHitCooldownMs ? cfgHitCooldownMs->GetInt() : 650);

    int slot = -1;
    for (int i = 0; MAX_GORE_PEDS > i; i++) {
        if (g_GorePeds[i].ped == ped) {
            slot = i;
            break;
        }
        if (slot == -1 && (!g_GorePeds[i].ped || !IsPedValid(g_GorePeds[i].ped))) {
            slot = i;
            g_GorePeds[i].ped = nullptr;
            g_GorePeds[i].severedMask = 0;
            g_GorePeds[i].lastHitTimeMs = 0;
        }
    }

    if (slot == -1) return;
    if (g_GorePeds[slot].ped == ped && (now - g_GorePeds[slot].lastHitTimeMs) < cooldown) return;

    uint8_t currentMask = (g_GorePeds[slot].ped == ped) ? g_GorePeds[slot].severedMask : 0;
    if ((currentMask & 0x1F) == 0x1F) return;

    int availableLimbs[5];
    int count = 0;
    for (int bit = 0; 5 > bit; bit++) {
        if (!(currentMask & (1 << bit))) {
            availableLimbs[count++] = bit;
        }
    }
    if (count == 0) return;

    int chosenBit = availableLimbs[rand() % count];

    g_GorePeds[slot].ped = ped;
    g_GorePeds[slot].severedMask = currentMask | (1 << chosenBit);
    g_GorePeds[slot].lastHitTimeMs = now;

    if (chosenBit == 0) {
        if (RemoveBodyPart) RemoveBodyPart(ped, 3, 0);
        *(float*)((uintptr_t)ped + OFF_PED_HEALTH) = 0.0f;
    }

    if (chosenBit == 3 || chosenBit == 4) {
        *(float*)((uintptr_t)ped + OFF_PED_HEALTH) = 0.0f;
    }

    CVector bPos = GetEntityPos(ped);
    bPos.z += (chosenBit == 0) ? 0.72f : (2 >= chosenBit ? 0.42f : 0.15f);

    SpawnPhysicalLimbPiece(ped, chosenBit, bPos, vx, vy);
    SpawnBloodEffect(bPos, vx, vy);
}

DECL_HOOKv(RenderEffects)
{
    RenderEffects();

    uint32_t now = GetTimeMs();

    for (int i = 0; MAX_LIMB_PIECES > i; i++) {
        if (!g_LimbPieces[i].active) continue;

        if ((now - g_LimbPieces[i].spawnTimeMs) > 25000 || !IsPedValid(g_LimbPieces[i].sourcePed)) {
            g_LimbPieces[i].active = false;
            continue;
        }

        if (!g_LimbPieces[i].onGround) {
            g_LimbPieces[i].vel.z -= 0.012f;
            g_LimbPieces[i].pos.x += g_LimbPieces[i].vel.x;
            g_LimbPieces[i].pos.y += g_LimbPieces[i].vel.y;
            g_LimbPieces[i].pos.z += g_LimbPieces[i].vel.z;
            g_LimbPieces[i].yaw   += g_LimbPieces[i].spinYaw;
            g_LimbPieces[i].pitch += g_LimbPieces[i].spinPitch;

            float groundZ = FindGroundZForCoord ? FindGroundZForCoord(g_LimbPieces[i].pos.x, g_LimbPieces[i].pos.y) : (g_LimbPieces[i].pos.z - 0.5f);
            float floorLevel = groundZ + 0.08f;

            if (floorLevel >= g_LimbPieces[i].pos.z) {
                g_LimbPieces[i].pos.z = floorLevel;

                if (-0.04f > g_LimbPieces[i].vel.z) {
                    g_LimbPieces[i].vel.z = -g_LimbPieces[i].vel.z * 0.35f;
                    g_LimbPieces[i].vel.x *= 0.65f;
                    g_LimbPieces[i].vel.y *= 0.65f;
                } else {
                    g_LimbPieces[i].vel = { 0.0f, 0.0f, 0.0f };
                    g_LimbPieces[i].pitch = 1.5708f;
                    g_LimbPieces[i].onGround = true;
                }
            }
        }

        RenderSingleDetachedPiece(g_LimbPieces[i]);
    }
}

DECL_HOOKv(PedRender, void* ped)
{
    if (ped && IsPedValid(ped)) {
        for (int i = 0; MAX_GORE_PEDS > i; i++) {
            if (g_GorePeds[i].ped == ped) {
                ApplySeveredLimbsVisual(ped, g_GorePeds[i].severedMask);
                break;
            }
        }
    }
    PedRender(ped);
}

DECL_HOOKv(ComputeDamageResponse, void* calc, void* ped, void* damageResponse, bool bSpeak)
{
    ComputeDamageResponse(calc, ped, damageResponse, bSpeak);

    if (!calc || !ped) return;
    if (FindPlayerPed && ped == FindPlayerPed(-1)) return;

    void* damager = *(void**)((uintptr_t)calc + OFF_CALC_DAMAGER);
    int weaponType = *(int*)((uintptr_t)calc + OFF_CALC_WEAPON);
    if (!damager) return;

    uint8_t entityType = (*(uint8_t*)((uintptr_t)damager + OFF_ENTITY_TYPE)) & 0x07;
    bool isVehicleHit = (entityType == 2) ||
                        (weaponType == 49 || weaponType == 50 ||
                         weaponType == WEAPON_RAMMEDBYCAR || weaponType == WEAPON_RUNOVERBYCAR);

    if (!isVehicleHit) return;

    float vx = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED);
    float vy = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED + 4);
    float vz = *(float*)((uintptr_t)damager + OFF_PHYS_SPEED + 8);
    float rawSpeed = sqrtf(vx * vx + vy * vy + vz * vz);

    float speedKmh = rawSpeed * 180.0f;
    float minSpeed = cfgMinSpeedKmh ? cfgMinSpeedKmh->GetFloat() : 65.0f;

    if (speedKmh >= minSpeed)
    {
        int chance = cfgChancePercent ? cfgChancePercent->GetInt() : 85;
        if ((rand() % 100) < chance) {
            SeverSingleRandomLimb(ped, vx, vy);
        }
    }
}

extern "C" void OnModLoad()
{
    srand(time(nullptr));
    logger->SetTag("RamGore");

    cfgMinSpeedKmh   = cfg->Bind("MinSpeedKmh", 65.0f, "General");
    cfgHitCooldownMs = cfg->Bind("HitCooldownMs", 650, "General");
    cfgChancePercent = cfg->Bind("SeverChancePercent", 85, "General");
    cfgSpawnLimbObjs = cfg->Bind("SpawnRollingLimbObjects", true, "General");
    cfgBloodCount    = cfg->Bind("BloodAmount", 24, "Effects");
    cfg->Save();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) return;

    SET_TO(FindPlayerPed,                  aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    SET_TO(RemoveBodyPart,                 aml->GetSym(hGTASA, "_ZN4CPed14RemoveBodyPartEia"));
    SET_TO(AddBlood,                       aml->GetSym(hGTASA, "_ZN4Fx_c8AddBloodER7CVectorS1_if"));
    SET_TO(GetAnimHierarchyFromSkinClump,  aml->GetSym(hGTASA, "_Z29GetAnimHierarchyFromSkinClumpP7RpClump"));
    SET_TO(RpHAnimIDGetIndex,                aml->GetSym(hGTASA, "_Z17RpHAnimIDGetIndexP16RpHAnimHierarchyi"));
    SET_TO(RpHAnimHierarchyGetMatrixArray, aml->GetSym(hGTASA, "_Z30RpHAnimHierarchyGetMatrixArrayP16RpHAnimHierarchy"));
    SET_TO(FindGroundZForCoord,            aml->GetSym(hGTASA, "_ZN6CWorld19FindGroundZForCoordEff"));
    SET_TO(RpClumpRender,                  aml->GetSym(hGTASA, "_Z13RpClumpRenderP7RpClump"));
    SET_TO(g_fx,                           aml->GetSym(hGTASA, "g_fx"));

    uintptr_t symDamageCalc = aml->GetSym(
        hGTASA,
        "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb"
    );
    uintptr_t symPedRender = aml->GetSym(hGTASA, "_ZN4CPed6RenderEv");
    uintptr_t symRenderEffects = aml->GetSym(hGTASA, "_Z13RenderEffectsv");

    if (symDamageCalc)    HOOK(ComputeDamageResponse, symDamageCalc);
    if (symPedRender)     HOOK(PedRender, symPedRender);
    if (symRenderEffects) HOOK(RenderEffects, symRenderEffects);
}
