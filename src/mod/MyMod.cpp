#include "mod/MyMod.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/memory/Hook.h"

#include "mc/world/level/levelgen/synth/OverworldNoises3d.h"
#include "mc/world/level/levelgen/v1/ChunkLocalNoiseCache.h"
#include "mc/world/level/DividedPos2d.h"
#include "mc/world/level/levelgen/v1/OverworldGeneratorMultinoise.h"
#include "mc/world/level/block/BlockVolume.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/world/level/biome/TargetPoint.h"

#include <vector>
#include <algorithm>
#include <span> 
#include <cmath> 
#include <map>
#include <mutex>

namespace my_mod {

// =======================================================================
// SYSTEM CACHE: CONTINENTALNESS (FLOAT)
// =======================================================================
class ChunkDataCache {
public:
    struct ChunkData {
        // Kita simpan raw float, bukan boolean.
        // Ini memungkinkan kita menghitung gradasi/lereng halus nanti.
        float continentalness[4][4]; 
    };

    static std::map<int64_t, ChunkData> cache;
    static std::mutex mtx;

    static int64_t getKey(const ChunkPos& cp) {
        return ((int64_t)cp.x << 32) | (uint32_t)cp.z;
    }

    static void setContinentalness(const ChunkPos& cp, int quartX, int quartZ, float val) {
        std::lock_guard<std::mutex> lock(mtx);
        cache[getKey(cp)].continentalness[quartX & 3][quartZ & 3] = val;
    }

    // Mengambil nilai continentalness untuk koordinat blok tertentu
    static float getContinentalness(const ChunkPos& cp, int blockX, int blockZ) {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = cache.find(getKey(cp));
        
        // Jika data hilang, return nilai Deep Ocean aman (-1.0)
        if (it == cache.end()) return -1.0f; 

        // Mapping Block ke Quart
        int qx = blockX >> 2; 
        int qz = blockZ >> 2;
        
        // Safety clamp
        if (qx > 3) qx = 3; 
        if (qz > 3) qz = 3;

        return it->second.continentalness[qx][qz];
    }
    
