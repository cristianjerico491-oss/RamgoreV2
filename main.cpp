#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 4.0, Kamu)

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
ConfigEntry* cfgBloodSize       = nullptr;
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

// Struktur vertex 3D RenderWare untuk RwIm3DRenderIndexedPrimitive (persis seperti libBulletWound.so!)
struct RxObjSpace3DVertex {
    CVector objVertex;
    CVector objNormal;
    uint32_t color;
    float u;
    float v;
};

struct GorePedEntry {
    void* ped;
    uint8_t severedMask;
    uint32_t lastHitTimeMs;
};

struct CustomBloodParticle {
    bool active;
    int texIndex;
    CVector pos;
    CVector vel;
    float size;
    float angle;
    float rotSpeed;
    float life;
    float maxLife;
};

struct PhysicalLimbPiece {
    bool active;
    void* sourcePed;
    int limbType;
    CVector pos;
    CVector vel;
    float yaw;
    float spinYaw;
    bool onGround;
    uint32_t spawnTimeMs;
};

#define MAX_GORE_PEDS   64
#define MAX_PARTICLES   160
#define MAX_LIMB_PIECES 32

GorePedEntry g_GorePeds[MAX_GORE_PEDS];
CustomBloodParticle g_Particles[MAX_PARTICLES];
PhysicalLimbPiece g_LimbPieces[MAX_LIMB_PIECES];

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

// Fungsi Game & RenderWare (semua simbol terkonfirmasi dari libBulletWound.so!)
void* (*FindPlayerPed)(int playerId) = nullptr;
void (*RemoveBodyPart)(void* ped, int node, signed char dir) = nullptr;
void (*AddBlood)(void* g_fx, CVector& pos, CVector& dir, int amount, float fArg) = nullptr;
void* (*GetAnimHierarchyFromSkinClump)(void* clump) = nullptr;
int (*RpHAnimIDGetIndex)(void* hierarchy, int boneTag) = nullptr;
RwMatrix* (*RpHAnimHierarchyGetMatrixArray)(void* hierarchy) = nullptr;
float (*FindGroundZForCoord)(float x, float y) = nullptr;
void (*RpClumpRender)(void* clump) = nullptr;
void* g_fx = nullptr;

// Fungsi Pemuat PNG
void* (*RtPNGImageRead)(const char* filename) = nullptr;
void* (*RwImageFindRasterFormat)(void* image, int rasterType, int* width, int* height, int* depth, int* format) = nullptr;
void* (*RwRasterCreate)(int width, int height, int depth, int flags) = nullptr;
void* (*RwRasterSetFromImage)(void* raster, void* image) = nullptr;
void* (*RwTextureCreate)(void* raster) = nullptr;
void (*RwImageDestroy)(void* image) = nullptr;

// Fungsi Render Im3D (teknik asli libBulletWound.so untuk merender pbh_drop_01..03!)
void* (*RwIm3DTransform)(RxObjSpace3DVertex* pVerts, uint32_t numVerts, RwMatrix* ltm, uint32_t flags) = nullptr;
int (*RwIm3DRenderIndexedPrimitive)(int primType, uint16_t* indices, int numIndices) = nullptr;
int (*RwIm3DEnd)() = nullptr;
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

    snprintf(path, sizeof(path), "ramgore/%s", fileName);
    image = RtPNGImageRead(path);

    if (!image) {
        snprintf(path, sizeof(path), "%s/ramgore/%s", aml->GetAndroidDataPath(), fileName);
        image = RtPNGImageRead(path);
    }

    if (!image) {
        snprintf(path, sizeof(path), "/sdcard/Android/data/com.rockstargames.gtasa/files/ramgore/%s", fileName);
        image = RtPNGImageRead(path);
    }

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
    g_LimbPieces[slot].spinYaw = ((rand() % 200 - 100) * 0.0022f);
    g_LimbPieces[slot].onGround = false;
    g_LimbPieces[slot].spawnTimeMs = now;
}

