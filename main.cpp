#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

MYMODCFG(net.user.ramgore, RamGore, 4.1, Kamu)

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

struct RxObjSpace3DVertex {
    CVector objVertex;
    CVector objNormal;
    uint32_t color;
    float u;
    float v;
};

struct GorePedEntry {
    void* ped;
    void* hierarchy;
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
bool g_IsRenderingDetachedPiece = false;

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

void* (*RtPNGImageRead)(const char* filename) = nullptr;
void* (*RwImageFindRasterFormat)(void* image, int rasterType, int* width, int* height, int* depth, int* format) = nullptr;
void* (*RwRasterCreate)(int width, int height, int depth, int flags) = nullptr;
void* (*RwRasterSetFromImage)(void* raster, void* image) = nullptr;
void* (*RwTextureCreate)(void* raster) = nullptr;
void (*RwImageDestroy)(void* image) = nullptr;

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
    if (idx >= 0 && 32 > idx) {
        matrices[idx].right = { 0.0f, 0.0f, 0.0f };
        matrices[idx].up    = { 0.0f, 0.0f, 0.0f };
        matrices[idx].at    = { 0.0f, 0.0f, 0.0f };
    }
}

void ApplySeveredMaskToHierarchy(void* hierarchy, uint8_t mask)
{
    if (!hierarchy || !RpHAnimHierarchyGetMatrixArray) return;
    RwMatrix* matrices = RpHAnimHierarchyGetMatrixArray(hierarchy);
    if (!matrices) return;

    if (mask & 0x01) {
        for (int b = 4; 8 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & 0x02) {
        for (int b = 21; 26 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & 0x04) {
        for (int b = 31; 36 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & 0x08) {
        for (int b = 41; 44 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
    if (mask & 0x10) {
        for (int b = 51; 54 >= b; b++) CollapseBone(hierarchy, matrices, b);
    }
}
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

    int keepMin = 5, keepMax = 8;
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

    g_IsRenderingDetachedPiece = true;
    RpClumpRender(clump);
    g_IsRenderingDetachedPiece = false;

    *frameLTM = backupFrameLTM;
    for (int i = 0; 32 > i; i++) matrices[i] = backupBones[i];
}

void RenderBloodParticlesIm3D(void* camera)
{
    if (!g_BloodTextures[0] || !RwIm3DTransform || !RwIm3DRenderIndexedPrimitive || !RwIm3DEnd) return;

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
        RwRenderStateSet(12, (void*)1);
        RwRenderStateSet(10, (void*)5);
        RwRenderStateSet(11, (void*)6);
        RwRenderStateSet(8,  (void*)0);
    }

    uint16_t quadIndices[6] = { 0, 1, 2, 0, 2, 3 };
    const float dt = 0.016f;

    for (int i = 0; MAX_PARTICLES > i; i++) {
        if (!g_Particles[i].active) continue;

        g_Particles[i].life += dt;
        if (g_Particles[i].life >= g_Particles[i].maxLife) {
            g_Particles[i].active = false;
            continue;
        }

        void* tex = g_BloodTextures[g_Particles[i].texIndex];
        if (!tex) continue;

        void* raster = *(void**)tex;
        if (raster && RwRenderStateSet) {
            RwRenderStateSet(1, raster);
        }

        g_Particles[i].vel.z -= 0.0085f;
        g_Particles[i].vel.x *= 0.96f;
        g_Particles[i].vel.y *= 0.96f;

        g_Particles[i].pos.x += g_Particles[i].vel.x;
        g_Particles[i].pos.y += g_Particles[i].vel.y;
        g_Particles[i].pos.z += g_Particles[i].vel.z;
        g_Particles[i].angle += g_Particles[i].rotSpeed;

        float progress = g_Particles[i].life / g_Particles[i].maxLife;
        uint32_t alpha = (uint32_t)(245.0f * (1.0f - progress));
        uint32_t col = (alpha << 24) | 0x00FFFFFF;

        float halfS = g_Particles[i].size * (0.75f + progress * 0.95f) * 0.5f;
        float ca = cosf(g_Particles[i].angle), sa = sinf(g_Particles[i].angle);

        CVector rVec = {
            (camRight.x * ca + camUp.x * sa) * halfS,
            (camRight.y * ca + camUp.y * sa) * halfS,
            (camRight.z * ca + camUp.z * sa) * halfS
        };
        CVector uVec = {
            (-camRight.x * sa + camUp.x * ca) * halfS,
            (-camRight.y * sa + camUp.y * ca) * halfS,
            (-camRight.z * sa + camUp.z * ca) * halfS
        };

        CVector p = g_Particles[i].pos;
        RxObjSpace3DVertex verts[4];
        verts[0] = { { p.x - rVec.x + uVec.x, p.y - rVec.y + uVec.y, p.z - rVec.z + uVec.z }, {0,0,1}, col, 0.0f, 0.0f };
        verts[1] = { { p.x + rVec.x + uVec.x, p.y + rVec.y + uVec.y, p.z + rVec.z + uVec.z }, {0,0,1}, col, 1.0f, 0.0f };
        verts[2] = { { p.x + rVec.x - uVec.x, p.y + rVec.y - uVec.y, p.z + rVec.z - uVec.z }, {0,0,1}, col, 1.0f, 1.0f };
        verts[3] = { { p.x - rVec.x - uVec.x, p.y - rVec.y - uVec.y, p.z - rVec.z - uVec.z }, {0,0,1}, col, 0.0f, 1.0f };

        if (RwIm3DTransform(verts, 4, nullptr, 1)) {
            RwIm3DRenderIndexedPrimitive(3, quadIndices, 6);
            RwIm3DEnd();
        }
    }

    if (RwRenderStateSet) {
        RwRenderStateSet(8, (void*)1);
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
            g_GorePeds[i].hierarchy = nullptr;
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

    void* clump = *(void**)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
    void* hier = (clump && GetAnimHierarchyFromSkinClump) ? GetAnimHierarchyFromSkinClump(clump) : nullptr;

    g_GorePeds[slot].ped = ped;
    g_GorePeds[slot].hierarchy = hier;
    g_GorePeds[slot].severedMask = currentMask | (1 << chosenBit);
    g_GorePeds[slot].lastHitTimeMs = now;

    // Kepala putus (0): panggil RemoveBodyPart(ped, 3, 0) & matikan
    if (chosenBit == 0) {
        if (RemoveBodyPart) RemoveBodyPart(ped, 3, 0);
        *(float*)((uintptr_t)ped + OFF_PED_HEALTH) = 0.0f;
    }

    // Kaki putus (3 atau 4): matikan ped tanpa memanggil RemoveBodyPart kepala!
    if (chosenBit == 3 || chosenBit == 4) {
        *(float*)((uintptr_t)ped + OFF_PED_HEALTH) = 0.0f;
    }

    CVector bPos = GetEntityPos(ped);
    bPos.z += (chosenBit == 0) ? 0.72f : (2 >= chosenBit ? 0.42f : 0.15f);

    SpawnPhysicalLimbPiece(ped, chosenBit, bPos, vx, vy);
    SpawnCustomBloodSpurt(bPos, vx, vy);
}

// Hook RpHAnimHierarchyUpdateMatrices: mengunci skala 0.0f SETELAH animasi game selesai dihitung!
DECL_HOOK(int, HAnimUpdateMatrices, void* hierarchy)
{
    int res = HAnimUpdateMatrices(hierarchy);

    if (hierarchy && !g_IsRenderingDetachedPiece) {
        for (int i = 0; MAX_GORE_PEDS > i; i++) {
            if (g_GorePeds[i].ped && g_GorePeds[i].hierarchy == hierarchy) {
                ApplySeveredMaskToHierarchy(hierarchy, g_GorePeds[i].severedMask);
                break;
            }
        }
    }
    return res;
}

DECL_HOOKv(FxRender, void* fx, void* camera)
{
    FxRender(fx, camera);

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

            float groundZ = FindGroundZForCoord ? FindGroundZForCoord(g_LimbPieces[i].pos.x, g_LimbPieces[i].pos.y) : (g_LimbPieces[i].pos.z - 0.5f);
            float floorLevel = groundZ + 0.05f;

            if (floorLevel >= g_LimbPieces[i].pos.z) {
                g_LimbPieces[i].pos.z = floorLevel;

                if (-0.04f > g_LimbPieces[i].vel.z) {
                    g_LimbPieces[i].vel.z = -g_LimbPieces[i].vel.z * 0.35f;
                    g_LimbPieces[i].vel.x *= 0.65f;
                    g_LimbPieces[i].vel.y *= 0.65f;
                } else {
                    g_LimbPieces[i].vel = { 0.0f, 0.0f, 0.0f };
                    g_LimbPieces[i].onGround = true;
                }
            }
        }

        RenderSingleDetachedPiece(g_LimbPieces[i]);
    }

    RenderBloodParticlesIm3D(camera);
}

DECL_HOOKv(PedRender, void* ped)
{
    if (ped && IsPedValid(ped)) {
        for (int i = 0; MAX_GORE_PEDS > i; i++) {
            if (g_GorePeds[i].ped == ped) {
                void* clump = *(void**)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
                 if (clump && GetAnimHierarchyFromSkinClump) {
                    g_GorePeds[i].hierarchy = GetAnimHierarchyFromSkinClump(clump);
                }
                if (g_GorePeds[i].severedMask & 0x19) {
                    *(float*)((uintptr_t)ped + OFF_PED_HEALTH) = 0.0f;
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
    cfgBloodCount    = cfg->Bind("CustomBloodParticles", 18, "CustomTexture");
    cfgBloodSize     = cfg->Bind("CustomBloodSize", 0.45f, "CustomTexture");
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
    SET_TO(g_fx,                             aml->GetSym(hGTASA, "g_fx"));

    SET_TO(RtPNGImageRead,                 aml->GetSym(hGTASA, "_Z14RtPNGImageReadPKc"));
    SET_TO(RwImageFindRasterFormat,        aml->GetSym(hGTASA, "_Z23RwImageFindRasterFormatP7RwImageiPiS1_S1_S1_"));
    SET_TO(RwRasterCreate,                 aml->GetSym(hGTASA, "_Z14RwRasterCreateiiii"));
    SET_TO(RwRasterSetFromImage,           aml->GetSym(hGTASA, "_Z20RwRasterSetFromImageP8RwRasterP7RwImage"));
    SET_TO(RwTextureCreate,                aml->GetSym(hGTASA, "_Z15RwTextureCreateP8RwRaster"));
    SET_TO(RwImageDestroy,                 aml->GetSym(hGTASA, "_Z14RwImageDestroyP7RwImage"));

    SET_TO(RwIm3DTransform,                aml->GetSym(hGTASA, "_Z15RwIm3DTransformP18RxObjSpace3DVertexjP11RwMatrixTagj"));
    SET_TO(RwIm3DRenderIndexedPrimitive,   aml->GetSym(hGTASA, "_Z28RwIm3DRenderIndexedPrimitive15RwPrimitiveTypePti"));
    SET_TO(RwIm3DEnd,                      aml->GetSym(hGTASA, "_Z9RwIm3DEndv"));
    SET_TO(RwRenderStateSet,               aml->GetSym(hGTASA, "_Z16RwRenderStateSet13RwRenderStatePv"));

    uintptr_t symDamageCalc = aml->GetSym(
        hGTASA,
        "_ZN28CPedDamageResponseCalculator21ComputeDamageResponseEP4CPedR18CPedDamageResponseb"
    );
    uintptr_t symPedRender = aml->GetSym(hGTASA, "_ZN4CPed6RenderEv");
    uintptr_t symFxRender = aml->GetSym(hGTASA, "_ZN4Fx_c6RenderEP8RwCamera");
    uintptr_t symHAnimUpdate = aml->GetSym(hGTASA, "_Z30RpHAnimHierarchyUpdateMatricesP16RpHAnimHierarchy");

    if (symDamageCalc)  HOOK(ComputeDamageResponse, symDamageCalc);
    if (symPedRender)   HOOK(PedRender, symPedRender);
    if (symFxRender)    HOOK(FxRender, symFxRender);
    if (symHAnimUpdate) HOOK(HAnimUpdateMatrices, symHAnimUpdate);
}
               
