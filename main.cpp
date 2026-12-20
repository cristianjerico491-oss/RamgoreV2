#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

MYMODCFG(net.user.ramgore, Ram Gore, 1.5, Kamu)

// ---------------- PENGATURAN ----------------
#define SPEED_KMH_MIN           60.0f
#define KMH_PER_EXTRA_PART      15.0f
#define OFF_CALC_DAMAGER        0x0
#define OFF_CALC_WEAPON         0xC
#define OFF_VEH_TYPE            0x36
#define OFF_VEH_SPEED           0x44
#define WEAPON_RAMMEDBYCAR      51
#define WEAPON_RUNOVERBYCAR     52

struct CVector {
    float x, y, z;
};

// Antrean pemutusan bertahap 1 bagian per frame (mengatasi slot tunggal ped + 0x75c di GTA SA Mobile)
struct LimbTask {
    void* ped;
    int bones[5];
    int totalParts;
    int currentIndex;
    float vx, vy;
};

#define MAX_TASKS 24
LimbTask g_Tasks[MAX_TASKS];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void (*AddBlood)(void* g_fx, CVector& pos, CVector& dir, int amount, float fArg) = nullptr;
void* g_fx = nullptr;

inline bool IsPedValid(void* ped) {
    if (!ped) return false;
    uintptr_t rwObject = *(uintptr_t*)((uintptr_t)ped + 0x18);
    return (rwObject != 0);
}

inline CVector GetEntityPos(void* entity) {
    uintptr_t matrix = *(uintptr_t*)((uintptr_t)entity + 0x14);
    if (matrix) return *(CVector*)(matrix + 0x30);
    return *(CVector*)((uintptr_t)entity + 0x04);
}

void QueueDismemberment(void* ped, int partsCount, float vx, float vy)
{
    if (!IsPedValid(ped)) return;

    for (int i = 0; MAX_TASKS > i; i++) {
        if (g_Tasks[i].ped == ped) return;
    }

    for (int i = 0; MAX_TASKS > i; i++) {
        if (g_Tasks[i].ped == nullptr) {
            // ID tulang ePedNode GTA SA Android: 1..5 (Kepala, Lengan Kanan/Kiri, Kaki Kanan/Kiri)
            int shuffled[5] = { 1, 2, 3, 4, 5 };
            for (int a = 4; a > 0; a--) {
                int b = rand() % (a + 1);
                int tmp = shuffled[a];
                shuffled[a] = shuffled[b];
                shuffled[b] = tmp;
            }

            g_Tasks[i].ped = ped;
            for (int k = 0; 5 > k; k++) g_Tasks[i].bones[k] = shuffled[k];
            g_Tasks[i].totalParts = (partsCount > 5) ? 5 : partsCount;
            g_Tasks[i].currentIndex = 0;
            g_Tasks[i].vx = vx;
            g_Tasks[i].vy = vy;
            break;
        }
    }
}

DECL_HOOKv(PedRender, void* ped)
{
    if (ped && IsPedValid(ped) && RemoveBodyPart) {
        for (int i = 0; MAX_TASKS > i; i++) {
            if (g_Tasks[i].ped == ped) {
                if (g_Tasks[i].totalParts > g_Tasks[i].currentIndex) {
                    int boneId = g_Tasks[i].bones[g_Tasks[i].currentIndex];
                    g_Tasks[i].currentIndex++;

                    RemoveBodyPart(ped, boneId, 0);

                    if (AddBlood && g_fx) {
                        CVector pedPos = GetEntityPos(ped);
                        pedPos.z += 0.45f;
                        CVector spreadDir = {
                            g_Tasks[i].vx * 0.6f,
                            g_Tasks[i].vy * 0.6f,
                            0.35f
                        };
                        AddBlood(g_fx, pedPos, spreadDir, 12, 1.0f);
                    }
                } else {
                    g_Tasks[i].ped = nullptr;
                }
                break;
            }
        }
    }
    PedRender(ped);
}

DECL_HOOKv(ComputeDamageResponse, void* calc, void* ped, void* damageResponse, bool bSpeak)
{
    ComputeDamageResponse(calc, ped, damageResponse, bSpeak);

    if (!calc || !ped || !RemoveBodyPart) return;
    if (FindPlayerPed && ped == FindPlayerPed(-1)) return;

    void* damager = *(void**)((uintptr_t)calc + OFF_CALC_DAMAGER);
    int weaponType = *(int*)((uintptr_t)calc + OFF_CALC_WEAPON);

    if (!damager) return;

    uint8_t entityType = (*(uint8_t*)((uintptr_t)damager + OFF_VEH_TYPE)) & 0x07;

    // Tangkap semua tabrakan kendaraan (entityType == 2 atau weaponType 49/50/51/52)
    bool isVehicleHit = (entityType == 2) ||
                        (weaponType == 49 || weaponType == 50 ||
                         weaponType == WEAPON_RAMMEDBYCAR || weaponType == WEAPON_RUNOVERBYCAR);

    if (!isVehicleHit) return;

    float vx = *(float*)((uintptr_t)damager + OFF_VEH_SPEED);
    float vy = *(float*)((uintptr_t)damager + OFF_VEH_SPEED + 4);
    float vz = *(float*)((uintptr_t)damager + OFF_VEH_SPEED + 8);
    float rawSpeed = sqrtf(vx * vx + vy * vy + vz * vz);

    // Konversi unit internal GTA SA ke km/h (1.0 unit internal ~= 180 km/h)
    float speedKmh = rawSpeed * 180.0f;

    if (speedKmh >= SPEED_KMH_MIN)
    {
        int extraParts = (int)((speedKmh - SPEED_KMH_MIN) / KMH_PER_EXTRA_PART);
        int totalParts = 2 + extraParts; // Minimal 2 bagian putus di 60 km/h, naik sampai 5 bagian
        if (totalParts > 5) totalParts = 5;

        QueueDismemberment(ped, totalParts, vx, vy);
    }
}

extern "C" void OnModLoad()
{
    srand(time(nullptr));
    logger->SetTag("RamGore");

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) return;

    SET_TO(FindPlayerPed,  aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    SET_TO(RemoveBodyPart, aml->GetSym(hGTASA, "_ZN4CPed14RemoveBodyPartEia"));
    SET_TO(AddBlood,       aml->GetSym(hGTASA, "_ZN4Fx_c8AddBloodER7CVectorS1_if"));
    SET_TO(g_fx,           aml->GetSym(hGTASA, "g_fx"));
   
    uintptr_t symDamageCalc = aml->GetSym(
        hGTASA,
        "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb"
    );
    uintptr_t symPedRender = aml->GetSym(hGTASA, "_ZN4CPed6RenderEv");
    if (symDamageCalc && RemoveBodyPart) {
        HOOK(ComputeDamageResponse, symDamageCalc);
    }
    if (symPedRender) {
        HOOK(PedRender, symPedRender);
    }
}
