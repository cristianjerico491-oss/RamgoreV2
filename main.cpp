#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 2.5, Kamu)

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
ConfigEntry* cfgChancePercent   = nullptr;
ConfigEntry* cfgBloodCount      = nullptr;
ConfigEntry* cfgBloodSize       = nullptr;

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

struct CustomBloodParticle {
    bool active;
    int texIndex; // 0 = pbh_drop_01.png, 1 = pbh_drop_02.png, 2 = pbh_drop_03.png
    CVector pos;
    CVector vel;
    float size;
    float angle;
    float rotSpeed;
    float life;
    float maxLife;
};

#define MAX_GORE_PEDS 64
#define MAX_PARTICLES 160

GorePedEntry g_GorePeds[MAX_GORE_PEDS];
CustomBloodParticle g_Particles[MAX_PARTICLES];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

// Fungsi CPed & RenderWare
void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void* (*GetAnimHierarchyFromSkinClump)(void* clump) = nullptr;
int (*RpHAnimIDGetIndex)(void* hierarchy, int boneTag) = nullptr;
RwMatrix* (*RpHAnimHierarchyGetMatrixArray)(void* hierarchy) = nullptr;

// Fungsi pemuat gambar PNG langsung menjadi RwTexture
void* (*RtPNGImageRead)(const char* filename) = nullptr;
void* (*RwImageFindRasterFormat)(void* image, int rasterType, int* width, int* height, int* depth, int* format) = nullptr;
void* (*RwRasterCreate)(int width, int height, int depth, int flags) = nullptr;
void* (*RwRasterSetFromImage)(void* raster, void* image) = nullptr;
void* (*RwTextureCreate)(void* raster) = nullptr;
void (*RwImageDestroy)(void* image) = nullptr;

// Fungsi render sprite 3D
bool (*CalcScreenCoors)(const CVector& posn, CVector* out, float* w, float* h, bool checkMaxVisible, bool checkMinVisible) = nullptr;
void (*RenderOneXLUSprite_Rotate_Aspect)(float x, float y, float z, float halfW, float halfH, uint8_t r, uint8_t g, uint8_t b, int16_t intensity, float recipZ, float angle, uint8_t alpha) = nullptr;
void (*RwRenderStateSet)(int state, void* value) = nullptr;

void* g_BloodTextures[3] = { nullptr, nullptr, nullptr };
bool g_TexturesLoaded = false;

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

void* LoadPNGAsRwTexture(const char* fileName)
{
    if (!RtPNGImageRead || !RwImageFindRasterFormat || !RwRasterCreate || !RwRasterSetFromImage || !RwTextureCreate) {
        return nullptr;
    }

    char path[256];
    void* image = nullptr;

    // 1. Cek di Android/data/com.rockstargames.gtasa/files/ramgore/
    snprintf(path, sizeof(path), "%s/ramgore/%s", aml->GetAndroidDataPath(), fileName);
    image = RtPNGImageRead(path);

    // 2. Cadangan: cek di /sdcard/Android/data/com.rockstargames.gtasa/files/ramgore/
    if (!image) {
        snprintf(path, sizeof(path), "/sdcard/Android/data/com.rockstargames.gtasa/files/ramgore/%s", fileName);
        image = RtPNGImageRead(path);
    }

    // 3. Cadangan: cek langsung di folder /sdcard/#ramgore_txd/
    if (!image) {
        snprintf(path, sizeof(path), "/sdcard/#ramgore_txd/%s", fileName);
        image = RtPNGImageRead(path);
    }

    if (!image) return nullptr;

    int width = 0, height = 0, depth = 0, format = 0;
    RwImageFindRasterFormat(image, 4, &width, &height, &depth, &format);

    void* raster = RwRasterCreate(width, height, depth, format);
    if (!raster) {
        if (RwImageDestroy) RwImageDestroy(image);
        return nullptr;
    }

    RwRasterSetFromImage(raster, image);
    if (RwImageDestroy) RwImageDestroy(image);

    return RwTextureCreate(raster);
}

void EnsureCustomTexturesLoaded()
{
    if (g_TexturesLoaded) return;
    g_TexturesLoaded = true;

    g_BloodTextures[0] = LoadPNGAsRwTexture("pbh_drop_01.png");
    g_BloodTextures[1] = LoadPNGAsRwTexture("pbh_drop_02.png");
    g_BloodTextures[2] = LoadPNGAsRwTexture("pbh_drop_03.png");

    void* fallback = g_BloodTextures[0] ? g_BloodTextures[0] : (g_BloodTextures[1] ? g_BloodTextures[1] : g_BloodTextures[2]);
    if (!g_BloodTextures[0]) g_BloodTextures[0] = fallback;
    if (!g_BloodTextures[1]) g_BloodTextures[1] = fallback;
    if (!g_BloodTextures[2]) g_BloodTextures[2] = fallback;
}

void SpawnCustomBloodSpurt(const CVector& origin, float vx, float vy)
{
    EnsureCustomTexturesLoaded();
    if (!g_BloodTextures[0]) return;

    int count = cfgBloodCount ? cfgBloodCount->GetInt() : 15;
    float baseSize = cfgBloodSize ? cfgBloodSize->GetFloat() : 0.45f;

    int spawned = 0;
    for (int i = 0; MAX_PARTICLES > i && count > spawned; i++) {
        if (!g_Particles[i].active) {
            g_Particles[i].active = true;
            g_Particles[i].texIndex = rand() % 3;
            g_Particles[i].pos = {
                origin.x + ((rand() % 100 - 50) * 0.004f),
                origin.y + ((rand() % 100 - 50) * 0.004f),
                origin.z + ((rand() % 100 - 50) * 0.004f)
            };
            g_Particles[i].vel = {
                (vx * 0.25f) + ((rand() % 200 - 100) * 0.0018f),
                (vy * 0.25f) + ((rand() % 200 - 100) * 0.0018f),
                0.08f + ((rand() % 100) * 0.0016f)
            };
            g_Particles[i].size = baseSize * (0.65f + ((rand() % 70) * 0.01f));
            g_Particles[i].angle = (float)(rand() % 360) * 0.0174533f;
            g_Particles[i].rotSpeed = ((rand() % 200 - 100) * 0.0015f);
            g_Particles[i].life = 0.0f;
            g_Particles[i].maxLife = 0.45f + ((rand() % 35) * 0.01f);
            spawned++;
        }
    }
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

    if (mask & (1 << 1)) {
        for (int b = 22; 26 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 2)) {
        for (int b = 32; 36 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 3)) {
        for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & (1 << 4)) {
        for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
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

    if (chosenBit == 0 && RemoveBodyPart) {
        RemoveBodyPart(ped, 3, 0);
    }

    CVector bPos = GetEntityPos(ped);
    bPos.z += (chosenBit == 0) ? 0.72f : (2 >= chosenBit ? 0.42f : -0.15f);
    SpawnCustomBloodSpurt(bPos, vx, vy);
}

DECL_HOOKv(RenderEffects)
{
    RenderEffects();

    if (!g_BloodTextures[0] || !CalcScreenCoors || !RenderOneXLUSprite_Rotate_Aspect) return;

    const float dt = 0.016f;
    for (int i = 0; MAX_PARTICLES > i; i++) {
        if (!g_Particles[i].active) continue;

        g_Particles[i].life += dt;
        if (g_Particles[i].life >= g_Particles[i].maxLife) {
            g_Particles[i].active = false;
            continue;
        }

        void* tex = g_BloodTextures[g_Particles[i].texIndex];
