// Host execution of Xenos draws (D3D12).
//
// First version, enough for the 2D menus:
//   - one render target: everything is drawn into the window's back buffer (no EDRAM model,
//     resolves are ignored), no depth;
//   - auto-indexed draws; triangle lists/strips directly, triangle fans and quad lists through a
//     generated index buffer, rectangle lists expanded on the CPU (4th corner = a + b - c);
//   - shaders: microcode translated by xenos_shader.cpp, all constants from raw register-file
//     constant buffers, texture fetch slot N = descriptor N of the draw's tables;
//   - textures: mip 0 decoded on the CPU (DecodeGuestTexture) with the fetch-constant swizzle
//     applied, cached by description + a sampled content hash;
//   - blending, colour write mask, scissor and the simple alpha-test functions from registers.
#include "runtime.h"
#include "settings.h"
#include "hd_pack.h"
#include "xenos.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

namespace
{
    constexpr uint32_t kSlotsPerDraw = 32;
    constexpr uint32_t kSrvPerFrame = 32768;
    constexpr uint32_t kSamplerHeapSize = 2048;
    constexpr uint64_t kUploadPerFrame = 24ull << 20;   // covers a 4096x4096 BC3 atlas (16 MiB) + draw buffers without transient allocs
    constexpr uint32_t kRawCbSize = 4096 + 32 + 512;     // float4[256], uint4[2], int4[32]
    constexpr uint32_t kSharedCbSize = 20 * 16;
    constexpr float kGameWidth = 1280.0f, kGameHeight = 720.0f;   // the game's frame size

    ID3D12Device* g_dev = nullptr;
    ID3D12RootSignature* g_rootSig = nullptr;
    uint32_t g_frames = 0;

    // Shader-visible heaps: SRVs are a per-frame ring, samplers are deduplicated tables.
    ID3D12DescriptorHeap* g_srvHeap = nullptr;
    ID3D12DescriptorHeap* g_samplerHeap = nullptr;
    ID3D12DescriptorHeap* g_cpuSrvHeap = nullptr;        // non-visible: one SRV per cached texture
    uint32_t g_srvSize = 0, g_samplerSize = 0;
    uint32_t g_cpuSrvNext = kSlotsPerDraw;               // slots 0..31: contiguous dummy texture SRVs
    constexpr uint32_t kCpuSrvCount = 4096;
    std::vector<uint32_t> g_cpuSrvFree;
    uint32_t g_samplerNext = 0;

