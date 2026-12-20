#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 2.1, Kamu)

#define OFF_CALC_DAMAGER        0x00
#define OFF_CALC_WEAPON         0x0C
#define OFF_ENTITY_MATRIX       0x14
#define OFF_ENTITY_RWOBJ        0x18
#define OFF_ENTITY_TYPE         0x36
#define OFF_PHYS_SPEED          0x44
#define WEAPON_RAMMEDBYCAR      51
#define WEAPON_RUNOVERBYCAR     52

ConfigEntry* cfgMinSpeedKmh     = nullptr;
ConfigEntry* cfgKmhPerPart      = nullptr;
ConfigEntry* cfgMaxLimbs        = nullptr;
ConfigEntry* cfgBloodIntensity  = nullptr;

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
    bool headTriggered;
};

#define MAX_GORE_PEDS 48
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

// Mengecilkan matriks tulang anggota tubuh ke 0.0f sehingga lengan/kaki benar-benar terputus secara visual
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

    // Bit 1: Lengan Kanan (Bahu, Siku, Tangan, Jari: bone tag 22..26)
    if (mask & (1 << 1)) {
        for (int b = 22; 26 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 2: Lengan Kiri (Bahu, Siku, Tangan, Jari: bone tag 32..36)
    if (mask & (1 << 2)) {
        for (int b = 32; 36 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 3: Kaki Kanan (Paha, Betis, Telapak Kaki: bone tag 41..44)
    if (mask & (1 << 3)) {
        for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    // Bit 4: Kaki Kiri (Paha, Betis, Telapak Kaki: bone tag 51..54)
    if (mask & (1 << 4)) {
        for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
}

void RegisterGorePed(void* ped, uint8_t mask, float vx, float vy, float speedKmh)
{
    if (!IsPedValid(ped)) return;

    // Bit 0: Kepala putus menggunakan fungsi resmi RemoveBodyPart
    if ((mask & (1 << 0)) && RemoveBodyPart) {
        RemoveBodyPart(ped, 3, 0);
    }

    // Simpan mask lengan/kaki ke daftar ped aktif agar terus dipertahankan saat render
    int slot = -1;
    for (int i = 0; MAX_GORE_PEDS > i; i++) {
        if (g_GorePeds[i].ped == ped) {
            slot = i;
            break;
        }
        if (slot == -1 && (!g_GorePeds[i].ped || !IsPedValid(g_GorePeds[i].ped))) {
            slot = i;
        }
    }

    if (slot != -1) {
        g_GorePeds[slot].ped = ped;
        g_GorePeds[slot].severedMask |= mask;
        g_GorePeds[slot].headTriggered = true;
    }

    // Semburan darah sesuai jumlah bagian tubuh yang putus
    if (AddBlood && g_fx) {
        int intensity = cfgBloodIntensity ? cfgBloodIntensity->GetInt() : 16;
        CVector pedPos = GetEntityPos(ped);

        for (int bit = 0; 5 > bit; bit++) {
            if (mask & (1 << bit)) {
                CVector bPos = pedPos;
                bPos.z += (bit == 0) ? 0.72f : (2 >= bit ? 0.42f : -0.15f);
                CVector spreadDir = {
                    vx * 0.65f + ((rand() % 100 - 50) * 0.0045f),
                    vy * 0.65f + ((rand() % 100 - 50) * 0.0045f),
                    0.35f + ((rand() % 50) * 0.005f)
                };
                AddBlood(g_fx, bPos, spreadDir, intensity, 1.0f);
            }
        }
    }
}

// Hook CPed::Render: sembunyikan matriks tulang lengan/kaki setiap frame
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
    float minSpeed = cfgMinSpeedKmh ? cfgMinSpeedKmh->GetFloat() : 60.0f;

    if (speedKmh >= minSpeed)
    {
        float stepKmh = cfgKmhPerPart ? cfgKmhPerPart->GetFloat() : 14.0f;
        if (1.0f > stepKmh) stepKmh = 1.0f;

        int maxAllowed = cfgMaxLimbs ? cfgMaxLimbs->GetInt() : 5;
        if (maxAllowed > 5) maxAllowed = 5;

        int totalParts = 2 + (int)((speedKmh - minSpeed) / stepKmh);
        if (totalParts > maxAllowed) totalParts = maxAllowed;

        // Acak bagian tubuh mana saja yang putus (0=Kepala, 1=Lengan Kanan, 2=Lengan Kiri, 3=Kaki Kanan, 4=Kaki Kiri)
        int indices[5] = { 0, 1, 2, 3, 4 };
        for (int a = 4; a > 0; a--) {
            int b = rand() % (a + 1);
            int tmp = indices[a];
            indices[a] = indices[b];
            indices[b] = tmp;
        }

        uint8_t chosenMask = 0;
        for (int i = 0; totalParts > i; i++) {
            chosenMask |= (1 << indices[i]);
        }

        RegisterGorePed(ped, chosenMask, vx, vy, speedKmh);
    }
}

extern "C" void OnModLoad()
{
    srand(time(nullptr));
    logger->SetTag("RamGore");

    cfgMinSpeedKmh    = cfg->Bind("MinSpeedKmh", 60.0f, "General");
    cfgKmhPerPart     = cfg->Bind("KmhPerExtraPart", 14.0f, "General");
    cfgMaxLimbs       = cfg->Bind("MaxLimbsRemoved", 5, "General");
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