void SpawnCustomBloodSpurt(const CVector& origin, float vx, float vy)
{
    EnsureCustomTexturesLoaded();

    int count = cfgBloodCount ? cfgBloodCount->GetInt() : 18;
    float baseSize = cfgBloodSize ? cfgBloodSize->GetFloat() : 0.45f;

    if (g_BloodTextures[0]) {
        int spawned = 0;
        for (int i = 0; MAX_PARTICLES > i && count > spawned; i++) {
            if (!g_Particles[i].active) {
                g_Particles[i].active = true;
                g_Particles[i].texIndex = rand() % 3;
                g_Particles[i].pos = {
                    origin.x + ((rand() % 100 - 50) * 0.005f),
                    origin.y + ((rand() % 100 - 50) * 0.005f),
                    origin.z + ((rand() % 100 - 50) * 0.005f)
                };
                g_Particles[i].vel = {
                    (vx * 0.30f) + ((rand() % 200 - 100) * 0.0025f),
                    (vy * 0.30f) + ((rand() % 200 - 100) * 0.0025f),
                    0.10f + ((rand() % 100) * 0.0020f)
                };
                g_Particles[i].size = baseSize * (0.70f + ((rand() % 70) * 0.01f));
                g_Particles[i].angle = (float)(rand() % 360) * 0.0174533f;
                g_Particles[i].rotSpeed = ((rand() % 200 - 100) * 0.0015f);
                g_Particles[i].life = 0.0f;
                g_Particles[i].maxLife = 0.55f + ((rand() % 35) * 0.01f);
                spawned++;
            }
        }
    }

    if (AddBlood && g_fx) {
        CVector bPos = origin;
        CVector spreadDir = {
            vx * 0.65f + ((rand() % 100 - 50) * 0.0045f),
            vy * 0.65f + ((rand() % 100 - 50) * 0.0045f),
            0.35f + ((rand() % 50) * 0.005f)
        };
        AddBlood(g_fx, bPos, spreadDir, count, 1.0f);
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

// Render potongan tubuh tanpa merusak matriks tulang lokal (menggeser RwFrame LTM induk + offset tulang utama)
void RenderSingleDetachedPiece(const PhysicalLimbPiece& piece)
{
    if (!piece.active || !IsPedValid(piece.sourcePed)) return;
    if (!GetAnimHierarchyFromSkinClump || !RpHAnimHierarchyGetMatrixArray || !RpClumpRender) return;

    void* clump = *(void**)((uintptr_t)piece.sourcePed + OFF_ENTITY_RWOBJ);
    if (!clump) return;

    void* parentFrame = *(void**)((uintptr_t)clump + 0x04);
    if (!parentFrame) return;

    RwMatrix* frameLTM = (RwMatrix*)((uintptr_t)parentFrame + 0x40);
    RwMatrix backupFrameLTM = *frameLTM;

    void* hierarchy = GetAnimHierarchyFromSkinClump(clump);
    if (!hierarchy) return;

    RwMatrix* matrices = RpHAnimHierarchyGetMatrixArray(hierarchy);
    if (!matrices) return;

    RwMatrix backupBones[32];
    for (int i = 0; 32 > i; i++) backupBones[i] = matrices[i];

    int keepMin = 5, keepMax = 8; // Kepala
    float zLift = -0.60f;
    if (piece.limbType == 1)      { keepMin = 21; keepMax = 26; zLift = -0.35f; }
    else if (piece.limbType == 2) { keepMin = 31; keepMax = 36; zLift = -0.35f; }
    else if (piece.limbType == 3) { keepMin = 41; keepMax = 44; zLift = 0.05f; }
    else if (piece.limbType == 4) { keepMin = 51; keepMax = 54; zLift = 0.05f; }

    float cy = cosf(piece.yaw), sy = sinf(piece.yaw);
    frameLTM->right = { cy, sy, 0.0f };
    frameLTM->up    = { -sy, cy, 0.0f };
    frameLTM->at    = { 0.0f, 0.0f, 1.0f };
    frameLTM->pos   = { piece.pos.x, piece.pos.y, piece.pos.z + zLift };

    // Hanya skala right/up/at tulang non-target yang dinolkan (pos lokal dibiarkan utuh sehingga 0 garis melar!)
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
        }
    }

    RpClumpRender(clump);

    *frameLTM = backupFrameLTM;
    for (int i = 0; 32 > i; i++) matrices[i] = backupBones[i];
}

// Merender percikan darah PNG menggunakan RwIm3DRenderIndexedPrimitive (teknik asli libBulletWound.so!)
void RenderBloodParticlesIm3D(void* camera)
{
    if (!g_BloodTextures[0] || !RwIm3DTransform || !RwIm3DRenderIndexedPrimitive || !RwIm3DEnd) return;

    // Ambil vektor kanan & atas kamera dari RwFrame kamera agar sprite selalu menghadap kamera (billboard 3D)
    CVector camRight = { 1.0f, 0.0f, 0.0f };
    CVector camUp    = { 0.0f, 0.0f, 1.0f };
    if (camera) {
        void* camFrame = *(void**)((uintptr_t)camera + 0x04);
        if (camFrame) {
            RwMatrix* camLTM = (RwMatrix*)((uintptr_t)camFrame + 0x40);
            camRight = camLTM->right;
            camUp    = camLTM->up;
        }
    }

    if (RwRenderStateSet) {
        RwRenderStateSet(12, (void*)1); // rwRENDERSTATEVERTEXALPHAENABLE = 1
        RwRenderStateSet(10, (void*)5); // rwRENDERSTATESRCBLEND = rwBLENDSRCALPHA (5)
        RwRenderStateSet(11, (void*)6); // rwRENDERSTATEDESTBLEND = rwBLENDINVSRCALPHA (6)
        RwRenderStateSet(8,  (void*)0); // rwRENDERSTATEZWRITEENABLE = FALSE
    }

    uint16_t quadIndices[6] = { 0, 1, 2, 0, 2, 3 };
    const float dt = 0.016f;

    for (int i = 0; MAX_PARTICLES > i; i++) {
        if (!g_Particles[i].active) continue;

        g_Particles[i].life += dt;
        if (g_Particles[i].life >= g_Particles[i].maxLife) {