    struct SamplerKey
    {
        uint32_t slots[kSlotsPerDraw]{};
        bool operator==(const SamplerKey& o) const { return memcmp(slots, o.slots, sizeof(slots)) == 0; }
    };
    struct SamplerKeyHash
    {
        size_t operator()(const SamplerKey& k) const noexcept
        {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < kSlotsPerDraw; i += 2)
            {
                uint64_t v = uint64_t(k.slots[i]) | (uint64_t(k.slots[i + 1]) << 32);
                h = (h ^ v) * 0x100000001B3ull;
            }
            return size_t(h ^ (h >> 32));
        }
    };
    std::unordered_map<SamplerKey, uint32_t, SamplerKeyHash> g_samplerTables;   // packed 32-slot samplers -> heap offset

    struct UploadChunk
    {
        ID3D12Resource* res = nullptr;
        uint8_t* cpu = nullptr;
        uint64_t gpu = 0, cap = 0, used = 0;
    };
    struct FrameResources
    {
        ID3D12Resource* upload = nullptr;
        uint8_t* cpu = nullptr;
        uint64_t gpu = 0, used = 0;
        ID3D12Resource* hdUpload = nullptr;              // persistent reusable staging buffer for paced HD atlas uploads
        uint8_t* hdCpu = nullptr;
        uint64_t hdCap = 0;
        uint32_t srvUsed = 0;
        std::vector<UploadChunk> overflow;               // transient burst chunks freed when slot returns
        std::vector<ID3D12Resource*> release;            // freed when this slot is reused
    };
    std::vector<FrameResources> g_frameRes;

    ID3D12Resource* g_dummyTexture = nullptr;

    struct CachedTexture
    {
        ID3D12Resource* resource = nullptr;
        uint32_t cpuSrv = 0;
        uint32_t guestBytes = 0;
        uint64_t contentId = 0;                          // TextureSnapshot::id this texture was decoded from (0 = live hash)
        uint64_t contentHash = 0;                        // live-memory fallback: sampled hash
        uint64_t lastFrame = 0;
        uint64_t hdToken = 0;                            // in-flight async HD request id (0 = none)
        bool hdAttempted = false;                        // whether HD pack was enabled when cached
        bool isHd = false;                               // true once upgraded to 1.5x HD BC3 atlas
    };
    struct TextureKey
    {
        uint32_t address, width, height, pitch, format, endian, tiled, swizzle;
        bool operator==(const TextureKey& o) const = default;
    };
    struct TextureKeyHash
    {
        size_t operator()(const TextureKey& k) const noexcept
        {
            uint64_t h = uint64_t(k.address) | (uint64_t(k.swizzle) << 32);
            h ^= (uint64_t(k.width) | (uint64_t(k.height) << 16) | (uint64_t(k.pitch) << 32) | (uint64_t(k.format) << 48)) * 0x9E3779B97F4A7C15ull;
            h ^= uint64_t(k.endian | (k.tiled << 2)) * 0xBF58476D1CE4E5B9ull;
            h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 27;
            return size_t(h);
        }
    };
    std::unordered_map<TextureKey, CachedTexture, TextureKeyHash> g_textures;
    std::unordered_map<uint64_t, TextureKey> g_hdPending;
    uint64_t g_nextHdToken = 0;
    uint64_t g_frameCounter = 0;

    struct PsoElemKey
    {
        uint8_t format = 0, slot = 0;
        uint16_t offset = 0;
        bool operator==(const PsoElemKey&) const = default;
    };
    struct PsoKey
    {
        uint64_t vsHash = 0, psHash = 0;
        uint32_t blend = 0;
        uint8_t mask = 0, topo = 0, elemCount = 0, pad = 0;
        PsoElemKey elems[16]{};
        bool operator==(const PsoKey& o) const = default;
    };
    struct PsoKeyHash
    {
        size_t operator()(const PsoKey& k) const noexcept
        {
            uint64_t h = k.vsHash ^ (k.psHash * 0x9E3779B97F4A7C15ull);
            h ^= (uint64_t(k.blend) | (uint64_t(k.mask) << 32) | (uint64_t(k.topo) << 40) | (uint64_t(k.elemCount) << 48)) * 0xBF58476D1CE4E5B9ull;
            for (uint8_t i = 0; i < k.elemCount; i++)
            {
                uint32_t e = uint32_t(k.elems[i].format) | (uint32_t(k.elems[i].slot) << 8) | (uint32_t(k.elems[i].offset) << 16);
                h = (h ^ e) * 0x100000001B3ull;
            }
            return size_t(h ^ (h >> 32));
        }
    };
    std::unordered_map<PsoKey, ID3D12PipelineState*, PsoKeyHash> g_psos;
    std::unordered_map<uint64_t, std::shared_ptr<const TranslatedShader>> g_localShaders;   // render-thread cache
    std::unordered_map<uint64_t, bool> g_loggedSkip;

    // Per-frame consecutive raw-CB deduplication (render thread only).
    const DrawRecord* g_prevDraw = nullptr;
    uint64_t g_prevVsRaw = 0, g_prevPsRaw = 0;

    // ---- EDRAM model ---------------------------------------------------------------------------
    // Xenos draws into on-chip EDRAM and "resolves" (copies) it to textures in memory. Here each
    // EDRAM surface (colour base + pitch) is a host render target, rendered at g_scale host
    // pixels per game pixel (native resolution), and each resolve copies into a host texture
    // keyed by its destination address; texture fetches of that address sample it directly.
    constexpr DXGI_FORMAT kRtFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr uint32_t kRtGameHeight = 1024;    // rows kept per surface, in game pixels
    float g_scale = 1.0f;
    ID3D12DescriptorHeap* g_targetRtvHeap = nullptr;
    uint32_t g_targetRtvSize = 0;
    constexpr uint32_t kTargetRtvCount = 64;
    std::vector<uint32_t> g_targetRtvFree;

    struct HostTarget
    {
        ID3D12Resource* res = nullptr;
        uint32_t gameW = 0, hostW = 0, hostH = 0, rtv = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    };
    std::unordered_map<uint64_t, HostTarget> g_targets;     // (colour base << 32) | pitch

    struct ResolvedTexture
    {
        ID3D12Resource* res = nullptr;
        uint32_t gameW = 0, gameH = 0, hostW = 0, hostH = 0;
        bool swapRB = false;                                // RB_COPY_DEST_INFO dest_swap
        std::unordered_map<uint32_t, uint32_t> srvBySwizzle;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    };
    std::unordered_map<uint32_t, ResolvedTexture> g_resolved;   // physical address -> texture
    std::mutex g_invalidPhysicalLock;
    std::atomic<bool> g_invalidPhysicalPending{ false };
    std::vector<std::pair<uint32_t, uint32_t>> g_invalidPhysical; // [physStart, physEnd) freed or reused by PhysicalAllocator

    ID3D12PipelineState* g_blitPso = nullptr;

    template <class T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

    ID3D12Resource* CreateBuffer(uint64_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = size;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
        return r;
    }

    // Linear allocation from the frame's upload buffer (spilling to a transient overflow chunk on
    // burst frames so draws are never dropped even with compact steady-state upload rings).
    uint8_t* Alloc(FrameResources& f, uint64_t size, uint64_t align, uint64_t& gpuVa)
    {
        uint64_t at = (f.used + align - 1) & ~(align - 1);
        if (at + size <= kUploadPerFrame)
        {
            f.used = at + size;
            gpuVa = f.gpu + at;
            return f.cpu + at;
        }
        if (!f.overflow.empty())
        {
            auto& c = f.overflow.back();
            uint64_t oat = (c.used + align - 1) & ~(align - 1);
            if (oat + size <= c.cap)
            {
                c.used = oat + size;
                gpuVa = c.gpu + oat;
                return c.cpu + oat;
            }
        }
        uint64_t chunkCap = std::max<uint64_t>((size + align + 0xFFFFull) & ~0xFFFFull, 4ull << 20);
        ID3D12Resource* res = CreateBuffer(chunkCap, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!res) return nullptr;
        uint8_t* cpu = nullptr;
        if (FAILED(res->Map(0, nullptr, (void**)&cpu)) || !cpu) { res->Release(); return nullptr; }
        UploadChunk c{ res, cpu, res->GetGPUVirtualAddress(), chunkCap, size };
        f.overflow.push_back(c);
        gpuVa = c.gpu;
        return c.cpu;
    }

    bool CreateRootSignature()
    {
        D3D12_DESCRIPTOR_RANGE ranges[4]{};
        for (int i = 0; i < 3; i++)
        {
            ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[i].NumDescriptors = kSlotsPerDraw;
            ranges[i].BaseShaderRegister = 0;
            ranges[i].RegisterSpace = UINT(i);   // Texture2D, Texture3D, TextureCube arrays
        }
        ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        ranges[3].NumDescriptors = kSlotsPerDraw;
        ranges[3].RegisterSpace = 3;

        D3D12_ROOT_PARAMETER p[9]{};
        auto cbv = [&](int i, UINT reg, D3D12_SHADER_VISIBILITY vis) {
            p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            p[i].Descriptor.ShaderRegister = reg;
            p[i].Descriptor.RegisterSpace = 4;
            p[i].ShaderVisibility = vis;
        };
        cbv(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);   // VertexShaderConstants (empty: no constant table)
        cbv(1, 1, D3D12_SHADER_VISIBILITY_PIXEL);    // PixelShaderConstants (empty)
        cbv(2, 2, D3D12_SHADER_VISIBILITY_ALL);      // SharedConstants
        cbv(3, 3, D3D12_SHADER_VISIBILITY_VERTEX);   // RawShaderConstants (VS register file)
        cbv(4, 3, D3D12_SHADER_VISIBILITY_PIXEL);    // RawShaderConstants (PS register file)
        for (int i = 0; i < 4; i++)
        {
            p[5 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[5 + i].DescriptorTable.NumDescriptorRanges = 1;
            p[5 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
            p[5 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 9;
        rs.pParameters = p;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
        {
            Log("[draw] root signature: %s", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        bool ok = SUCCEEDED(g_dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_rootSig)));
        blob->Release();
        return ok;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE CpuSrv(uint32_t i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_cpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * g_srvSize;
        return h;
    }

    ID3D12Resource* CreateTexture(uint32_t w, uint32_t h, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = format;
        rd.SampleDesc.Count = 1;
        ID3D12Resource* r = nullptr;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
        return r;
    }

    void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
    }

    // ---- Texture uploads ------------------------------------------------------------------
    // Staging comes from the frame's upload ring (a separate buffer only when the ring is full),
    // and a texture whose content changed is re-filled in place when its size and format are
    // unchanged. Movies change their planes every frame: creating and releasing a texture and a
    // staging buffer per plane per frame cost about 15% of the render thread in the intro.
    constexpr D3D12_RESOURCE_STATES kSrvState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    struct Staging { ID3D12Resource* buffer = nullptr; uint64_t offset = 0; uint8_t* cpu = nullptr; };

    bool Stage(FrameResources& f, uint64_t size, Staging& s)
    {
        uint64_t at = (f.used + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        if (at + size <= kUploadPerFrame)
        {
            f.used = at + size;
            s = { f.upload, at, f.cpu + at };
            return true;
        }
        ID3D12Resource* up = CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!up) return false;
        f.release.push_back(up);
        uint8_t* p = nullptr;
        up->Map(0, nullptr, (void**)&p);   // upload heaps may stay mapped
        s = { up, 0, p };
        return true;
    }

    // The texture to copy into: `reuse` when it has this size and format (moved to COPY_DEST),
    // otherwise a new one (created in COPY_DEST).
    ID3D12Resource* CopyTarget(ID3D12GraphicsCommandList* list, ID3D12Resource* reuse, uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool& reused)
    {
        reused = false;
        if (reuse)
        {
            D3D12_RESOURCE_DESC d = reuse->GetDesc();
            if (d.Width == w && d.Height == h && d.Format == fmt)
            {
                Barrier(list, reuse, kSrvState, D3D12_RESOURCE_STATE_COPY_DEST);
                reused = true;
                return reuse;
            }
        }
        return CreateTexture(w, h, fmt);
    }

    void FinishCopy(ID3D12GraphicsCommandList* list, ID3D12Resource* tex, const Staging& s, DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t pitch)
    {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = s.buffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = s.offset;
        src.PlacedFootprint.Footprint = { fmt, w, h, 1, pitch };
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barrier(list, tex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState);
    }

    // Upload RGBA8 texels (copy recorded into `list`).
    ID3D12Resource* UploadTexture(ID3D12GraphicsCommandList* list, FrameResources& f, const std::vector<uint32_t>& rgba, uint32_t w, uint32_t h,
                                  ID3D12Resource* reuse, bool& reused)
    {
        uint32_t pitch = (w * 4 + 255) & ~255u;
        Staging s;
        if (!Stage(f, uint64_t(pitch) * h, s)) return nullptr;
        for (uint32_t y = 0; y < h; y++) memcpy(s.cpu + size_t(y) * pitch, rgba.data() + size_t(y) * w, size_t(w) * 4);
        ID3D12Resource* tex = CopyTarget(list, reuse, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, reused);
        if (!tex) return nullptr;
        FinishCopy(list, tex, s, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, pitch);
        return tex;
    }

    // 8-bit texture (movie planes) uploaded as R8.
    ID3D12Resource* UploadR8Texture(ID3D12GraphicsCommandList* list, FrameResources& f, const GuestTextureInfo& t,
                                    const uint8_t* snapshot, size_t snapshotSize, ID3D12Resource* reuse, bool& reused)
    {
        reused = false;
        if (!GuestR8Uploadable(t)) return nullptr;
        uint32_t pitch = (t.width + 255) & ~255u;
        Staging s;
        if (!Stage(f, uint64_t(pitch) * t.height, s)) return nullptr;
        if (!CopyGuestR8(t, s.cpu, pitch, snapshot, snapshotSize)) return nullptr;
        ID3D12Resource* tex = CopyTarget(list, reuse, t.width, t.height, DXGI_FORMAT_R8_UNORM, reused);
        if (!tex) return nullptr;
        FinishCopy(list, tex, s, DXGI_FORMAT_R8_UNORM, t.width, t.height, pitch);
        return tex;
    }

    constexpr uint64_t kHdUploadSliceBytes = 8ull << 20;   // <= 8 MiB per frame (~1-3 ms) so 36 MiB 6144x6144 atlases never miss a 60 Hz vblank

    struct ActiveHdUpload
    {
        TextureKey key{};
        uint64_t token = 0;
        uint32_t hdWidth = 0, hdHeight = 0;
        uint32_t rowBytes = 0, pitch = 0, totalBlockRows = 0, nextBlockRow = 0;
        std::shared_ptr<const std::vector<uint8_t>> bc3;
        ID3D12Resource* tex = nullptr;
    } g_activeHd;

    bool StageHd(FrameResources& f, uint64_t size, Staging& s)
    {
        if (size > f.hdCap)
        {
            const uint64_t alloc = std::max<uint64_t>(size, kHdUploadSliceBytes);
            ID3D12Resource* up = CreateBuffer(alloc, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!up) return false;
            uint8_t* p = nullptr;
            if (FAILED(up->Map(0, nullptr, (void**)&p))) { up->Release(); return false; }
            if (f.hdUpload) f.release.push_back(f.hdUpload);
            f.hdUpload = up;
            f.hdCpu = p;
            f.hdCap = alloc;
        }
        s = { f.hdUpload, 0, f.hdCpu };
        return true;
    }

    // DXT texture uploaded as BC1/2/3 (no CPU decode, a quarter of the RGBA8 upload or less).
    // Never blocks on HD pack disk I/O or LZ4 decode: uploads the instant 720p BC3 texture right
    // away, and queues a background HD upgrade when `outQueueHd` is set.
    ID3D12Resource* UploadDxtTexture(ID3D12GraphicsCommandList* list, FrameResources& f, const GuestTextureInfo& t,
                                     const uint8_t* snapshot, size_t snapshotSize, ID3D12Resource* reuse, bool& reused,
                                     bool hdWanted, bool& outCanHd)
    {
        reused = false;
        outCanHd = false;
        uint32_t bpb;
        if (!GuestDxtUploadable(t, bpb)) return nullptr;
        DXGI_FORMAT fmt = bpb == 8 ? DXGI_FORMAT_BC1_UNORM : (t.format == 19 || t.format == 53) ? DXGI_FORMAT_BC2_UNORM : DXGI_FORMAT_BC3_UNORM;
        uint32_t bw = t.width / 4, bh = t.height / 4;
        uint32_t pitch = (bw * bpb + 255) & ~255u;
        Staging s;
        if (!Stage(f, uint64_t(pitch) * bh, s)) return nullptr;
        if (!CopyGuestDxtBlocks(t, s.cpu, pitch, snapshot, snapshotSize)) return nullptr;
        ID3D12Resource* tex = CopyTarget(list, reuse, t.width, t.height, fmt, reused);
        if (!tex) return nullptr;
        FinishCopy(list, tex, s, fmt, t.width, t.height, pitch);
        outCanHd = hdWanted && fmt == DXGI_FORMAT_BC3_UNORM && (t.width & 7) == 0 && (t.height & 7) == 0;
        return tex;
    }

    void CreateNativeSrv(ID3D12Resource* tex, uint32_t swizzle, uint32_t cpuSrv)
    {
        UINT map[4];
        for (int ch = 0; ch < 4; ch++)
        {
            uint32_t sw = (swizzle >> (3 * ch)) & 7;
            map[ch] = sw < 4 ? sw : sw == 4 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = tex->GetDesc().Format;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(map[0], map[1], map[2], map[3]);
        sd.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(tex, &sd, CpuSrv(cpuSrv));
    }

    // Stream ready HD BC3 atlases in <= 8 MiB slices per frame so even 36 MiB 6144x6144 uploads
    // never push a frame past its 16.67 ms 60 FPS vblank budget.
    void DrainHdUploads(ID3D12GraphicsCommandList* list, FrameResources& fr)
    {
        if (!peggle2::hd::Wanted())
        {
            const bool hadWork = (g_activeHd.tex != nullptr) || !g_hdPending.empty();
            if (g_activeHd.tex) { fr.release.push_back(g_activeHd.tex); g_activeHd = {}; }
            if (!g_hdPending.empty())
            {
                peggle2::hd::CancelAllAsync();
                g_hdPending.clear();
            }
            if (hadWork)
            {
                for (auto& [k, c] : g_textures)
                {
                    if (c.hdToken)
                    {
                        c.hdToken = 0;
                        c.hdAttempted = false;
                    }
                }
            }
            return;
        }
        if (!g_activeHd.tex)
        {
            peggle2::hd::AsyncResult res;
            while (peggle2::hd::PollAsync(res))
            {
                auto pit = g_hdPending.find(res.token);
                if (pit == g_hdPending.end()) continue;
                TextureKey key = pit->second;
                g_hdPending.erase(pit);

                auto tit = g_textures.find(key);
                if (tit == g_textures.end() || tit->second.hdToken != res.token) continue;
                if (!res.bc3 || res.bc3->empty() || res.hdWidth < 4 || res.hdHeight < 4 ||
                    (res.hdWidth & 3) || (res.hdHeight & 3))
                {
                    tit->second.hdToken = 0;
                    continue;
                }
                const uint32_t hbw = res.hdWidth / 4, hbh = res.hdHeight / 4;
                const uint32_t rowBytes = hbw * 16;
                const uint32_t pitch = (rowBytes + 255) & ~255u;
                if (res.bc3->size() < size_t(rowBytes) * hbh) { tit->second.hdToken = 0; continue; }

                ID3D12Resource* hdTex = CreateTexture(res.hdWidth, res.hdHeight, DXGI_FORMAT_BC3_UNORM);
                if (!hdTex) { tit->second.hdToken = 0; continue; }

                g_activeHd.key = key;
                g_activeHd.token = res.token;
                g_activeHd.hdWidth = res.hdWidth;
                g_activeHd.hdHeight = res.hdHeight;
                g_activeHd.rowBytes = rowBytes;
                g_activeHd.pitch = pitch;
                g_activeHd.totalBlockRows = hbh;
                g_activeHd.nextBlockRow = 0;
                g_activeHd.bc3 = std::move(res.bc3);
                g_activeHd.tex = hdTex;
                break;
            }
        }
        if (!g_activeHd.tex) return;

        auto tit = g_textures.find(g_activeHd.key);
        if (tit == g_textures.end() || tit->second.hdToken != g_activeHd.token)
        {
            fr.release.push_back(g_activeHd.tex);
            g_activeHd = {};
            return;
        }

        const uint32_t maxRows = std::max<uint32_t>(1, uint32_t(kHdUploadSliceBytes / g_activeHd.pitch));
        const uint32_t sliceRows = std::min(maxRows, g_activeHd.totalBlockRows - g_activeHd.nextBlockRow);
        Staging s;
        if (!StageHd(fr, uint64_t(g_activeHd.pitch) * sliceRows, s))
        {
            tit->second.hdToken = 0;
            fr.release.push_back(g_activeHd.tex);
            g_activeHd = {};
            return;
        }
        const uint8_t* srcBase = g_activeHd.bc3->data() + size_t(g_activeHd.nextBlockRow) * g_activeHd.rowBytes;
        if (g_activeHd.pitch == g_activeHd.rowBytes)
            memcpy(s.cpu, srcBase, size_t(sliceRows) * g_activeHd.rowBytes);
        else
            for (uint32_t r = 0; r < sliceRows; ++r)
                memcpy(s.cpu + size_t(r) * g_activeHd.pitch, srcBase + size_t(r) * g_activeHd.rowBytes, g_activeHd.rowBytes);

        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_activeHd.tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = s.buffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = s.offset;
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_BC3_UNORM, g_activeHd.hdWidth, sliceRows * 4, 1, g_activeHd.pitch };
        list->CopyTextureRegion(&dst, 0, g_activeHd.nextBlockRow * 4, 0, &src, nullptr);

        g_activeHd.nextBlockRow += sliceRows;
        if (g_activeHd.nextBlockRow >= g_activeHd.totalBlockRows)
        {
            Barrier(list, g_activeHd.tex, D3D12_RESOURCE_STATE_COPY_DEST, kSrvState);
            if (tit->second.resource) fr.release.push_back(tit->second.resource);
            tit->second.resource = g_activeHd.tex;
            tit->second.hdToken = 0;
            tit->second.isHd = true;
            CreateNativeSrv(g_activeHd.tex, g_activeHd.key.swizzle, tit->second.cpuSrv);
            g_activeHd = {};
        }
    }

    // ---- Textures ------------------------------------------------------------------------------
    // Texture fetch constant (6 dwords, Xenia's xe_gpu_texture_fetch_t):
    //   dword0: clamp_x:3 @10, clamp_y:3 @13, pitch:9 @22 (texels / 32), tiled:1 @31
    //   dword1: format:6, endian:2 @6, base_address:20 @12 (physical >> 12)
    //   dword2: width-1:13, height-1:13 @13
    //   dword3: swizzle:12 @1 (3 bits per component: 0-3 = X-W, 4 = 0, 5 = 1), mag_filter:2 @19, min_filter:2 @21
    bool DescribeTexture(const uint32_t* f, GuestTextureInfo& t)
    {
        uint32_t base = (f[1] >> 12) & 0xFFFFF;
        if (!base) return false;
        t.address = 0xA0000000u | (base << 12);
        t.width = (f[2] & 0x1FFF) + 1;
        t.height = ((f[2] >> 13) & 0x1FFF) + 1;
        t.pitch = ((f[0] >> 22) & 0x1FF) * 32;
        t.tiled = (f[0] >> 31) & 1;
        t.format = f[1] & 0x3F;
        t.endian = (f[1] >> 6) & 3;
        return t.width <= 8192 && t.height <= 8192;
    }

    uint64_t SampleHash(const GuestTextureInfo& t)
    {
        // Cheap change detection: 64 samples of 16 bytes spread over the texture's footprint.
        uint64_t bytes = uint64_t(std::max(t.pitch, t.width)) * t.height * 4;
        if (t.format == 18 || t.format == 52) bytes /= 8;               // DXT1: 0.5 byte/texel
        else if (t.format == 19 || t.format == 20 || t.format == 53 || t.format == 54) bytes /= 4;
        else if (t.format == 2) bytes /= 4;
        else if (t.format == 4 || t.format == 10) bytes /= 2;
        bytes = std::max<uint64_t>(bytes, 16);
        uint64_t h = 1469598103934665603ull;
        for (uint64_t i = 0; i < 64; i++)
        {
            uint64_t at = uint64_t(t.address) + (bytes - 16) * i / 63;
            if (at + 16 > 0xC0000000ull) break;
            const uint8_t* p = GuestPtr(uint32_t(at));
            for (int k = 0; k < 16; k++) { h ^= p[k]; h *= 1099511628211ull; }
        }
        return h;
    }

    // Decoded BGRA -> the format's native components (x, y, z, w), then the fetch swizzle.
    void ApplySwizzle(std::vector<uint32_t>& px, uint32_t format, uint32_t swizzle)
    {
        // Each output channel is a byte of the decoded BGRA texel or a constant: work the
        // mapping out once (format's component order, then the fetch swizzle), apply it per texel.
        bool dxt = format == 18 || format == 19 || format == 20 || format == 52 || format == 53 || format == 54;
        enum { B = 0, G = 1, R = 2, A = 3, Zero = 4, One = 5 };
        int n[4];
        if (dxt || format == 4) { n[0] = R; n[1] = G; n[2] = B; n[3] = A; }        // DXT, 5_6_5
        else if (format == 6 || format == 26) { n[0] = B; n[1] = G; n[2] = R; n[3] = A; }   // 8_8_8_8 / 16_16_16_16: x = first component
        else if (format == 2) { n[0] = R; n[1] = Zero; n[2] = Zero; n[3] = One; }   // 8
        else if (format == 10) { n[0] = R; n[1] = A; n[2] = Zero; n[3] = One; }     // 8_8
        else { n[0] = R; n[1] = G; n[2] = B; n[3] = A; }
        int shift[4];
        uint32_t constant = 0, keep = 0;
        for (int c = 0; c < 4; c++)
        {
            uint32_t sw = (swizzle >> (3 * c)) & 7;
            int src = sw < 4 ? n[sw] : (sw == 4 ? Zero : One);
            shift[c] = -1;
            if (src == One) constant |= 0xFFu << (8 * c);
            else if (src != Zero) { shift[c] = src; keep |= 1u << c; }
        }
        for (uint32_t& p : px)
        {
            uint32_t o = constant;
            for (int c = 0; c < 4; c++)
                if (keep & (1u << c)) o |= ((p >> (8 * shift[c])) & 0xFFu) << (8 * c);
            p = o;   // R8G8B8A8
        }
    }

    uint32_t AllocCpuSrv()
    {
        if (!g_cpuSrvFree.empty()) { uint32_t i = g_cpuSrvFree.back(); g_cpuSrvFree.pop_back(); return i; }
        return g_cpuSrvNext < kCpuSrvCount ? g_cpuSrvNext++ : 0;
    }

    // SRV of a resolved texture as the fetch constant sees it: the resolve's red/blue swap,
    // then the fetch swizzle, both as a component mapping.
    uint32_t ResolvedSrv(ResolvedTexture& r, uint32_t swizzle)
    {
        auto it = r.srvBySwizzle.find(swizzle);
        if (it != r.srvBySwizzle.end()) return it->second;
        uint32_t idx = AllocCpuSrv();
        if (!idx) return 0;
        UINT map[4];
        for (int c = 0; c < 4; c++)
        {
            uint32_t sw = (swizzle >> (3 * c)) & 7;
            if (sw == 4) map[c] = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
            else if (sw == 5 || sw > 5) map[c] = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
            else map[c] = (r.swapRB && sw < 3) ? 2 - sw : sw;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = kRtFormat;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(map[0], map[1], map[2], map[3]);
        sd.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(r.res, &sd, CpuSrv(idx));
        r.srvBySwizzle[swizzle] = idx;
        return idx;
    }

    // CPU SRV index for the texture in fetch slot `f` (0 = dummy).
    uint32_t TextureFor(ID3D12GraphicsCommandList* list, FrameResources& fr, const uint32_t* f,
                        const std::shared_ptr<const TextureSnapshot>& snap)
    {
        GuestTextureInfo t{};
        if (!DescribeTexture(f, t)) return 0;
        uint32_t swizzle = (f[3] >> 1) & 0xFFF;
        auto rit = g_resolved.find(t.address & 0x1FFFFFFFu);
        if (rit != g_resolved.end()) return ResolvedSrv(rit->second, swizzle);
        TextureKey key{ t.address, t.width, t.height, t.pitch, t.format, t.endian, t.tiled, swizzle };
        // Decode from the snapshot taken at record time (falls back to live memory if a static
        // snapshot's byte copy was already released into a 0-byte {address, id} cache token).
        const bool hasSnap = snap && snap->address == t.address && snap->id != 0;
        const uint64_t snapId = hasSnap ? snap->id : 0;
        const bool hdWanted = peggle2::hd::Wanted();
        auto it = g_textures.find(key);
        if (it != g_textures.end() && it->second.hdAttempted == hdWanted &&
            (hasSnap ? it->second.contentId == snapId : (it->second.contentId == 0 && it->second.contentHash == SampleHash(t))))
        {
            it->second.lastFrame = g_frameCounter;
            return it->second.cpuSrv;
        }
        // DXT and 8-bit: upload the data as it is; the fetch swizzle becomes the view's mapping
        // (decoded DXT texels are x, y, z, w = R, G, B, A, as ApplySwizzle maps them; an R8 view
        // reads x = the byte, y = z = 0, w = 1, as ApplySwizzle's format-2 mapping does).
        ID3D12Resource* reuse = it != g_textures.end() ? it->second.resource : nullptr;
        bool reused = false, native = false, canHd = false;
        const uint8_t* snapData = (hasSnap && !snap->data.empty()) ? snap->data.data() : nullptr;
        size_t snapSize = (hasSnap && !snap->data.empty()) ? snap->data.size() : 0;
        ID3D12Resource* tex = UploadDxtTexture(list, fr, t, snapData, snapSize, reuse, reused, hdWanted, canHd);
        if (!tex) tex = UploadR8Texture(list, fr, t, snapData, snapSize, reuse, reused);
        if (tex) native = true;
        else
        {
            static std::vector<uint32_t> px;   // render thread only: kept to avoid a large allocation per upload
            if (!DecodeGuestTexture(t, px, snapData, snapSize))
            {
                static int logged = 0;
                if (logged++ < 20) Log("[draw] texture format %u (%ux%u) not decoded", t.format, t.width, t.height);
                return 0;
            }
            ApplySwizzle(px, t.format, swizzle);
            tex = UploadTexture(list, fr, px, t.width, t.height, reuse, reused);
            if (px.capacity() > (1u << 20)) std::vector<uint32_t>().swap(px);
        }
        if (!tex) return 0;
        CachedTexture& c = g_textures[key];
        if (!c.resource)
        {
            c.cpuSrv = AllocCpuSrv();
            if (!c.cpuSrv)
            {
                // The upload already references this texture in the command list.
                fr.release.push_back(tex);
                g_textures.erase(key);
                return 0;
            }
        }
        else if (!reused) fr.release.push_back(c.resource);
        if (c.hdToken)
        {
            g_hdPending.erase(c.hdToken);
            c.hdToken = 0;
        }
        c.resource = tex;
        GuestTextureFootprint(t, c.guestBytes);
        c.contentId = snapId;
        c.contentHash = hasSnap ? 0 : SampleHash(t);
        c.lastFrame = g_frameCounter;
        c.hdAttempted = hdWanted;
        c.isHd = false;
        if (native) CreateNativeSrv(tex, swizzle, c.cpuSrv);
        else g_dev->CreateShaderResourceView(tex, nullptr, CpuSrv(c.cpuSrv));

        // Queue async background HD atlas untile/hash & LZ4 decode (zero render-thread stall).
        if (canHd)
        {
            const uint32_t rowBytes = (t.width / 4) * 16;
            const size_t rawBytes = size_t(rowBytes) * (t.height / 4);
            const bool linearNative = !t.tiled && t.endian == 0 && (!t.pitch || t.pitch == t.width);
            uint64_t tok = ++g_nextHdToken;
            bool queued = false;
            if (linearNative && snapData && snapSize >= rawBytes)
            {
                queued = peggle2::hd::RequestAsync(tok, t.width, t.height, snap, snapData, rawBytes);
            }
            else if (snapData && snapSize > 0)
            {
                queued = peggle2::hd::RequestAsyncGuest(tok, t, snap, snapData, snapSize);
            }
            else
            {
                std::vector<uint8_t> linear(rawBytes);
                if (CopyGuestDxtBlocks(t, linear.data(), rowBytes, snapData, snapSize))
                    queued = peggle2::hd::RequestAsyncOwned(tok, t.width, t.height, std::move(linear));
            }
            if (queued)
            {
                c.hdToken = tok;
                g_hdPending[tok] = key;
            }
        }
        return c.cpuSrv;
    }

    // Compact 32-bit key for one sampler slot: [0..1] mag/min linear, [2..4] U, [5..7] V, [8..10] W, [11..15] aniso.
    constexpr uint32_t kDefaultPointSampler = (2u << 2) | (2u << 5) | (2u << 8) | (1u << 11);   // clamp/clamp/clamp, point, aniso 1
    constexpr uint32_t kDefaultLinearSampler = 3u | (2u << 2) | (2u << 5) | (2u << 8) | (1u << 11);

    uint32_t PackSampler(const uint32_t* f, int anisoSetting)
    {
        uint32_t linearMag = (((f[3] >> 19) & 3) == 1) ? 1u : 0u;
        uint32_t linearMin = (((f[3] >> 21) & 3) == 1) ? 1u : 0u;
        uint32_t u = (f[0] >> 10) & 7, v = (f[0] >> 13) & 7, w = (f[0] >> 16) & 7;
        uint32_t aniso = (anisoSetting > 1 && linearMin && linearMag) ? uint32_t(std::min(anisoSetting, 16)) : 1u;
        return linearMag | (linearMin << 1) | (u << 2) | (v << 5) | (w << 8) | (aniso << 11);
    }

    D3D12_SAMPLER_DESC UnpackSampler(uint32_t p)
    {
        auto mode = [](uint32_t m) {
            switch (m)
            {
            case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
            case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
            case 6: case 7: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            }
        };
        D3D12_SAMPLER_DESC s{};
        bool linearMag = (p & 1) != 0, linearMin = (p & 2) != 0;
        uint32_t aniso = (p >> 11) & 0x1F;
        if (aniso > 1 && linearMin && linearMag)
        {
            s.Filter = D3D12_FILTER_ANISOTROPIC;
            s.MaxAnisotropy = aniso;
        }
        else
        {
            s.Filter = linearMin ? (linearMag ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT)
                                 : (linearMag ? D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT);
            s.MaxAnisotropy = 1;
        }
        s.AddressU = mode((p >> 2) & 7);
        s.AddressV = mode((p >> 5) & 7);
        s.AddressW = mode((p >> 8) & 7);
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        s.MaxLOD = D3D12_FLOAT32_MAX;
        return s;
    }

    // Offset of a 32-entry sampler table in the sampler heap (deduplicated, persistent).
    uint32_t SamplerTable(const SamplerKey& key)
    {
        auto it = g_samplerTables.find(key);
        if (it != g_samplerTables.end()) return it->second;
        if (g_samplerNext + kSlotsPerDraw > kSamplerHeapSize) { g_samplerTables.clear(); g_samplerNext = 0; }
        uint32_t at = g_samplerNext;
        g_samplerNext += kSlotsPerDraw;
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_samplerHeap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < kSlotsPerDraw; i++)
        {
            D3D12_SAMPLER_DESC desc = UnpackSampler(key.slots[i]);
            D3D12_CPU_DESCRIPTOR_HANDLE hi = h;
            hi.ptr += SIZE_T(at + i) * g_samplerSize;
            g_dev->CreateSampler(&desc, hi);
        }
        g_samplerTables[key] = at;
        return at;
    }

    // ---- Vertex formats ----------------------------------------------------------------------
    DXGI_FORMAT VertexDxgi(const XVertexElement& e, uint32_t& bytes)
    {
        bool s = e.isSigned, i = e.isInteger;
        switch (e.format)
        {
        case 6:  bytes = 4;  return i ? (s ? DXGI_FORMAT_R8G8B8A8_SINT : DXGI_FORMAT_R8G8B8A8_UINT) : (s ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM);
        case 7:  bytes = 4;  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 25: bytes = 4;  return i ? (s ? DXGI_FORMAT_R16G16_SINT : DXGI_FORMAT_R16G16_UINT) : (s ? DXGI_FORMAT_R16G16_SNORM : DXGI_FORMAT_R16G16_UNORM);
        case 26: bytes = 8;  return i ? (s ? DXGI_FORMAT_R16G16B16A16_SINT : DXGI_FORMAT_R16G16B16A16_UINT) : (s ? DXGI_FORMAT_R16G16B16A16_SNORM : DXGI_FORMAT_R16G16B16A16_UNORM);
        case 31: bytes = 4;  return DXGI_FORMAT_R16G16_FLOAT;
        case 32: bytes = 8;  return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 33: bytes = 4;  return s ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32_UINT;
        case 34: bytes = 8;  return s ? DXGI_FORMAT_R32G32_SINT : DXGI_FORMAT_R32G32_UINT;
        case 35: bytes = 16; return s ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_UINT;
        case 36: bytes = 4;  return DXGI_FORMAT_R32_FLOAT;
        case 37: bytes = 8;  return DXGI_FORMAT_R32G32_FLOAT;
        case 38: bytes = 16; return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case 57: bytes = 12; return DXGI_FORMAT_R32G32B32_FLOAT;
        default: bytes = 4;  return DXGI_FORMAT_UNKNOWN;
        }
    }

    // d = a + b - c for one vertex element (rectangle lists): float32 and 8/16-bit unorm.
    void CombineElement(uint8_t* d, const uint8_t* a, const uint8_t* b, const uint8_t* c, const XVertexElement& e, uint32_t bytes)
    {
        bool isFloat = e.format == 36 || e.format == 37 || e.format == 38 || e.format == 57;
        if (isFloat)
        {
            for (uint32_t k = 0; k < bytes / 4; k++)
            {
                float fa, fb, fc;
                memcpy(&fa, a + 4 * k, 4); memcpy(&fb, b + 4 * k, 4); memcpy(&fc, c + 4 * k, 4);
                float r = fa + fb - fc;
                memcpy(d + 4 * k, &r, 4);
            }
        }
        else if (e.format == 6 && !e.isInteger && !e.isSigned)
        {
            for (uint32_t k = 0; k < 4; k++) d[k] = uint8_t(std::clamp(int(a[k]) + int(b[k]) - int(c[k]), 0, 255));
        }
        else if ((e.format == 25 || e.format == 26) && !e.isSigned)
        {
            for (uint32_t k = 0; k < bytes / 2; k++)
            {
                uint16_t ua, ub, uc;
                memcpy(&ua, a + 2 * k, 2); memcpy(&ub, b + 2 * k, 2); memcpy(&uc, c + 2 * k, 2);
                uint16_t r = uint16_t(std::clamp(int(ua) + int(ub) - int(uc), 0, 65535));
                memcpy(d + 2 * k, &r, 2);
            }
        }
        else memcpy(d, b, bytes);   // unsupported: copy a neighbour
    }

    // ---- Pipeline state ---------------------------------------------------------------------
    D3D12_BLEND BlendFactor(uint32_t f)
    {
        switch (f)
        {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 4: return D3D12_BLEND_SRC_COLOR;
        case 5: return D3D12_BLEND_INV_SRC_COLOR;
        case 6: return D3D12_BLEND_SRC_ALPHA;
        case 7: return D3D12_BLEND_INV_SRC_ALPHA;
        case 8: return D3D12_BLEND_DEST_COLOR;
        case 9: return D3D12_BLEND_INV_DEST_COLOR;
        case 10: return D3D12_BLEND_DEST_ALPHA;
        case 11: return D3D12_BLEND_INV_DEST_ALPHA;
        case 12: case 14: return D3D12_BLEND_BLEND_FACTOR;
        case 13: case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
        default: return D3D12_BLEND_ONE;
        }
    }
    D3D12_BLEND AlphaFactor(uint32_t f)
    {
        D3D12_BLEND b = BlendFactor(f);
        switch (b)   // colour factors are not allowed for alpha
        {
        case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA;
        case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
        case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA;
        case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
        default: return b;
        }
    }
    D3D12_BLEND_OP BlendOp(uint32_t op)
    {
        switch (op)
        {
        case 1: return D3D12_BLEND_OP_SUBTRACT;
        case 2: return D3D12_BLEND_OP_MIN;
        case 3: return D3D12_BLEND_OP_MAX;
        case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
        default: return D3D12_BLEND_OP_ADD;
        }
    }

    ID3D12PipelineState* PipelineFor(const DrawRecord& d, const TranslatedShader& vs, const TranslatedShader& ps,
                                     const D3D12_INPUT_ELEMENT_DESC* layout, size_t layoutCount, D3D12_PRIMITIVE_TOPOLOGY_TYPE topo)
    {
        uint32_t blend = d.Reg(xreg::RB_BLENDCONTROL0), mask = d.Reg(xreg::RB_COLOR_MASK) & 0xF;
        PsoKey key{};
        key.vsHash = d.vsHash;
        key.psHash = d.psHash;
        key.blend = blend;
        key.mask = uint8_t(mask);
        key.topo = uint8_t(topo);
        key.elemCount = uint8_t(std::min<size_t>(layoutCount, 16));
        for (uint8_t i = 0; i < key.elemCount; i++)
            key.elems[i] = { uint8_t(layout[i].Format), uint8_t(layout[i].InputSlot), uint16_t(layout[i].AlignedByteOffset) };
        auto it = g_psos.find(key);
        if (it != g_psos.end()) return it->second;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rootSig;
        pd.VS = { vs.dxil.data(), vs.dxil.size() };
        pd.PS = { ps.dxil.data(), ps.dxil.size() };
        auto& rt = pd.BlendState.RenderTarget[0];
        uint32_t cs = blend & 0x1F, cop = (blend >> 5) & 7, cd = (blend >> 8) & 0x1F;
        uint32_t as = (blend >> 16) & 0x1F, aop = (blend >> 21) & 7, ad = (blend >> 24) & 0x1F;
        rt.BlendEnable = !(cs == 1 && cd == 0 && cop == 0 && as == 1 && ad == 0 && aop == 0);
        rt.SrcBlend = BlendFactor(cs);
        rt.DestBlend = BlendFactor(cd);
        rt.BlendOp = BlendOp(cop);
        rt.SrcBlendAlpha = AlphaFactor(as);
        rt.DestBlendAlpha = AlphaFactor(ad);
        rt.BlendOpAlpha = BlendOp(aop);
        rt.RenderTargetWriteMask = UINT8(mask);
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = FALSE;
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.InputLayout = { layout, UINT(layoutCount) };
        pd.PrimitiveTopologyType = topo;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = kRtFormat;
        pd.SampleDesc.Count = 1;
        ID3D12PipelineState* pso = nullptr;
        HRESULT hr = g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        if (FAILED(hr))
            Log("[draw] PSO for vs %016llX ps %016llX failed (0x%08X)", (unsigned long long)d.vsHash, (unsigned long long)d.psHash, uint32_t(hr));
        else
            Log("[draw] PSO #%zu: vs %016llX ps %016llX blend 0x%08X mask 0x%X topology %d, %zu inputs", g_psos.size() + 1,
                (unsigned long long)d.vsHash, (unsigned long long)d.psHash, blend, mask, int(topo), layoutCount);
        g_psos[key] = pso;   // null on failure: don't retry every frame
        return pso;
    }

    const TranslatedShader* CachedShader(uint64_t hash, bool pixel, const std::vector<uint32_t>& code)
    {
        auto it = g_localShaders.find(hash);
        if (it != g_localShaders.end()) return it->second.get();
        auto sh = TranslateShader(hash, pixel, code);
        g_localShaders[hash] = sh;
        return sh.get();
    }

    void SkipOnce(uint64_t key, const char* why, const DrawRecord& d)
    {
        if (g_loggedSkip[key]) return;
        g_loggedSkip[key] = true;
        Log("[draw] skipping draws (vs %016llX ps %016llX prim %u): %s", (unsigned long long)d.vsHash, (unsigned long long)d.psHash, d.prim, why);
    }

    float AsFloat(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

    // Execute one draw. Returns false if it was skipped.
    bool ExecuteDraw(ID3D12GraphicsCommandList* list, FrameResources& fr, const DrawRecord& d, const HostTarget& rt)
    {
        if (!d.vsCode || !d.psCode || !d.numIndices) return false;
        uint32_t colorControl = d.Reg(xreg::RB_COLORCONTROL);
        bool alphaTest = (colorControl >> 3) & 1;
        uint32_t alphaFunc = colorControl & 7;
        if (alphaTest && alphaFunc == 0) return false;           // alpha test "never"
        if ((d.Reg(xreg::RB_COLOR_MASK) & 0xF) == 0) return false; // no colour writes (depth-only)

        const TranslatedShader* vs = CachedShader(d.vsHash, false, *d.vsCode);
        const TranslatedShader* ps = CachedShader(d.psHash, true, *d.psCode);
        if (!vs || !ps) { SkipOnce(d.vsHash ^ d.psHash, "shader translation failed", d); return false; }

        // Primitive type -> topology (+ generated indices / expanded vertices).
        D3D12_PRIMITIVE_TOPOLOGY topo;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE topoType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        uint32_t n = d.numIndices;
        static std::vector<uint16_t> indices;   // render thread only: reused across draws
        indices.clear();
        bool rectList = false;
        switch (d.prim)
        {
        case 4: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        case 6: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case 5:   // triangle fan
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 1; i + 1 < n; i++) { indices.push_back(0); indices.push_back(uint16_t(i)); indices.push_back(uint16_t(i + 1)); }
            break;
        case 13:  // quad list
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t q = 0; q + 3 < n; q += 4)
                for (uint32_t k : { 0u, 1u, 2u, 0u, 2u, 3u }) indices.push_back(uint16_t(q + k));
            break;
        case 8: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; rectList = true; break;
        default: SkipOnce(d.prim * 0x9E3779B97F4A7C15ull, "unsupported primitive type", d); return false;
        }

        // Input layout: one input slot per vertex fetch constant used (stack arrays, max 16 elements).
        const auto& elements = vs->info.vertexElements;
        if (elements.size() > 16) return false;
        D3D12_INPUT_ELEMENT_DESC layout[16];
        uint32_t slotOf[16], elementBytes[16], streamIndex[16], strides[16];
        size_t layoutCount = 0, streamCount = 0;
        for (size_t i = 0; i < elements.size(); i++)
        {
            const auto& e = elements[i];
            uint32_t bytes;
            DXGI_FORMAT fmt = VertexDxgi(e, bytes);
            if (fmt == DXGI_FORMAT_UNKNOWN) { SkipOnce(d.vsHash + e.format, "unsupported vertex format", d); return false; }
            uint32_t s = 0;
            for (; s < d.streams.size(); s++) if (d.streams[s].fetchSlot == e.fetchSlot) break;
            if (s == d.streams.size()) return false;
            uint32_t slot = 0;
            for (; slot < streamCount; slot++) if (streamIndex[slot] == s) break;
            if (slot == streamCount) { streamIndex[streamCount] = s; strides[streamCount] = e.strideDwords * 4; ++streamCount; }
            slotOf[i] = slot;
            elementBytes[i] = bytes;
            static const char* kTexcoord = "TEXCOORD";
            layout[layoutCount++] = { kTexcoord, e.semanticIndex, fmt, slot, e.offsetDwords * 4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
        }

        // Vertex buffers (rect lists: 3 vertices -> 6, adding the 4th corner).
        uint32_t drawVertices = rectList ? (n / 3) * 6 : n;
        D3D12_VERTEX_BUFFER_VIEW views[16];
        for (size_t slot = 0; slot < streamCount; slot++)
        {
            const auto& src = d.streams[streamIndex[slot]].data;
            uint32_t stride = std::max<uint32_t>(strides[slot], 4);
            uint64_t size = uint64_t(stride) * drawVertices;
            uint64_t va;
            uint8_t* dst = Alloc(fr, size, 16, va);
            if (!dst) return false;
            if (!rectList)
            {
                uint64_t copy = std::min<uint64_t>(size, src.size());
                memcpy(dst, src.data(), copy);
                if (copy < size) memset(dst + copy, 0, size - copy);
            }
            else
            {
                // Diagonal from element 0 of this draw (assumed position, float32 x/y).
                const auto& e0 = elements[0];
                const auto& s0 = d.streams[streamIndex[slotOf[0]]].data;
                uint32_t stride0 = e0.strideDwords * 4;
                for (uint32_t r = 0; r + 2 < n; r += 3)
                {
                    auto vtx = [&](const std::vector<uint8_t>& s, uint32_t st, uint32_t i) -> const uint8_t* {
                        size_t at = size_t(st) * (r + i);
                        static const uint8_t zero[64] = {};
                        return at + st <= s.size() ? s.data() + at : zero;
                    };
                    float x[3], y[3];
                    for (uint32_t i = 0; i < 3; i++)
                    {
                        const uint8_t* p = vtx(s0, stride0, i) + e0.offsetDwords * 4;
                        if (e0.format == 37 || e0.format == 38 || e0.format == 57) { memcpy(&x[i], p, 4); memcpy(&y[i], p + 4, 4); }
                        else { x[i] = float(i == 1); y[i] = float(i == 2); }
                    }
                    auto dist = [&](int a, int b) { return (x[a] - x[b]) * (x[a] - x[b]) + (y[a] - y[b]) * (y[a] - y[b]); };
                    int a = 1, b = 2, c = 0;   // default: v0 is the corner
                    if (dist(0, 1) >= dist(0, 2) && dist(0, 1) >= dist(1, 2)) { a = 0; b = 1; c = 2; }
                    else if (dist(0, 2) >= dist(1, 2)) { a = 0; b = 2; c = 1; }
                    const uint8_t* va_ = vtx(src, stride, a);
                    const uint8_t* vb = vtx(src, stride, b);
                    const uint8_t* vc = vtx(src, stride, c);
                    uint8_t* out = dst + size_t(r / 3) * 6 * stride;
                    memcpy(out + 0 * stride, va_, stride);
                    memcpy(out + 1 * stride, vc, stride);
                    memcpy(out + 2 * stride, vb, stride);
                    memcpy(out + 3 * stride, va_, stride);
                    memcpy(out + 4 * stride, vb, stride);
                    uint8_t* vd = out + 5 * stride;
                    memcpy(vd, va_, stride);
                    for (size_t i = 0; i < elements.size(); i++)
                    {
                        if (slotOf[i] != slot) continue;
                        uint32_t off = elements[i].offsetDwords * 4;
                        if (off + elementBytes[i] > stride) continue;
                        CombineElement(vd + off, va_ + off, vb + off, vc + off, elements[i], elementBytes[i]);
                    }
                }
            }
            views[slot] = { va, UINT(size), stride };
        }

        // Constants: raw register files per stage, shared constants.
        auto rawCb = [&](const uint32_t* consts) -> uint64_t {
            uint64_t va;
            uint8_t* p = Alloc(fr, kRawCbSize, 256, va);
            if (!p) return 0;
            memcpy(p, consts, 4096);
            memcpy(p + 4096, d.bools, 32);
            int32_t* loops = (int32_t*)(p + 4096 + 32);
            for (uint32_t i = 0; i < 32; i++)
            {
                uint32_t l = d.loops[i];
                loops[i * 4 + 0] = int32_t(l & 0xFF);              // count
                loops[i * 4 + 1] = int32_t((l >> 8) & 0xFF);       // start
                loops[i * 4 + 2] = int32_t(int8_t((l >> 16) & 0xFF));   // step
                loops[i * 4 + 3] = 0;
            }
            return va;
        };
        bool sameBoolsLoops = g_prevDraw && memcmp(d.bools, g_prevDraw->bools, sizeof(d.bools)) == 0 &&
                              memcmp(d.loops, g_prevDraw->loops, sizeof(d.loops)) == 0;
        uint64_t vsRaw = (sameBoolsLoops && g_prevVsRaw && memcmp(d.vsConsts, g_prevDraw->vsConsts, sizeof(d.vsConsts)) == 0)
            ? g_prevVsRaw : rawCb(d.vsConsts);
        uint64_t psRaw = (sameBoolsLoops && g_prevPsRaw && memcmp(d.psConsts, g_prevDraw->psConsts, sizeof(d.psConsts)) == 0)
            ? g_prevPsRaw : rawCb(d.psConsts);
        g_prevDraw = &d;
        g_prevVsRaw = vsRaw;
        g_prevPsRaw = psRaw;
        uint64_t sharedVa;
        uint8_t* shared = Alloc(fr, 512, 256, sharedVa);
        if (!vsRaw || !psRaw || !shared) return false;
        memset(shared, 0, 512);
        uint32_t vte = d.Reg(xreg::PA_CL_VTE_CNTL);
        float vp[6];
        for (int i = 0; i < 6; i++) vp[i] = AsFloat(d.Reg(xreg::PA_CL_VPORT_XSCALE + i));
        float* c16 = (float*)(shared + 16 * 16);
        float* c17 = (float*)(shared + 17 * 16);
        float* c18 = (float*)(shared + 18 * 16);
        float* c19 = (float*)(shared + 19 * 16);
        (void)c16;   // g_Booleans, g_SwappedTexcoords, g_HalfPixelOffset: 0
        uint32_t spec = 0;
        float alphaRef = AsFloat(d.Reg(xreg::RB_ALPHA_REF));
        if (alphaTest && (alphaFunc == 4 || alphaFunc == 6)) spec |= 2;   // SPEC_CONSTANT_ALPHA_TEST: clip(a - ref)
        c17[0] = alphaFunc == 4 ? alphaRef + 1.0f / 512.0f : alphaRef;
        memcpy(&c17[1], &spec, 4);
        memcpy(&c17[2], &vte, 4);
        c18[0] = (vte & 1) ? vp[0] : 1.0f;   // x scale
        c18[1] = (vte & 4) ? vp[2] : 1.0f;   // y scale
        c18[2] = (vte & 2) ? vp[1] : 0.0f;   // x offset
        c18[3] = (vte & 8) ? vp[3] : 0.0f;   // y offset
        // PA_SU_VTX_CNTL pix_center (bit 0): 0 = Direct3D 9 convention, pixel centres on integer
        // coordinates (fullscreen quads span -0.5..W-0.5). Host pixel centres are at +0.5, so
        // shift by half a pixel, or the last row and column are never covered.
        if (!(d.Reg(0x2302) & 1)) { c18[2] += 0.5f; c18[3] += 0.5f; }
        c19[0] = 2.0f / float(rt.gameW);   // surface pixels -> NDC (viewport = whole surface)
        c19[1] = -2.0f / float(kRtGameHeight);
        c19[2] = -1.0f;
        c19[3] = 1.0f;

        // Descriptor tables: fill all 32 slots with contiguous dummy SRVs in one copy, then
        // overwrite only the slots actually sampled by the VS/PS.
        if (fr.srvUsed + kSlotsPerDraw > kSrvPerFrame) return false;
        uint32_t srvBase = uint32_t(&fr - g_frameRes.data()) * kSrvPerFrame + fr.srvUsed;
        fr.srvUsed += kSlotsPerDraw;
        D3D12_CPU_DESCRIPTOR_HANDLE srvDstBase = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        srvDstBase.ptr += SIZE_T(srvBase) * g_srvSize;
        g_dev->CopyDescriptorsSimple(kSlotsPerDraw, srvDstBase, CpuSrv(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        SamplerKey smpKey;
        for (uint32_t s = 0; s < kSlotsPerDraw; s++) smpKey.slots[s] = kDefaultPointSampler;
        uint32_t used = ps->info.textureSlotMask | vs->info.textureSlotMask;
        int anisoSetting = GetSettings().anisotropy;
        for (uint32_t m = used; m; m &= m - 1)
        {
            uint32_t s = uint32_t(std::countr_zero(m));
            const uint32_t* f = d.fetch + s * 6;
            uint32_t cpu = TextureFor(list, fr, f, d.textures[s]);
            if (cpu != 0)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE dst = srvDstBase;
                dst.ptr += SIZE_T(s) * g_srvSize;
                g_dev->CopyDescriptorsSimple(1, dst, CpuSrv(cpu), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            smpKey.slots[s] = PackSampler(f, anisoSetting);
        }
        uint32_t samplerBase = SamplerTable(smpKey);

        ID3D12PipelineState* pso = PipelineFor(d, *vs, *ps, layout, layoutCount, topoType);
        if (!pso) return false;

        // Scissor: PA_SC_WINDOW_SCISSOR_TL/BR (x bits 0-14, y bits 16-30).
        uint32_t tl = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_TL), br = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_BR);
        D3D12_RECT sc{ LONG(tl & 0x7FFF), LONG((tl >> 16) & 0x7FFF), LONG(br & 0x7FFF), LONG((br >> 16) & 0x7FFF) };
        if (sc.right <= sc.left || sc.bottom <= sc.top) sc = { 0, 0, LONG(rt.gameW), LONG(kRtGameHeight) };
        sc = { LONG(std::floor(sc.left * g_scale)), LONG(std::floor(sc.top * g_scale)),
               LONG(std::ceil(sc.right * g_scale)), LONG(std::ceil(sc.bottom * g_scale)) };
        sc.right = std::min<LONG>(sc.right, rt.hostW);
        sc.bottom = std::min<LONG>(sc.bottom, rt.hostH);
        if (sc.right <= sc.left || sc.bottom <= sc.top) return false;

        list->SetPipelineState(pso);
        list->SetGraphicsRootConstantBufferView(0, vsRaw);
        list->SetGraphicsRootConstantBufferView(1, psRaw);
        list->SetGraphicsRootConstantBufferView(2, sharedVa);
        list->SetGraphicsRootConstantBufferView(3, vsRaw);
        list->SetGraphicsRootConstantBufferView(4, psRaw);
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        srvGpu.ptr += UINT64(srvBase) * g_srvSize;
        D3D12_GPU_DESCRIPTOR_HANDLE smpGpu = g_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        smpGpu.ptr += UINT64(samplerBase) * g_samplerSize;
        list->SetGraphicsRootDescriptorTable(5, srvGpu);
        list->SetGraphicsRootDescriptorTable(6, srvGpu);
        list->SetGraphicsRootDescriptorTable(7, srvGpu);
        list->SetGraphicsRootDescriptorTable(8, smpGpu);
        float blendFactor[4] = { AsFloat(d.Reg(0x2105)), AsFloat(d.Reg(0x2106)), AsFloat(d.Reg(0x2107)), AsFloat(d.Reg(0x2108)) };
        list->OMSetBlendFactor(blendFactor);
        list->RSSetScissorRects(1, &sc);
        list->IASetPrimitiveTopology(topo);
        if (streamCount > 0) list->IASetVertexBuffers(0, UINT(streamCount), views);
        if (!indices.empty())
        {
            uint64_t iva;
            uint8_t* ip = Alloc(fr, indices.size() * 2, 16, iva);
            if (!ip) return false;
            memcpy(ip, indices.data(), indices.size() * 2);
            D3D12_INDEX_BUFFER_VIEW ib{ iva, UINT(indices.size() * 2), DXGI_FORMAT_R16_UINT };
            list->IASetIndexBuffer(&ib);
            list->DrawIndexedInstanced(UINT(indices.size()), 1, 0, 0, 0);
        }
        else list->DrawInstanced(drawVertices, 1, 0, 0);
        return true;
    }

    ID3D12Resource* CreateTarget(uint32_t w, uint32_t h, bool renderTarget, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = kRtFormat;
        rd.SampleDesc.Count = 1;
        rd.Flags = renderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        D3D12_CLEAR_VALUE cv{ kRtFormat, { 0, 0, 0, 1 } };
        ID3D12Resource* r = nullptr;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, renderTarget ? &cv : nullptr, IID_PPV_ARGS(&r)))) return nullptr;
        return r;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE TargetRtv(uint32_t i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_targetRtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * g_targetRtvSize;
        return h;
    }

    void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES& state, D3D12_RESOURCE_STATES to)
    {
        if (state == to) return;
        Barrier(list, r, state, to);
        state = to;
    }

    // The host surface a draw renders to: RB_SURFACE_INFO pitch (bits 0-13), RB_COLOR_INFO base (bits 0-11).
    HostTarget* TargetFor(ID3D12GraphicsCommandList* list, const DrawRecord& d)
    {
        uint32_t pitch = d.Reg(xreg::RB_SURFACE_INFO) & 0x3FFF;
        if (!pitch || pitch > 4096) pitch = 1280;
        uint32_t base = d.Reg(xreg::RB_COLOR_INFO) & 0xFFF;
        uint64_t key = (uint64_t(base) << 32) | pitch;
        HostTarget& t = g_targets[key];
        if (!t.res)
        {
            if (g_targetRtvFree.empty()) { g_targets.erase(key); return nullptr; }
            t.rtv = g_targetRtvFree.back();
            g_targetRtvFree.pop_back();
            t.gameW = pitch;
            t.hostW = uint32_t(std::ceil(pitch * g_scale));
            t.hostH = uint32_t(std::ceil(kRtGameHeight * g_scale));
            t.res = CreateTarget(t.hostW, t.hostH, true, D3D12_RESOURCE_STATE_RENDER_TARGET);
            t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (!t.res) { g_targetRtvFree.push_back(t.rtv); g_targets.erase(key); return nullptr; }
            g_dev->CreateRenderTargetView(t.res, nullptr, TargetRtv(t.rtv));
            const float black[4] = { 0, 0, 0, 1 };
            list->ClearRenderTargetView(TargetRtv(t.rtv), black, 0, nullptr);
            Log("[draw] surface base %u pitch %u -> host target %ux%u", base, pitch, t.hostW, t.hostH);
        }
        return &t;
    }

    void Bind(ID3D12GraphicsCommandList* list, HostTarget& t)
    {
        Transition(list, t.res, t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = TargetRtv(t.rtv);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{ 0, 0, float(t.gameW) * g_scale, float(kRtGameHeight) * g_scale, 0, 1 };
        list->RSSetViewports(1, &vp);
    }

    // Pitch includes row padding and the copy scissor can also be rounded up.
    // Normalized UVs must span the sampled width (e.g. 810, not 816 or 832).
    uint32_t SampledWidth(const DrawList& draws, size_t start, uint32_t dest, uint32_t pitch, uint32_t height)
    {
        for (size_t i = start; i < draws.size(); ++i)
        {
            const DrawRecord& next = *draws[i];
            uint32_t mode = next.Reg(0x2208) & 7;
            if (mode == 6 && (next.Reg(0x2319) & 0x1FFFF000u) == dest) break;
            if (mode != 4) continue;
            for (uint32_t m = next.textureSlotMask; m; m &= m - 1)
            {
                const uint32_t* f = next.fetch + std::countr_zero(m) * 6;
                if ((f[1] & 0x1FFFF000u) != dest) continue;
                GuestTextureInfo t{};
                if (DescribeTexture(f, t) && t.pitch == pitch && t.height == height &&
                    ((t.width + 31u) & ~31u) == pitch)
                    return t.width;
            }
        }
        if (auto it = g_resolved.find(dest); it != g_resolved.end() &&
            it->second.gameH == height && ((it->second.gameW + 31u) & ~31u) == pitch)
            return it->second.gameW;
        return pitch;
    }

    // Resolve (RB_MODECONTROL copy): copy the scissor rectangle of the current surface into the
    // texture at RB_COPY_DEST_BASE. RB_COPY_CONTROL: source select bits 0-2 (4 = depth);
    // RB_COPY_DEST_PITCH: pitch bits 0-13, height 16-29; RB_COPY_DEST_INFO: dest_swap bit 24.
    bool Resolve(ID3D12GraphicsCommandList* list, FrameResources& fr, const DrawList& draws, size_t index, uint32_t frontBuffer)
    {
        const DrawRecord& d = *draws[index];
        uint32_t control = d.Reg(0x2318);
        if ((control & 7) >= 4) return false;   // depth resolves: not modelled
        uint32_t dest = d.Reg(0x2319) & 0x1FFFF000u;
        uint32_t pitchReg = d.Reg(0x231A), info = d.Reg(0x231B);
        uint32_t dw = pitchReg & 0x3FFF, dh = (pitchReg >> 16) & 0x3FFF;
        if (!dest || !dw || !dh) return false;
        if (dest != frontBuffer) dw = SampledWidth(draws, index + 1, dest, dw, dh);
        HostTarget* src = TargetFor(list, d);
        if (!src) return false;
        uint32_t tl = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_TL), br = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_BR);
        uint32_t x0 = tl & 0x7FFF, y0 = (tl >> 16) & 0x7FFF, x1 = br & 0x7FFF, y1 = (br >> 16) & 0x7FFF;
        if (x1 <= x0 || y1 <= y0) { x0 = y0 = 0; x1 = dw; y1 = dh; }
        x1 = std::min({ x1, dw, src->gameW });
        y1 = std::min({ y1, dh, kRtGameHeight });
        if (x1 <= x0 || y1 <= y0) return false;

        ResolvedTexture& r = g_resolved[dest];
        uint32_t hw = uint32_t(std::ceil(dw * g_scale)), hh = uint32_t(std::ceil(dh * g_scale));
        if (!r.res || r.hostW != hw || r.hostH != hh)
        {
            if (r.res) fr.release.push_back(r.res);
            for (auto& [sw, idx] : r.srvBySwizzle) g_cpuSrvFree.push_back(idx);
            r.srvBySwizzle.clear();
            r.res = CreateTarget(hw, hh, false, D3D12_RESOURCE_STATE_COPY_DEST);
            r.state = D3D12_RESOURCE_STATE_COPY_DEST;
            r.gameW = dw; r.gameH = dh; r.hostW = hw; r.hostH = hh;
            if (!r.res) { g_resolved.erase(dest); return false; }
            Log("[draw] resolve target %08X: %ux%u (host %ux%u)", dest, dw, dh, hw, hh);
        }
        bool swap = (info >> 24) & 1;
        if (swap != r.swapRB)
        {
            r.swapRB = swap;
            for (auto& [sw, idx] : r.srvBySwizzle) g_cpuSrvFree.push_back(idx);
            r.srvBySwizzle.clear();
        }
        Transition(list, src->res, src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(list, r.res, r.state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_BOX box{ UINT(x0 * g_scale), UINT(y0 * g_scale), 0,
                       std::min<UINT>(UINT(std::ceil(x1 * g_scale)), std::min(src->hostW, hw)),
                       std::min<UINT>(UINT(std::ceil(y1 * g_scale)), std::min(src->hostH, hh)), 1 };
        if (box.right > box.left && box.bottom > box.top)
        {
            D3D12_TEXTURE_COPY_LOCATION dl{}, sl{};
            dl.pResource = r.res;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sl.pResource = src->res;
            sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dl, box.left, box.top, 0, &sl, &box);
        }
        Transition(list, r.res, r.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Bind(list, *src);
        return true;
    }

    // ---- Present: scale a texture into the back buffer's game area ---------------------------
    bool CreateBlitPso()
    {
        static const char* kVs =
            "cbuffer Blit : register(b2, space4) { float4 g_Uv; };\n"
            "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "V main(uint id : SV_VertexID) { V o; float2 p = float2((id << 1) & 2, id & 2);\n"
            "  o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = p * g_Uv.xy; return o; }\n";
        static const char* kPs =
            "Texture2D<float4> g_Tex[] : register(t0, space0);\n"
            "SamplerState g_Smp[] : register(s0, space3);\n"
            "cbuffer Blit : register(b2, space4) { float4 g_Uv; float4 g_Texel; };\n"
            "float3 At(float2 uv) { return g_Tex[0].SampleLevel(g_Smp[0], uv, 0).rgb; }\n"
            "float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            "  float3 c = At(uv);\n"
            "  if (g_Texel.z == 0) return float4(c, 1);\n"
            "  float2 t = g_Texel.xy;\n"
            "  float lm = Luma(c);\n"
            "  float ln = Luma(At(uv + float2(0, -t.y))), ls = Luma(At(uv + float2(0, t.y)));\n"
            "  float le = Luma(At(uv + float2(t.x, 0))), lw = Luma(At(uv + float2(-t.x, 0)));\n"
            "  float lo = min(lm, min(min(ln, ls), min(le, lw))), hi = max(lm, max(max(ln, ls), max(le, lw)));\n"
            "  if (hi - lo < max(0.04, hi * 0.15)) return float4(c, 1);\n"
            "  float a = Luma(At(uv + float2(-t.x, -t.y))), b = Luma(At(uv + float2(t.x, -t.y)));\n"
            "  float d = Luma(At(uv + float2(-t.x, t.y))), e = Luma(At(uv + float2(t.x, t.y)));\n"
            "  float2 dir = float2((d + e) - (a + b), (a + d) - (b + e));\n"
            "  float bias = max((a + b + d + e) * 0.03, 1.0 / 128.0);\n"
            "  dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + bias), -6.0, 6.0) * t;\n"
            "  float3 near = 0.5 * (At(uv - dir / 6.0) + At(uv + dir / 6.0));\n"
            "  float3 wide = 0.5 * near + 0.25 * (At(uv - dir * 0.5) + At(uv + dir * 0.5));\n"
            "  float lw2 = Luma(wide);\n"
            "  return float4((lw2 < lo || lw2 > hi) ? near : wide, 1);\n"
            "}\n";
        std::vector<uint8_t> vs, ps;
        std::string err;
        if (!CompileHlsl(kVs, L"vs_6_0", vs, err) || !CompileHlsl(kPs, L"ps_6_0", ps, err))
        {
            Log("[draw] blit shader: %s", err.c_str());
            return false;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_rootSig;
        pd.VS = { vs.data(), vs.size() };
        pd.PS = { ps.data(), ps.size() };
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        pd.SampleDesc.Count = 1;
        return SUCCEEDED(g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_blitPso)));
    }

    void Blit(ID3D12GraphicsCommandList* list, FrameResources& fr, ID3D12Resource* tex, float u, float v,
              size_t rtvHandle, const float area[4])
    {
        if (!g_blitPso || fr.srvUsed + kSlotsPerDraw > kSrvPerFrame) return;
        uint32_t srvBase = uint32_t(&fr - g_frameRes.data()) * kSrvPerFrame + fr.srvUsed;
        fr.srvUsed += kSlotsPerDraw;
        D3D12_CPU_DESCRIPTOR_HANDLE dst = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        dst.ptr += SIZE_T(srvBase) * g_srvSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = kRtFormat;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(tex, &sd, dst);
        SamplerKey smpKey;
        for (uint32_t s = 0; s < kSlotsPerDraw; s++) smpKey.slots[s] = kDefaultLinearSampler;
        uint32_t smpBase = SamplerTable(smpKey);
        uint64_t cbVa;
        float* cb = (float*)Alloc(fr, 256, 256, cbVa);
        if (!cb) return;
        cb[0] = u; cb[1] = v; cb[2] = cb[3] = 0;
        // FXAA (launcher setting): texel size of the source for the edge pass.
        D3D12_RESOURCE_DESC td = tex->GetDesc();
        cb[4] = 1.0f / float(td.Width);
        cb[5] = 1.0f / float(td.Height);
        cb[6] = GetSettings().fxaa ? 1.0f : 0.0f;
        cb[7] = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{ rtvHandle };
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{ area[0], area[1], area[2], area[3], 0, 1 };
        list->RSSetViewports(1, &vp);
        D3D12_RECT sc{ LONG(area[0]), LONG(area[1]), LONG(area[0] + area[2] + 0.5f), LONG(area[1] + area[3] + 0.5f) };
        list->RSSetScissorRects(1, &sc);
        list->SetPipelineState(g_blitPso);
        list->SetGraphicsRootConstantBufferView(2, cbVa);
        D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        srvGpu.ptr += UINT64(srvBase) * g_srvSize;
        D3D12_GPU_DESCRIPTOR_HANDLE smpGpu = g_samplerHeap->GetGPUDescriptorHandleForHeapStart();
        smpGpu.ptr += UINT64(smpBase) * g_samplerSize;
        list->SetGraphicsRootDescriptorTable(5, srvGpu);
        list->SetGraphicsRootDescriptorTable(8, smpGpu);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
    }

    // Drop all surfaces and resolved textures (scale change); resources freed with the frame slot.
    void ResetEdram(FrameResources& fr)
    {
        for (auto& [k, t] : g_targets) { fr.release.push_back(t.res); g_targetRtvFree.push_back(t.rtv); }
        g_targets.clear();
        for (auto& [a, r] : g_resolved)
        {
            fr.release.push_back(r.res);
            for (auto& [sw, idx] : r.srvBySwizzle) g_cpuSrvFree.push_back(idx);
        }
        g_resolved.clear();
    }
}

bool DrawInit(ID3D12Device* device, uint32_t framesInFlight)
{
    g_dev = device;
    g_frames = framesInFlight;
    if (!CreateRootSignature()) return false;
    g_srvSize = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_samplerSize = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSrvPerFrame * framesInFlight;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_srvHeap)))) return false;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    hd.NumDescriptors = kSamplerHeapSize;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_samplerHeap)))) return false;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kCpuSrvCount;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_cpuSrvHeap)))) return false;

    const bool preallocHd = peggle2::hd::PackExists();
    g_frameRes.resize(framesInFlight);
    for (auto& f : g_frameRes)
    {
        f.upload = CreateBuffer(kUploadPerFrame, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!f.upload) return false;
        f.upload->Map(0, nullptr, (void**)&f.cpu);
        f.gpu = f.upload->GetGPUVirtualAddress();
        if (preallocHd)
        {
            constexpr uint64_t kHdStaging = kHdUploadSliceBytes;
            f.hdUpload = CreateBuffer(kHdStaging, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (f.hdUpload)
            {
                if (SUCCEEDED(f.hdUpload->Map(0, nullptr, (void**)&f.hdCpu))) f.hdCap = kHdStaging;
                else { f.hdUpload->Release(); f.hdUpload = nullptr; }
            }
        }
    }
    // Dummy texture (1x1 opaque white) for unused fetch slots: an SRV with no resource would
    // also work for 2D, but a real one keeps Texture3D/Cube views of the slot harmless.
    g_dummyTexture = CreateTexture(1, 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
    sd.Texture2D.MipLevels = 1;
    for (uint32_t i = 0; i < kSlotsPerDraw; i++)
        g_dev->CreateShaderResourceView(g_dummyTexture, &sd, CpuSrv(i));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = kTargetRtvCount;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_targetRtvHeap)))) return false;
    g_targetRtvSize = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (uint32_t i = kTargetRtvCount; i-- > 0;) g_targetRtvFree.push_back(i);
    if (!CreateBlitPso()) return false;
    Log("[draw] D3D12 draw translation ready");
    return true;
}

