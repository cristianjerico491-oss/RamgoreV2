#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 2.2, Kamu)

#define OFF_CALC_DAMAGER        0x00
#define OFF_CALC_WEAPON         0x0C
#define OFF_ENTITY_MATRIX       0x14
#define OFF_ENTITY_RWOBJ        0x18
#define OFF_ENTITY_TYPE         0x36
#define OFF_PHYS_SPEED          0x44
#define WEAPON_RAMMEDBYCAR      51
#define WEAPON_RUNOVERBYCAR     52

ConfigEntry* cfgMinSpeedKmh     = nullptr;
ConfigEntry* cfgHitCooldownMs   = nullptr;
ConfigEntry* cfgBloodIntensity  = nullptr;
ConfigEntry* cfgChancePercent   = nullptr;

struct CVector {
    float x, y, z;
};

struct RwMatrix {
    CVector right;    uint32_t flags;
    CVector up;       uint32_t pad1;
    CVector at;       uint32_t pad2;
    CVector pos;      uint32_t pad3;
};

// Bitmask bagian tubuh yang putus untuk tiap ped:
// bit 0 (1) = Kepala, bit 1 (2) = Lengan Kanan, bit 2 (4) = Lengan Kiri, bit 3 (8) = Kaki Kanan, bit 4 (16) = Kaki Kiri
struct GorePedEntry {
    void* ped;
    uint8_t severedMask;
    uint32_t lastHitTimeMs;
};

#define MAX_GORE_PEDS 64
GorePedEntry g_GorePeds[MAX_GORE_PEDS];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void (*AddBlood)(void* g_fx, CVector& pos, CVector& dir, int amount, float fArg) = nullptr;
void* (*GetAnimHierarchyFromSkinClump)(void* clump) = nullptr;
int (*RpHAnimIDGetIndex)(void* hierarchy, int boneTag) = nullptr;
RwMatrix* (*RpHAnimHierarchyGetMatrixArray)(void* hierarchy) = nullptr;
void* g_fx = nullptr;

// Helper waktu presisi milidetik untuk mencegah multi-trigger dalam 1 kali tabrakan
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

    // Bit 1: Lengan Kanan (bone tag 22..26)
    if (mask & (1 << 1)) {
        for (int b = 22; 26 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 2: Lengan Kiri (bone tag 32..36)
    if (mask & (1 << 2)) {
        for (int b = 32; 36 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 3: Kaki Kanan (bone tag 41..44)
    if (mask & (1 << 3)) {
        for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 4: Kaki Kiri (bone tag 51..54)
    if (mask & (1 << 4)) {
        for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
}

// Memutus HANYA 1 bagian tubuh acak yang belum putus setiap 1 kali tabrakan valid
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

    // Cek cooldown: jangan putus bagian tubuh lagi jika masih dalam rentang benturan yang sama (< 650ms)
    if (g_GorePeds[slot].ped == ped && (now - g_GorePeds[slot].lastHitTimeMs) < cooldown) {
        return;
    }

    // Jika semua 5 bagian (bit 0..4 = 0x1F) sudah putus, selesai
    uint8_t currentMask = (g_GorePeds[slot].ped == ped) ? g_GorePeds[slot].severedMask : 0;
    if ((currentMask & 0x1F) == 0x1F) return;

    // Kumpulkan bagian tubuh mana saja yang MASIH UTUH
    int availableLimbs[5];
    int count = 0;
    for (int bit = 0; 5 > bit; bit++) {
        if (!(currentMask & (1 << bit))) {
            availableLimbs[count++] = bit;
        }
    }
    if (count == 0) return;

    // Pilih 1 bagian tubuh secara acak dari yang masih utuh
    int chosenBit = availableLimbs[rand() % count];

    g_GorePeds[slot].ped = ped;
    g_GorePeds[slot].severedMask = currentMask | (1 << chosenBit);
    g_GorePeds[slot].lastHitTimeMs = now;

    // Jika yang terpilih adalah kepala (bit 0), panggil RemoveBodyPart(ped, 3, 0)
    if (chosenBit == 0 && RemoveBodyPart) {
        RemoveBodyPart(ped, 3, 0);
    }

    // Semburan darah terfokus pada bagian tubuh yang baru saja putus
    if (AddBlood && g_fx) {
        int intensity = cfgBloodIntensity ? cfgBloodIntensity->GetInt() : 16;
        CVector bPos = GetEntityPos(ped);
        bPos.z += (chosenBit == 0) ? 0.72f : (2 >= chosenBit ? 0.42f : -0.15f);

        CVector spreadDir = {
            vx * 0.65f + ((rand() % 100 - 50) * 0.0045f),
            vy * 0.65f + ((rand() % 100 - 50) * 0.0045f),
            0.35f + ((rand() % 50) * 0.005f)
        };
        AddBlood(g_fx, bPos, spreadDir, intensity, 1.0f);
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
        // Peluang putus per benturan (default 75% supaya tidak 100% langsung putus di senggolan tipis)
        int chance = cfgChancePercent ? cfgChancePercent->GetInt() : 75;
        if ((rand() % 100) < chance) {
            SeverSingleRandomLimb(ped, vx, vy);
        }
    }
}

extern "C" void OnModLoad()
{
    srand(time(nullptr));
    logger->SetTag("RamGore");

    // Pengaturan otomatis di configs/RamGore.ini (bisa diedit bebas kapan saja)
    cfgMinSpeedKmh    = cfg->Bind("MinSpeedKmh", 65.0f, "General");
    cfgHitCooldownMs  = cfg->Bind("HitCooldownMs", 650, "General");
    cfgChancePercent  = cfg->Bind("SeverChancePercent", 75, "General");
    cfgBloodIntensity = cfg->Bind("BloodAmount", 16, "Effects");
    cfg->Save();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) return;

    SET_TO(FindPlayerPed,                 aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    SET_TO(RemoveBodyPart,                aml->GetSym(hGTASA, "_ZN4CPed14RemoveBodyPartEia"));
    SET_TO(AddBlood,                      aml->GetSym(hGTASA, "_ZN4Fx_c8AddBloodER7CVectorS1_if"));
    SET_TO(GetAnimHierarchyFromSkinClump, aml->GetSym(hGTASA, "_Z29GetAnimHierarchyFromSkinClumpP7RpClump"));
    SET_TO(RpHAnimIDGetIndex,             aml->GetSym(hGTASA, "_Z17RpHAnimIDGetIndexP16RpHAnimHierarchyi"));
    SET_TO(RpHAnimHierarchyGetMatrixArray,aml->GetSym(hGTASA, "_Z30RpHAnimHierarchyGetMatrixArrayP16RpHAnimHierarchy"));
    SET_TO(g_fx,                          aml->GetSym(hGTASA, "g_fx"));

    uintptr_t symDamageCalc = aml->GetSym(
        hGTASA,
        "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb"
    );
    uintptr_t symPedRender = aml->GetSym(hGTASA, "_ZN4CPed6RenderEv");

    if (symDamageCalc) HOOK(ComputeDamageResponse, symDamageCalc);
    if (symPedRender)  HOOK(PedRender, symPedRender);
}