    static void cleanup(const ChunkPos& cp) {
        std::lock_guard<std::mutex> lock(mtx);
        cache.erase(getKey(cp));
    }
};

std::map<int64_t, ChunkDataCache::ChunkData> ChunkDataCache::cache;
std::mutex ChunkDataCache::mtx;

// =======================================================================
// UTILS: MATH & NOISE
// =======================================================================

// Linear Interpolation
float lerp(float a, float b, float t) {
    return a + t * (b - a);
}

// Clamp range value
float clamp(float val, float min, float max) {
    return std::max(min, std::min(val, max));
}

// Noise Texturing (Agar dasar laut tidak terlihat seperti papan catur)
float hash(float x, float z) {
    float val = std::sin(x * 12.9898f + z * 78.233f) * 43758.5453f;
    return val - std::floor(val);
}

float noise2D(float x, float z) {
    float i_x = std::floor(x); float i_z = std::floor(z);
    float f_x = x - i_x; float f_z = z - i_z;
    float a = hash(i_x, i_z); float b = hash(i_x + 1.0f, i_z);
    float c = hash(i_x, i_z + 1.0f); float d = hash(i_x + 1.0f, i_z + 1.0f);
    float u_x = f_x * f_x * (3.0f - 2.0f * f_x);
    float u_z = f_z * f_z * (3.0f - 2.0f * f_z);
    return lerp(lerp(a, b, u_x), lerp(c, d, u_x), u_z);
}

// Custom Noise untuk bukit-bukit di daratan yang tenggelam
float getSunkenLandNoise(int x, int z) {
    float total = 0.0f;
    total += (std::sin(x * 0.03f) + std::cos(z * 0.03f)) * 6.0f; 
    total += (std::sin(x * 0.1f) * std::cos(z * 0.1f)) * 2.0f;   
    return total;
}

// =======================================================================
// HOOK 1: PHASE 1 - CACHING RAW NOISE
// =======================================================================
LL_TYPE_INSTANCE_HOOK(
    Phase1_NoiseHook,
    ll::memory::HookPriority::Normal,
    OverworldNoises3d,
    &OverworldNoises3d::computeNoiseValues,
    ::ChunkLocalNoiseCache::CacheEntry,
    ::DividedPos2d<4> const& worldQuartPos
) {
    // 1. Ambil Data Murni
    auto result = origin(worldQuartPos);

    // 2. Simpan Continentalness Murni ke Cache
    // Kita butuh ini nanti untuk menghitung seberapa "Darat" area ini
    ChunkPos cp(worldQuartPos.x >> 2, worldQuartPos.z >> 2); 
    ChunkDataCache::setContinentalness(cp, worldQuartPos.x, worldQuartPos.z, result.continentalness);

    // 3. Spoofing ke Game (biar feature daratan ga spawn)
    // Paksa Deep Ocean & Netral Temp
    (float&)result.continentalness = -0.75f; 
    (float&)result.temperature = 0.0f;       
    (float&)result.erosion = -0.2f;         
    
    return result;
}

// =======================================================================
// HOOK 2: PHASE 2 - SMOOTH BLENDING
// =======================================================================
LL_TYPE_INSTANCE_HOOK(
    Phase2_PrepareHeightsHook,
    ll::memory::HookPriority::Normal,
    OverworldGeneratorMultinoise,
    &OverworldGeneratorMultinoise::$_prepareHeights, 
    void,
    ::BlockVolume& box,
    ::ChunkPos const& chunkPos,
    ::ChunkLocalNoiseCache const& chunkLocalNoiseCache,
    ::Aquifer* aquiferPtr,
    ::std::function<void(::BlockPos const&, ::Block const&, int)>&& tickUpdateFn,
    bool factorInBeardsAndShavers,
    ::std::vector<short>* ZXheights
) {
    // 1. Biarkan Vanilla Generate dulu
    origin(box, chunkPos, chunkLocalNoiseCache, aquiferPtr, std::move(tickUpdateFn), factorInBeardsAndShavers, ZXheights);

    // 2. Setup Blok
    static const Block* airBlock = nullptr;
    static const Block* waterBlock = nullptr;
    static const Block* stoneBlock = nullptr;
    static const Block* gravelBlock = nullptr;
    static const Block* sandBlock = nullptr;
    static const Block* clayBlock = nullptr;

    if (!airBlock) {
        auto& registry = ::BlockTypeRegistry::get();
        airBlock = &registry.getDefaultBlockState(::HashedString("minecraft:air"));
        waterBlock = &registry.getDefaultBlockState(::HashedString("minecraft:water"));
        stoneBlock = &registry.getDefaultBlockState(::HashedString("minecraft:stone"));
        gravelBlock = &registry.getDefaultBlockState(::HashedString("minecraft:gravel"));
        sandBlock = &registry.getDefaultBlockState(::HashedString("minecraft:sand"));
        clayBlock = &registry.getDefaultBlockState(::HashedString("minecraft:clay"));
    }
    if (!airBlock) return;

    constexpr short SEA_SURFACE_Y = 62;   
    constexpr short MAX_SINK_AMOUNT = 30; 
    constexpr short MIN_FLOOR_Y = 40;     

    // Range Continentalness Minecraft (Approximation)
    // < -0.45 : Deep Ocean
    // -0.45 s/d -0.15 : Ocean & Coast
    // > -0.15 : Land
    constexpr float TRANSITION_START = -0.35f; // Mulai transisi di laut dangkal
    constexpr float TRANSITION_END = -0.05f;   // Selesai transisi di darat

    // Akses BlockVolume
    unsigned int width = (unsigned int&)box.mWidth;    
    unsigned int depth = (unsigned int&)box.mDepth;   
    unsigned int height = (unsigned int&)box.mHeight;  
    int minY = (int&)box.mDimensionBottom;            
    auto& blockBuffer = (std::span<::Block const*>&)box.mBlocks;

    int worldOriginX = chunkPos.x * 16;
    int worldOriginZ = chunkPos.z * 16;
    bool chunkIsCleanable = false;

    for (unsigned int x = 0; x < width; ++x) {
        for (unsigned int z = 0; z < depth; ++z) {
            
            // --- STEP 1: Hitung Faktor Tenggelam (Blending) ---
            float rawCont = ChunkDataCache::getContinentalness(chunkPos, x, z);
            
            // Normalisasi nilai Continentalness menjadi 0.0 (Laut) s/d 1.0 (Darat)
            // Ini akan membuat gradasi halus (Slope)
            float sinkFactor = (rawCont - TRANSITION_START) / (TRANSITION_END - TRANSITION_START);
            sinkFactor = clamp(sinkFactor, 0.0f, 1.0f); // Kunci di 0..1

            // Jika sinkFactor 0, berarti ini Laut Dalam Murni -> SKIP
            if (sinkFactor <= 0.001f) {
                continue; 
            }

            // Jika kita disini, berarti area ini adalah Pantai atau Daratan
            chunkIsCleanable = true;
            int hMapIndex = (x * 16) + z;
            
            // Ambil ketinggian asli
            short originalHeight = SEA_SURFACE_Y; 
            if (ZXheights && hMapIndex < ZXheights->size()) {
                originalHeight = (*ZXheights)[hMapIndex];
            }

            // --- STEP 2: Hitung Target Height dengan Blending ---
            // Target dasar laut jika ini adalah daratan penuh
            float noiseY = getSunkenLandNoise(worldOriginX + x, worldOriginZ + z);
            short landTargetY = (short)(MIN_FLOOR_Y + noiseY);

            // Interpolasi (Lerp):
            // Jika sinkFactor kecil (pantai), height dekat ke originalHeight.
            // Jika sinkFactor besar (darat), height dekat ke landTargetY.
            // Namun agar terlihat tenggelam, kita balik logikanya:
            // Darat harus turun JAUH. Pantai turun SEDIKIT.
            
            // Hitung seberapa banyak kita turunkan
            short amountToSink = (short)(MAX_SINK_AMOUNT * sinkFactor);
            
            short newFloorHeight = originalHeight - amountToSink;

            // Pastikan lantai tidak pernah lebih tinggi dari batas air - 2
            if (newFloorHeight > SEA_SURFACE_Y - 2) {
                newFloorHeight = SEA_SURFACE_Y - 2;
            }
            // Pastikan tidak tembus batas bawah
            if (newFloorHeight < MIN_FLOOR_Y) {
                newFloorHeight = MIN_FLOOR_Y;
            }

            // Update Heightmap game
            if (ZXheights && hMapIndex < ZXheights->size()) {
                (*ZXheights)[hMapIndex] = newFloorHeight;
            }

            // --- STEP 3: Material Texturing ---
            float textureVal = noise2D((worldOriginX + x) * 0.04f, (worldOriginZ + z) * 0.04f); 
            const Block* surfaceBlock = sandBlock;
            if (textureVal < 0.4f) surfaceBlock = gravelBlock;
            else if (textureVal > 0.7f) surfaceBlock = clayBlock;

            // --- STEP 4: Cut & Fill (Membersihkan Daratan) ---
            size_t columnOffset = (x * depth + z) * height;
            int maxY = minY + (int)height - 1;

            for (int y = maxY; y >= minY; y--) {
                int localY = y - minY;
                if (localY < 0 || (unsigned int)localY >= height) continue;
                
                size_t index = columnOffset + localY;
                if (index >= blockBuffer.size()) continue;

                if (y < newFloorHeight - 5) break; 

                if (y > SEA_SURFACE_Y) {
                    blockBuffer[index] = airBlock; 
                } 
                else if (y > newFloorHeight) {
                    blockBuffer[index] = waterBlock; 
                }
                else if (y == newFloorHeight) {
                    blockBuffer[index] = surfaceBlock; 
                }
                else if (y > newFloorHeight - 4) {
                    blockBuffer[index] = stoneBlock;
                }
            }
        }
    }
    
    if (chunkIsCleanable) {
        ChunkDataCache::cleanup(chunkPos);
    }
}

static ll::memory::HookRegistrar<Phase1_NoiseHook> mHook1;
static ll::memory::HookRegistrar<Phase2_PrepareHeightsHook> mHook2;

MyMod& MyMod::getInstance() { static MyMod instance; return instance; }
bool MyMod::load() { return true; } bool MyMod::enable() { return true; } bool MyMod::disable() { return true; }
} // namespace my_mod
LL_REGISTER_MOD(my_mod::MyMod, my_mod::MyMod::getInstance());