uint32_t DrawFrame(ID3D12GraphicsCommandList* list, size_t rtvHandle, uint32_t rtW, uint32_t rtH, const float area[4], const DrawList& draws, uint32_t frontBuffer, uint32_t frameSlot)
{
    if (!g_rootSig || frameSlot >= g_frameRes.size()) return 0;
    FrameResources& fr = g_frameRes[frameSlot];
    for (auto* r : fr.release) r->Release();
    fr.release.clear();
    for (auto& c : fr.overflow) c.res->Release();
    fr.overflow.clear();
    fr.used = 0;
    fr.srvUsed = 0;
    g_prevDraw = nullptr;
    g_prevVsRaw = g_prevPsRaw = 0;
    ++g_frameCounter;

    // Evict stale EDRAM resolve targets before recording draws so a newly allocated regular
    // texture at that address is never shadowed. Regular textures are evicted after draws
    // (only if unused by this frame) so an in-flight frame holding a 0-byte snapshot token
    // never misses the cache and falls back to freed guest memory.
    std::vector<std::pair<uint32_t, uint32_t>> invalidRanges;
    if (g_invalidPhysicalPending.load(std::memory_order_acquire))
    {
        {
            std::lock_guard<std::mutex> g(g_invalidPhysicalLock);
            invalidRanges.swap(g_invalidPhysical);
            g_invalidPhysicalPending.store(false, std::memory_order_release);
        }
        if (!g_resolved.empty())
        {
            for (auto it = g_resolved.begin(); it != g_resolved.end();)
            {
                uint32_t dest = it->first;
                bool hit = false;
                for (auto [r0, r1] : invalidRanges)
                    if (dest >= r0 && dest < r1) { hit = true; break; }
                if (hit)
                {
                    if (it->second.res) fr.release.push_back(it->second.res);
                    for (auto& [sw, idx] : it->second.srvBySwizzle) g_cpuSrvFree.push_back(idx);
                    it = g_resolved.erase(it);
                }
                else ++it;
            }
        }
    }

    static bool dummyReady = false;
    if (!dummyReady)
    {
        Barrier(list, g_dummyTexture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dummyReady = true;
    }

    // Apply at most 1 pre-decoded background HD atlas upload per frame (zero render-thread stall).
    DrainHdUploads(list, fr);

    // Native resolution: surfaces are rendered at the back buffer's scale (at least 1), or at the
    // launcher's render resolution if that is higher (supersampling, filtered down at present).
    float scale = std::max({ 1.0f, area[2] / kGameWidth, float(std::clamp(GetSettings().renderScale, 1, 4)) });
    if (std::fabs(scale - g_scale) > 0.001f)
    {
        ResetEdram(fr);
        g_scale = scale;
        Log("[draw] render scale %.2f", g_scale);
    }
    (void)rtW; (void)rtH;

    ID3D12DescriptorHeap* heaps[] = { g_srvHeap, g_samplerHeap };
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(g_rootSig);

    // PEGGLE2_DUMP_FRAME=<n>: log the render state of every draw of host frame n (debugging aid).
    static const uint64_t dumpFrame = getenv("PEGGLE2_DUMP_FRAME") ? strtoull(getenv("PEGGLE2_DUMP_FRAME"), nullptr, 10) : 0;
    if (g_frameCounter == dumpFrame)
    {
        Log("[dump] frame %llu: %zu draws", (unsigned long long)g_frameCounter, draws.size());
        for (size_t k = 0; k < draws.size(); k++)
        {
            const DrawRecord& d = *draws[k];
            char tex[400] = "";
            size_t at = 0;
            for (uint32_t s = 0; s < 32 && at < sizeof(tex) - 60; s++)
            {
                const uint32_t* f = d.fetch + s * 6;
                if ((f[0] & 3) == 3 || !(f[1] >> 12)) continue;
                at += snprintf(tex + at, sizeof(tex) - at, " t%u=%05X/%ux%u/f%u/p%u/%s/e%u/s%03X", s, f[1] >> 12, (f[2] & 0x1FFF) + 1,
                               ((f[2] >> 13) & 0x1FFF) + 1, f[1] & 0x3F, ((f[0] >> 22) & 0x1FF) * 32, (f[0] >> 31) ? "T" : "L",
                               (f[1] >> 6) & 3, (f[3] >> 1) & 0xFFF);
            }
            Log("[dump] %3zu mode %u surf %08X color %08X copy %08X %08X %08X %08X clr %08X %08X %08X %08X win %08X %08X prim %u n %u vs %04llX ps %04llX%s",
                k, d.Reg(0x2208) & 7, d.Reg(0x2000), d.Reg(0x2001), d.Reg(0x2318), d.Reg(0x2319), d.Reg(0x231A), d.Reg(0x231B),
                d.Reg(0x231C), d.Reg(0x231D), d.Reg(0x231E), d.Reg(0x231F), d.Reg(0x2080), d.Reg(0x2082), d.prim, d.numIndices,
                (unsigned long long)(d.vsHash >> 48), (unsigned long long)(d.psHash >> 48), tex);
        }
    }

    // RB_MODECONTROL edram mode: 4 colour+depth, 5 depth only, 6 copy (resolve).
    uint32_t executed = 0;
    HostTarget* bound = nullptr;
    for (size_t i = 0; i < draws.size(); ++i)
    {
        const DrawRecord& d = *draws[i];
        uint32_t mode = d.Reg(0x2208) & 7;
        if (mode == 6)
        {
            if (Resolve(list, fr, draws, i, frontBuffer)) executed++;
            bound = TargetFor(list, d);   // Resolve re-binds its source surface
            continue;
        }
        if (mode != 4) continue;
        HostTarget* t = TargetFor(list, d);
        if (!t) continue;
        if (t != bound || t->state != D3D12_RESOURCE_STATE_RENDER_TARGET) { Bind(list, *t); bound = t; }
        if (ExecuteDraw(list, fr, d, *t)) executed++;
    }
    g_prevDraw = nullptr;
    g_prevVsRaw = g_prevPsRaw = 0;

    // Present the texture VdSwap displays (else the widest surface), scaled into the game area.
    auto front = frontBuffer ? g_resolved.find(frontBuffer) : g_resolved.end();
    if (front != g_resolved.end() && front->second.res)
    {
        auto& r = front->second;
        Transition(list, r.res, r.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Blit(list, fr, r.res, std::min(1.0f, kGameWidth / r.gameW), std::min(1.0f, kGameHeight / r.gameH), rtvHandle, area);
    }
    else
    {
        HostTarget* widest = nullptr;
        for (auto& [k, t] : g_targets) if (!widest || t.gameW > widest->gameW) widest = &t;
        if (widest)
        {
            Transition(list, widest->res, widest->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Blit(list, fr, widest->res, std::min(1.0f, kGameWidth / widest->gameW), kGameHeight / kRtGameHeight, rtvHandle, area);
        }
    }

    if (!invalidRanges.empty())
    {
        const size_t before = g_textures.size();
        for (auto it = g_textures.begin(); it != g_textures.end();)
        {
            if (it->second.lastFrame >= g_frameCounter) { ++it; continue; }
            const uint32_t start = it->first.address & 0x1FFFFFFFu;
            const uint64_t end = uint64_t(start) + std::max(1u, it->second.guestBytes);
            bool hit = false;
            for (auto [lo, hi] : invalidRanges)
                if (start < hi && end > lo) { hit = true; break; }
            if (!hit) { ++it; continue; }
            if (it->second.hdToken) g_hdPending.erase(it->second.hdToken);
            fr.release.push_back(it->second.resource);
            g_cpuSrvFree.push_back(it->second.cpuSrv);
            it = g_textures.erase(it);
        }
        if (before != g_textures.size() && getenv("PEGGLE2_CACHE_STATS"))
            Log("[draw] physical invalidation evicted %zu textures (%zu cached)", before - g_textures.size(), g_textures.size());
    }

    // Drop idle non-HD textures after ~10 s; keep HD atlases resident for ~2 minutes
    // (physical invalidation still frees them immediately when the game unloads a level)
    // to prevent mid-level re-upload stutters for fever/powerup/UI atlases.
    if ((g_frameCounter % 600) == 0)
    {
        for (auto it = g_textures.begin(); it != g_textures.end();)
        {
            const uint64_t maxIdle = it->second.isHd ? 7200ull : 600ull;
            if (g_frameCounter - it->second.lastFrame > maxIdle)
            {
                if (it->second.hdToken) g_hdPending.erase(it->second.hdToken);
                fr.release.push_back(it->second.resource);
                g_cpuSrvFree.push_back(it->second.cpuSrv);
                it = g_textures.erase(it);
            }
            else ++it;
        }
    }
    return executed;
}

void DrawInvalidatePhysical(uint32_t physBase, uint32_t size)
{
    if (!size) return;
    uint32_t lo = physBase & 0x1FFFFFFFu;
    uint64_t hi64 = uint64_t(lo) + size;
    uint32_t hi = hi64 > 0x20000000ull ? 0x20000000u : uint32_t(hi64);
    std::lock_guard<std::mutex> g(g_invalidPhysicalLock);
    g_invalidPhysical.emplace_back(lo, hi);
    g_invalidPhysicalPending.store(true, std::memory_order_release);
}
