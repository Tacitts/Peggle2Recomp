// Host execution of Xenos draws on Vulkan 1.1 (Linux + macOS via MoltenVK).
// Uses core Vulkan 1.0/1.1 features only (dynamic UBOs + fixed 32-slot descriptor arrays,
// no VK_KHR_buffer_device_address or unbounded descriptor indexing) for maximum portability.
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "hd_pack.h"
#include "xenos.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
    // 16 slots match Xbox 360 D3D9 pixel sampler slots (s0..s15) AND stay within Metal /
    // MoltenVK's guaranteed 16-sampler per-stage hardware limit even without Argument Buffers.
    constexpr uint32_t kSlotsPerDraw = 16;
    constexpr uint64_t kUboPerFrame = 4ull << 20;        // dedicated dynamic UBO ring per frame slot
    constexpr uint64_t kUploadPerFrame = 12ull << 20;    // vertex/index/texture staging ring (fits 4 MiB HD slice + frame draws without overflow)
    constexpr uint32_t kRawCbSize = 4096 + 32 + 512;     // float4[256], uint4[2], int4[32]
    constexpr uint32_t kSharedCbSize = 512;
    constexpr float kGameWidth = 1280.0f, kGameHeight = 720.0f;
    constexpr VkFormat kRtFormat = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr uint32_t kRtGameHeight = 1024;
    constexpr uint32_t kMaxTexSetsPerFrame = 1024;
    constexpr uint32_t kHdUploadSliceRows = 256;         // 256 block-rows = 1024 px rows (~4 MiB max slice/frame)

    VkPhysicalDevice g_phys = VK_NULL_HANDLE;
    VkDevice g_dev = VK_NULL_HANDLE;
    VkQueue g_queue = VK_NULL_HANDLE;
    VkRenderPass g_swapPass = VK_NULL_HANDLE;
    VkRenderPass g_rtPass = VK_NULL_HANDLE;
    VkRenderPass g_rtClearPass = VK_NULL_HANDLE;
    uint32_t g_frames = 0;
    uint64_t g_minUboAlign = 256;
    uint64_t g_copyAlign = 16;
    bool g_hasBC = false;
    bool g_hasAniso = false;
    float g_maxAniso = 1.0f;

    VkDescriptorSetLayout g_uboSetLayout = VK_NULL_HANDLE;   // set 0: 3 dynamic UBOs (shared, vsRaw, psRaw)
    VkDescriptorSetLayout g_texSetLayout = VK_NULL_HANDLE;   // set 1: 32 sampled images + 32 samplers
    VkPipelineLayout g_pipeLayout = VK_NULL_HANDLE;
    VkDescriptorPool g_uboPool = VK_NULL_HANDLE;

    VkPipeline g_blitPipe = VK_NULL_HANDLE;

    struct VkBuf
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint8_t* cpu = nullptr;
        uint64_t cap = 0, used = 0;
    };

    struct VkTex
    {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        uint32_t w = 0, h = 0;
    };

    struct DeferredFree
    {
        VkImage img = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
        VkBuffer buf = VK_NULL_HANDLE;
    };

    struct FrameResources
    {
        VkBuf ubo;
        VkBuf upload;
        VkDescriptorSet uboSet = VK_NULL_HANDLE;
        VkDescriptorPool texPool = VK_NULL_HANDLE;
        uint32_t texSetsUsed = 0;
        std::vector<VkBuf> overflow;
        std::vector<DeferredFree> release;
    };
    std::vector<FrameResources> g_frameRes;

    VkTex g_dummyTex;
    VkSampler g_defaultPointSampler = VK_NULL_HANDLE;
    VkSampler g_defaultLinearSampler = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, VkSampler> g_samplers;

    struct CachedTexture
    {
        VkTex tex;
        uint32_t guestBytes = 0;
        uint64_t contentId = 0;
        uint64_t contentHash = 0;
        uint64_t lastFrame = 0;
        uint64_t hdToken = 0;
        bool hdAttempted = false;
        bool isHd = false;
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

    struct ActiveHdUpload
    {
        TextureKey key{};
        uint64_t token = 0;
        VkTex tex;
        std::shared_ptr<const std::vector<uint8_t>> bc3;
        uint32_t hdW = 0, hdH = 0, rowBytes = 0, totalBlockRows = 0, nextBlockRow = 0;
    } g_activeHd;

    struct HostTarget
    {
        VkTex tex;
        VkFramebuffer fb = VK_NULL_HANDLE;
        uint32_t gameW = 0, hostW = 0, hostH = 0;
        bool needsClear = true;
    };
    std::unordered_map<uint64_t, HostTarget> g_targets;

    struct ResolvedTexture
    {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t gameW = 0, gameH = 0, hostW = 0, hostH = 0;
        bool swapRB = false;
        std::unordered_map<uint32_t, VkImageView> viewBySwizzle;
    };
    std::unordered_map<uint32_t, ResolvedTexture> g_resolved;

    float g_scale = 1.0f;
    std::mutex g_invalidPhysicalLock;
    std::atomic<bool> g_invalidPhysicalPending{ false };
    std::vector<std::pair<uint32_t, uint32_t>> g_invalidPhysical;

    struct PsoElem
    {
        uint32_t fmt = 0;
        uint16_t offset = 0, stride = 0;
        uint8_t slot = 0, loc = 0;
        bool operator==(const PsoElem& o) const = default;
    };
    struct PsoKey
    {
        uint64_t vsHash = 0, psHash = 0;
        uint32_t blend = 0;
        uint8_t mask = 0, topo = 0, elemCount = 0;
        std::array<PsoElem, 16> elems{};
        bool operator==(const PsoKey& o) const = default;
    };
    struct PsoKeyHash
    {
        size_t operator()(const PsoKey& k) const noexcept
        {
            uint64_t h = k.vsHash ^ (k.psHash * 0x9E3779B97F4A7C15ull);
            h ^= (uint64_t(k.blend) | (uint64_t(k.mask) << 32) | (uint64_t(k.topo) << 40) | (uint64_t(k.elemCount) << 48)) * 0xBF58476D1CE4E5B9ull;
            for (uint32_t i = 0; i < k.elemCount && i < 16; ++i)
            {
                const auto& e = k.elems[i];
                uint64_t w = uint64_t(e.fmt) | (uint64_t(e.offset) << 32) | (uint64_t(e.stride) << 48);
                uint64_t w2 = uint64_t(e.slot) | (uint64_t(e.loc) << 8);
                h ^= (w ^ (w2 * 0x94D049BB133111EBull)) * 0x9E3779B97F4A7C15ull;
                h = (h << 13) | (h >> 51);
            }
            h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 27;
            return size_t(h);
        }
    };
    std::unordered_map<PsoKey, VkPipeline, PsoKeyHash> g_psos;
    std::unordered_map<uint64_t, std::shared_ptr<const TranslatedShader>> g_localShaders;
    std::unordered_map<uint64_t, VkShaderModule> g_shaderModules;
    std::unordered_map<uint64_t, bool> g_loggedSkip;

    const DrawRecord* g_prevDraw = nullptr;
    uint32_t g_prevVsRawOff = 0, g_prevPsRawOff = 0;
    bool g_prevRawValid = false;
    HostTarget* g_activePass = nullptr;

    uint32_t FindMemType(uint32_t typeBits, VkMemoryPropertyFlags props)
    {
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
                return i;
        return 0;
    }

    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, VkBuf& out)
    {
        out = {};
        VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(g_dev, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(g_dev, out.buf, &req);
        VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemType(req.memoryTypeBits, props);
        if (vkAllocateMemory(g_dev, &ai, nullptr, &out.mem) != VK_SUCCESS)
        {
            vkDestroyBuffer(g_dev, out.buf, nullptr);
            out = {};
            return false;
        }
        vkBindBufferMemory(g_dev, out.buf, out.mem, 0);
        if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        {
            void* p = nullptr;
            if (vkMapMemory(g_dev, out.mem, 0, size, 0, &p) != VK_SUCCESS)
            {
                vkDestroyBuffer(g_dev, out.buf, nullptr);
                vkFreeMemory(g_dev, out.mem, nullptr);
                out = {};
                return false;
            }
            out.cpu = static_cast<uint8_t*>(p);
        }
        out.cap = size;
        out.used = 0;
        return true;
    }

    void DestroyBuf(VkBuf& b)
    {
        if (b.cpu && b.mem) { vkUnmapMemory(g_dev, b.mem); b.cpu = nullptr; }
        if (b.buf) { vkDestroyBuffer(g_dev, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { vkFreeMemory(g_dev, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
        b.cap = b.used = 0;
    }

    void DeferFreeTex(FrameResources& fr, VkTex& t)
    {
        if (t.view || t.img || t.mem)
        {
            fr.release.push_back({ t.img, t.view, t.mem, VK_NULL_HANDLE, VK_NULL_HANDLE });
            t = {};
        }
    }

    uint8_t* AllocUbo(FrameResources& fr, uint32_t size, uint32_t& outOffset)
    {
        uint64_t at = (fr.ubo.used + g_minUboAlign - 1) & ~(g_minUboAlign - 1);
        if (at + size > fr.ubo.cap) return nullptr;
        fr.ubo.used = at + size;
        outOffset = uint32_t(at);
        return fr.ubo.cpu + at;
    }

    uint8_t* AllocUpload(FrameResources& fr, uint64_t size, uint64_t align, VkBuffer& outBuf, uint64_t& outOffset)
    {
        uint64_t at = (fr.upload.used + align - 1) & ~(align - 1);
        if (at + size <= fr.upload.cap)
        {
            fr.upload.used = at + size;
            outBuf = fr.upload.buf;
            outOffset = at;
            return fr.upload.cpu + at;
        }
        if (!fr.overflow.empty())
        {
            auto& c = fr.overflow.back();
            uint64_t oat = (c.used + align - 1) & ~(align - 1);
            if (oat + size <= c.cap)
            {
                c.used = oat + size;
                outBuf = c.buf;
                outOffset = oat;
                return c.cpu + oat;
            }
        }
        VkBuf chunk;
        uint64_t cap = std::max<uint64_t>((size + align + 0xFFFFull) & ~0xFFFFull, 8ull << 20);
        if (!CreateBuffer(cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, chunk))
            return nullptr;
        chunk.used = size;
        fr.overflow.push_back(chunk);
        outBuf = chunk.buf;
        outOffset = 0;
        return chunk.cpu;
    }

    VkComponentMapping SwizzleMapping(uint32_t swizzle, bool swapRB = false)
    {
        auto mapChan = [&](int c) -> VkComponentSwizzle {
            uint32_t sw = (swizzle >> (3 * c)) & 7;
            if (sw == 4) return VK_COMPONENT_SWIZZLE_ZERO;
            if (sw >= 5) return VK_COMPONENT_SWIZZLE_ONE;
            if (swapRB && sw < 3) sw = 2 - sw;
            switch (sw)
            {
            case 0: return VK_COMPONENT_SWIZZLE_R;
            case 1: return VK_COMPONENT_SWIZZLE_G;
            case 2: return VK_COMPONENT_SWIZZLE_B;
            default: return VK_COMPONENT_SWIZZLE_A;
            }
        };
        return { mapChan(0), mapChan(1), mapChan(2), mapChan(3) };
    }

    bool CreateImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                     VkComponentMapping comp, bool makeView, VkTex& out)
    {
        out = {};
        VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = { w, h, 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g_dev, &ici, nullptr, &out.img) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g_dev, out.img, &req);
        VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(g_dev, &ai, nullptr, &out.mem) != VK_SUCCESS)
        {
            vkDestroyImage(g_dev, out.img, nullptr);
            out = {};
            return false;
        }
        vkBindImageMemory(g_dev, out.img, out.mem, 0);
        if (makeView)
        {
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vci.image = out.img;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = fmt;
            vci.components = comp;
            vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            if (vkCreateImageView(g_dev, &vci, nullptr, &out.view) != VK_SUCCESS)
            {
                vkDestroyImage(g_dev, out.img, nullptr);
                vkFreeMemory(g_dev, out.mem, nullptr);
                out = {};
                return false;
            }
        }
        out.format = fmt;
        out.w = w;
        out.h = h;
        out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
    }

    void TransitionImage(VkCommandBuffer cmd, VkImage img, VkImageLayout& cur, VkImageLayout next)
    {
        if (cur == next) return;
        VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = cur;
        b.newLayout = next;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

        VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if (cur == VK_IMAGE_LAYOUT_UNDEFINED) { b.srcAccessMask = 0; srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; }
        else if (cur == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) { b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT; }
        else if (cur == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) { b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT; }
        else if (cur == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) { b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; srcStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; }
        else if (cur == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT; srcStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT; }

        if (next == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) { b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT; }
        else if (next == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) { b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT; dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT; }
        else if (next == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) { b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; dstStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; }
        else if (next == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) { b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT; dstStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT; }

        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
        cur = next;
    }

    void EndActivePass(VkCommandBuffer cmd)
    {
        if (g_activePass)
        {
            vkCmdEndRenderPass(cmd);
            g_activePass = nullptr;
        }
    }

    void BeginTargetPass(VkCommandBuffer cmd, HostTarget& t)
    {
        if (g_activePass == &t && t.tex.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) return;
        EndActivePass(cmd);
        TransitionImage(cmd, t.tex.img, t.tex.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        bi.renderPass = t.needsClear ? g_rtClearPass : g_rtPass;
        bi.framebuffer = t.fb;
        bi.renderArea = { { 0, 0 }, { t.hostW, t.hostH } };
        VkClearValue cv{};
        cv.color.float32[0] = 0.0f; cv.color.float32[1] = 0.0f; cv.color.float32[2] = 0.0f; cv.color.float32[3] = 1.0f;
        if (t.needsClear) { bi.clearValueCount = 1; bi.pClearValues = &cv; t.needsClear = false; }
        vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp{ 0.0f, 0.0f, float(t.gameW) * g_scale, float(kRtGameHeight) * g_scale, 0.0f, 1.0f };
        vkCmdSetViewport(cmd, 0, 1, &vp);
        g_activePass = &t;
    }

    // ---- Xenos texture helpers (identical to draw.cpp) --------------------------------------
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
        uint64_t bytes = uint64_t(std::max(t.pitch, t.width)) * t.height * 4;
        if (t.format == 18 || t.format == 52) bytes /= 8;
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

    void ApplySwizzle(std::vector<uint32_t>& px, uint32_t format, uint32_t swizzle)
    {
        bool dxt = format == 18 || format == 19 || format == 20 || format == 52 || format == 53 || format == 54;
        enum { B = 0, G = 1, R = 2, A = 3, Zero = 4, One = 5 };
        int n[4];
        if (dxt || format == 4) { n[0] = R; n[1] = G; n[2] = B; n[3] = A; }
        else if (format == 6 || format == 26) { n[0] = B; n[1] = G; n[2] = R; n[3] = A; }
        else if (format == 2) { n[0] = R; n[1] = Zero; n[2] = Zero; n[3] = One; }
        else if (format == 10) { n[0] = R; n[1] = A; n[2] = Zero; n[3] = One; }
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
            p = o;
        }
    }

    void DrainHdUploads(VkCommandBuffer cmd, FrameResources& fr)
    {
        if (!peggle2::hd::Wanted())
        {
            const bool hadWork = (g_activeHd.tex.img != VK_NULL_HANDLE) || !g_hdPending.empty();
            if (g_activeHd.tex.img) { DeferFreeTex(fr, g_activeHd.tex); g_activeHd = {}; }
            if (!g_hdPending.empty())
            {
                peggle2::hd::CancelAllAsync();
                g_hdPending.clear();
            }
            if (hadWork)
            {
                for (auto& [k, c] : g_textures)
                {
                    if (c.hdToken) { c.hdToken = 0; c.hdAttempted = false; }
                }
            }
            return;
        }
        if (!g_activeHd.tex.img)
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
                    (res.hdWidth & 3) != 0 || (res.hdHeight & 3) != 0 || !g_hasBC)
                {
                    tit->second.hdToken = 0;
                    continue;
                }
                uint32_t hbw = res.hdWidth / 4, hbh = res.hdHeight / 4;
                uint32_t rowBytes = hbw * 16;
                if (res.bc3->size() < size_t(rowBytes) * hbh) { tit->second.hdToken = 0; continue; }
                VkTex hdTex;
                if (!CreateImage(res.hdWidth, res.hdHeight, VK_FORMAT_BC3_UNORM_BLOCK,
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 SwizzleMapping(key.swizzle), true, hdTex))
                {
                    tit->second.hdToken = 0;
                    continue;
                }
                g_activeHd.key = key;
                g_activeHd.token = res.token;
                g_activeHd.tex = hdTex;
                g_activeHd.bc3 = std::move(res.bc3);
                g_activeHd.hdW = res.hdWidth;
                g_activeHd.hdH = res.hdHeight;
                g_activeHd.rowBytes = rowBytes;
                g_activeHd.totalBlockRows = hbh;
                g_activeHd.nextBlockRow = 0;
                break;
            }
        }
        if (!g_activeHd.tex.img) return;
        auto tit = g_textures.find(g_activeHd.key);
        if (tit == g_textures.end() || tit->second.hdToken != g_activeHd.token)
        {
            DeferFreeTex(fr, g_activeHd.tex);
            g_activeHd = {};
            return;
        }
        uint32_t remaining = g_activeHd.totalBlockRows - g_activeHd.nextBlockRow;
        uint32_t sliceRows = std::min(remaining, kHdUploadSliceRows);
        uint64_t bytes = uint64_t(sliceRows) * g_activeHd.rowBytes;
        VkBuffer stageBuf = VK_NULL_HANDLE;
        uint64_t stageOff = 0;
        uint8_t* dst = AllocUpload(fr, bytes, g_copyAlign, stageBuf, stageOff);
        if (!dst) return;
        memcpy(dst, g_activeHd.bc3->data() + size_t(g_activeHd.nextBlockRow) * g_activeHd.rowBytes, size_t(bytes));
        EndActivePass(cmd);
        TransitionImage(cmd, g_activeHd.tex.img, g_activeHd.tex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy reg{};
        reg.bufferOffset = stageOff;
        reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        reg.imageOffset = { 0, int32_t(g_activeHd.nextBlockRow * 4), 0 };
        reg.imageExtent = { g_activeHd.hdW, sliceRows * 4, 1 };
        vkCmdCopyBufferToImage(cmd, stageBuf, g_activeHd.tex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        g_activeHd.nextBlockRow += sliceRows;
        if (g_activeHd.nextBlockRow >= g_activeHd.totalBlockRows)
        {
            TransitionImage(cmd, g_activeHd.tex.img, g_activeHd.tex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            DeferFreeTex(fr, tit->second.tex);
            tit->second.tex = g_activeHd.tex;
            tit->second.hdToken = 0;
            tit->second.isHd = true;
            g_activeHd = {};
        }
    }

    VkImageView ResolvedView(ResolvedTexture& r, uint32_t swizzle)
    {
        auto it = r.viewBySwizzle.find(swizzle);
        if (it != r.viewBySwizzle.end()) return it->second;
        VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = r.img;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = kRtFormat;
        vci.components = (swizzle == 0xFFFFFFFFu)
            ? VkComponentMapping{ VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY }
            : SwizzleMapping(swizzle, r.swapRB);
        vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView v = VK_NULL_HANDLE;
        if (vkCreateImageView(g_dev, &vci, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
        r.viewBySwizzle[swizzle] = v;
        return v;
    }

    VkImageView TextureFor(VkCommandBuffer cmd, FrameResources& fr, const uint32_t* f,
                           const std::shared_ptr<const TextureSnapshot>& snap)
    {
        GuestTextureInfo t{};
        if (!DescribeTexture(f, t)) return g_dummyTex.view;
        uint32_t swizzle = (f[3] >> 1) & 0xFFF;
        auto rit = g_resolved.find(t.address & 0x1FFFFFFFu);
        if (rit != g_resolved.end())
        {
            if (rit->second.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            {
                EndActivePass(cmd);
                TransitionImage(cmd, rit->second.img, rit->second.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            VkImageView v = ResolvedView(rit->second, swizzle);
            return v ? v : g_dummyTex.view;
        }
        TextureKey key{ t.address, t.width, t.height, t.pitch, t.format, t.endian, t.tiled, swizzle };
        const bool hasSnap = snap && snap->address == t.address && snap->id != 0;
        const uint64_t snapId = hasSnap ? snap->id : 0;
        const bool hdWanted = peggle2::hd::Wanted();
        auto it = g_textures.find(key);
        if (it != g_textures.end() && it->second.hdAttempted == hdWanted &&
            (hasSnap ? it->second.contentId == snapId : (it->second.contentId == 0 && it->second.contentHash == SampleHash(t))))
        {
            it->second.lastFrame = g_frameCounter;
            return it->second.tex.view;
        }

        const uint8_t* snapData = (hasSnap && !snap->data.empty()) ? snap->data.data() : nullptr;
        size_t snapSize = (hasSnap && !snap->data.empty()) ? snap->data.size() : 0;

        VkTex newTex{};
        bool uploaded = false;
        bool canHd = false;
        uint32_t bpb = 0;

        // 1. Native BC1/2/3 upload (no CPU decompression)
        if (g_hasBC && GuestDxtUploadable(t, bpb))
        {
            VkFormat fmt = bpb == 8 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                         : (t.format == 19 || t.format == 53) ? VK_FORMAT_BC2_UNORM_BLOCK
                                                              : VK_FORMAT_BC3_UNORM_BLOCK;
            uint32_t bw = t.width / 4, bh = t.height / 4;
            uint32_t rowBytes = bw * bpb;
            uint64_t total = uint64_t(rowBytes) * bh;
            VkBuffer stageBuf = VK_NULL_HANDLE;
            uint64_t stageOff = 0;
            if (uint8_t* dst = AllocUpload(fr, total, g_copyAlign, stageBuf, stageOff))
            {
                if (CopyGuestDxtBlocks(t, dst, rowBytes, snapData, snapSize))
                {
                    bool reuse = it != g_textures.end() && it->second.tex.img &&
                                 it->second.tex.format == fmt && it->second.tex.w == t.width && it->second.tex.h == t.height &&
                                 g_frameCounter >= it->second.lastFrame + g_frames;
                    if (reuse) newTex = it->second.tex;
                    else CreateImage(t.width, t.height, fmt, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                     SwizzleMapping(swizzle), true, newTex);
                    if (newTex.img)
                    {
                        EndActivePass(cmd);
                        TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        VkBufferImageCopy reg{};
                        reg.bufferOffset = stageOff;
                        reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                        reg.imageExtent = { t.width, t.height, 1 };
                        vkCmdCopyBufferToImage(cmd, stageBuf, newTex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
                        TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        uploaded = true;
                        canHd = hdWanted && fmt == VK_FORMAT_BC3_UNORM_BLOCK && (t.width & 7) == 0 && (t.height & 7) == 0;
                    }
                }
            }
        }
        // 2. Native R8 upload (Bink movie Y/U/V planes)
        if (!uploaded && GuestR8Uploadable(t))
        {
            uint64_t total = uint64_t(t.width) * t.height;
            VkBuffer stageBuf = VK_NULL_HANDLE;
            uint64_t stageOff = 0;
            if (uint8_t* dst = AllocUpload(fr, total, g_copyAlign, stageBuf, stageOff))
            {
                if (CopyGuestR8(t, dst, t.width, snapData, snapSize))
                {
                    bool reuse = it != g_textures.end() && it->second.tex.img &&
                                 it->second.tex.format == VK_FORMAT_R8_UNORM && it->second.tex.w == t.width && it->second.tex.h == t.height &&
                                 g_frameCounter >= it->second.lastFrame + g_frames;
                    if (reuse) newTex = it->second.tex;
                    else CreateImage(t.width, t.height, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                     SwizzleMapping(swizzle), true, newTex);
                    if (newTex.img)
                    {
                        EndActivePass(cmd);
                        TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        VkBufferImageCopy reg{};
                        reg.bufferOffset = stageOff;
                        reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                        reg.imageExtent = { t.width, t.height, 1 };
                        vkCmdCopyBufferToImage(cmd, stageBuf, newTex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
                        TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        uploaded = true;
                    }
                }
            }
        }
        // 3. Fallback: CPU decode + swizzle -> RGBA8
        if (!uploaded)
        {
            static std::vector<uint32_t> px;
            if (!DecodeGuestTexture(t, px, snapData, snapSize)) return g_dummyTex.view;
            ApplySwizzle(px, t.format, swizzle);
            uint64_t total = uint64_t(t.width) * t.height * 4;
            VkBuffer stageBuf = VK_NULL_HANDLE;
            uint64_t stageOff = 0;
            if (uint8_t* dst = AllocUpload(fr, total, g_copyAlign, stageBuf, stageOff))
            {
                memcpy(dst, px.data(), size_t(total));
                bool reuse = it != g_textures.end() && it->second.tex.img &&
                             it->second.tex.format == VK_FORMAT_R8G8B8A8_UNORM && it->second.tex.w == t.width && it->second.tex.h == t.height &&
                             g_frameCounter >= it->second.lastFrame + g_frames;
                if (reuse) newTex = it->second.tex;
                else CreateImage(t.width, t.height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY },
                                 true, newTex);
                if (newTex.img)
                {
                    EndActivePass(cmd);
                    TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkBufferImageCopy reg{};
                    reg.bufferOffset = stageOff;
                    reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    reg.imageExtent = { t.width, t.height, 1 };
                    vkCmdCopyBufferToImage(cmd, stageBuf, newTex.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
                    TransitionImage(cmd, newTex.img, newTex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    uploaded = true;
                }
            }
            if (px.capacity() > (1u << 20)) std::vector<uint32_t>().swap(px);
        }
        if (!uploaded || !newTex.view) return g_dummyTex.view;

        CachedTexture& c = g_textures[key];
        if (c.tex.img && c.tex.img != newTex.img) DeferFreeTex(fr, c.tex);
        if (c.hdToken) { g_hdPending.erase(c.hdToken); c.hdToken = 0; }
        c.tex = newTex;
        GuestTextureFootprint(t, c.guestBytes);
        c.contentId = snapId;
        c.contentHash = hasSnap ? 0 : SampleHash(t);
        c.lastFrame = g_frameCounter;
        c.hdAttempted = hdWanted;
        c.isHd = false;

        if (canHd)
        {
            const uint32_t rowBytes = (t.width / 4) * 16;
            const size_t rawBytes = size_t(rowBytes) * (t.height / 4);
            const bool linearNative = !t.tiled && t.endian == 0 && (!t.pitch || t.pitch == t.width);
            uint64_t tok = ++g_nextHdToken;
            bool queued = false;
            if (linearNative && snapData && snapSize >= rawBytes)
                queued = peggle2::hd::RequestAsync(tok, t.width, t.height, snap, snapData, rawBytes);
            else if (snapData && snapSize > 0)
                queued = peggle2::hd::RequestAsyncGuest(tok, t, snap, snapData, snapSize);
            else
            {
                std::vector<uint8_t> linear(rawBytes);
                if (CopyGuestDxtBlocks(t, linear.data(), rowBytes, snapData, snapSize))
                    queued = peggle2::hd::RequestAsyncOwned(tok, t.width, t.height, std::move(linear));
            }
            if (queued) { c.hdToken = tok; g_hdPending[tok] = key; }
        }
        return c.tex.view;
    }

    // ---- Samplers ----------------------------------------------------------------------------
    constexpr uint32_t kDefaultPointSampler = (2u << 2) | (2u << 5) | (2u << 8) | (1u << 11);
    constexpr uint32_t kDefaultLinearSampler = 3u | (2u << 2) | (2u << 5) | (2u << 8) | (1u << 11);

    uint32_t PackSampler(const uint32_t* f, int anisoSetting)
    {
        uint32_t linearMag = (((f[3] >> 19) & 3) == 1) ? 1u : 0u;
        uint32_t linearMin = (((f[3] >> 21) & 3) == 1) ? 1u : 0u;
        uint32_t u = (f[0] >> 10) & 7, v = (f[0] >> 13) & 7, w = (f[0] >> 16) & 7;
        uint32_t aniso = (g_hasAniso && anisoSetting > 1 && linearMin && linearMag) ? uint32_t(std::min(anisoSetting, int(g_maxAniso))) : 1u;
        return linearMag | (linearMin << 1) | (u << 2) | (v << 5) | (w << 8) | (aniso << 11);
    }

    VkSampler GetSampler(uint32_t p)
    {
        if (auto it = g_samplers.find(p); it != g_samplers.end()) return it->second;
        auto addr = [](uint32_t m) -> VkSamplerAddressMode {
            switch (m)
            {
            case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 6: case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        };
        VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        bool linearMag = (p & 1) != 0, linearMin = (p & 2) != 0;
        uint32_t aniso = (p >> 11) & 0x1F;
        sci.magFilter = linearMag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = linearMin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = (linearMag && linearMin) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = addr((p >> 2) & 7);
        sci.addressModeV = addr((p >> 5) & 7);
        sci.addressModeW = addr((p >> 8) & 7);
        sci.anisotropyEnable = (g_hasAniso && aniso > 1 && linearMin && linearMag) ? VK_TRUE : VK_FALSE;
        sci.maxAnisotropy = sci.anisotropyEnable ? float(aniso) : 1.0f;
        sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        VkSampler s = VK_NULL_HANDLE;
        if (vkCreateSampler(g_dev, &sci, nullptr, &s) != VK_SUCCESS) return g_defaultPointSampler;
        g_samplers[p] = s;
        return s;
    }

    // ---- Vertex formats & blend conversion ---------------------------------------------------
    VkFormat VertexVkFormat(const XVertexElement& e, uint32_t& bytes)
    {
        bool s = e.isSigned, i = e.isInteger;
        switch (e.format)
        {
        case 6:  bytes = 4;  return i ? (s ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UINT) : (s ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R8G8B8A8_UNORM);
        case 7:  bytes = 4;  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case 25: bytes = 4;  return i ? (s ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UINT) : (s ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM);
        case 26: bytes = 8;  return i ? (s ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UINT) : (s ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM);
        case 31: bytes = 4;  return VK_FORMAT_R16G16_SFLOAT;
        case 32: bytes = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
        case 33: bytes = 4;  return s ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_UINT;
        case 34: bytes = 8;  return s ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_UINT;
        case 35: bytes = 16; return s ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT;
        case 36: bytes = 4;  return VK_FORMAT_R32_SFLOAT;
        case 37: bytes = 8;  return VK_FORMAT_R32G32_SFLOAT;
        case 38: bytes = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
        case 57: bytes = 12; return VK_FORMAT_R32G32B32_SFLOAT;
        default: bytes = 4;  return VK_FORMAT_UNDEFINED;
        }
    }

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
        else memcpy(d, b, bytes);
    }

    VkBlendFactor BlendFactor(uint32_t f)
    {
        switch (f)
        {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 4: return VK_BLEND_FACTOR_SRC_COLOR;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 8: return VK_BLEND_FACTOR_DST_COLOR;
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_DST_ALPHA;
        case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 12: case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 13: case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default: return VK_BLEND_FACTOR_ONE;
        }
    }

    VkBlendFactor AlphaFactor(uint32_t f)
    {
        switch (f)
        {
        case 12: case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 13: case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: break;
        }
        VkBlendFactor b = BlendFactor(f);
        switch (b)
        {
        case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case VK_BLEND_FACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        default: return b;
        }
    }

    VkBlendOp BlendOp(uint32_t op)
    {
        switch (op)
        {
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_MIN;
        case 3: return VK_BLEND_OP_MAX;
        case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
        }
    }

    VkShaderModule ShaderModuleFor(uint64_t hash, const std::vector<uint8_t>& spv)
    {
        if (auto it = g_shaderModules.find(hash); it != g_shaderModules.end()) return it->second;
        if (spv.empty() || (spv.size() & 3) != 0) { g_shaderModules[hash] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = spv.size();
        ci.pCode = reinterpret_cast<const uint32_t*>(spv.data());
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(g_dev, &ci, nullptr, &mod) != VK_SUCCESS) mod = VK_NULL_HANDLE;
        g_shaderModules[hash] = mod;
        return mod;
    }

    const TranslatedShader* CachedShader(uint64_t hash, bool pixel, const std::vector<uint32_t>& code)
    {
        auto it = g_localShaders.find(hash);
        if (it != g_localShaders.end()) return it->second.get();
        auto sh = TranslateShader(hash, pixel, code);
        g_localShaders[hash] = sh;
        return sh.get();
    }

    VkPipeline PipelineFor(const DrawRecord& d, const TranslatedShader& vs, const TranslatedShader& ps,
                           const VkVertexInputBindingDescription* bindings, uint32_t bindingCount,
                           const VkVertexInputAttributeDescription* attrs, uint32_t attrCount,
                           VkPrimitiveTopology topo)
    {
        uint32_t blend = d.Reg(xreg::RB_BLENDCONTROL0), mask = d.Reg(xreg::RB_COLOR_MASK) & 0xF;
        PsoKey key{};
        key.vsHash = d.vsHash;
        key.psHash = d.psHash;
        key.blend = blend;
        key.mask = uint8_t(mask);
        key.topo = uint8_t(topo);
        key.elemCount = uint8_t(std::min<uint32_t>(attrCount, 16));
        for (uint32_t i = 0; i < key.elemCount; i++)
        {
            uint16_t st = attrs[i].binding < bindingCount ? uint16_t(bindings[attrs[i].binding].stride) : 0;
            key.elems[i] = { uint32_t(attrs[i].format), uint16_t(attrs[i].offset), st, uint8_t(attrs[i].binding), uint8_t(attrs[i].location) };
        }
        if (auto it = g_psos.find(key); it != g_psos.end()) return it->second;

        VkShaderModule vsMod = ShaderModuleFor(d.vsHash, vs.dxil);
        VkShaderModule psMod = ShaderModuleFor(d.psHash, ps.dxil);
        if (!vsMod || !psMod) { g_psos[key] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vsMod;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = psMod;
        stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        vi.vertexBindingDescriptionCount = bindingCount;
        vi.pVertexBindingDescriptions = bindings;
        vi.vertexAttributeDescriptionCount = attrCount;
        vi.pVertexAttributeDescriptions = attrs;

        VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        ia.topology = topo;

        VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        vp.viewportCount = 1;
        vp.scissorCount = 1;

        VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        uint32_t cs = blend & 0x1F, cop = (blend >> 5) & 7, cd = (blend >> 8) & 0x1F;
        uint32_t as = (blend >> 16) & 0x1F, aop = (blend >> 21) & 7, ad = (blend >> 24) & 0x1F;
        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = !(cs == 1 && cd == 0 && cop == 0 && as == 1 && ad == 0 && aop == 0) ? VK_TRUE : VK_FALSE;
        cba.srcColorBlendFactor = BlendFactor(cs);
        cba.dstColorBlendFactor = BlendFactor(cd);
        cba.colorBlendOp = BlendOp(cop);
        cba.srcAlphaBlendFactor = AlphaFactor(as);
        cba.dstAlphaBlendFactor = AlphaFactor(ad);
        cba.alphaBlendOp = BlendOp(aop);
        cba.colorWriteMask = VkColorComponentFlags(mask);

        VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;

        VkDynamicState dynStates[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
        VkPipelineDynamicStateCreateInfo dyn{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dyn.dynamicStateCount = 3;
        dyn.pDynamicStates = dynStates;

        VkGraphicsPipelineCreateInfo pci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        pci.stageCount = 2;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &dyn;
        pci.layout = g_pipeLayout;
        pci.renderPass = g_rtPass;
        pci.subpass = 0;

        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult vr = vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe);
        if (vr != VK_SUCCESS)
            Log("[draw-vk] pipeline for vs %016llX ps %016llX failed (%d)", (unsigned long long)d.vsHash, (unsigned long long)d.psHash, int(vr));
        else
            Log("[draw-vk] PSO #%zu: vs %016llX ps %016llX blend 0x%08X mask 0x%X topo %d, %u inputs", g_psos.size() + 1,
                (unsigned long long)d.vsHash, (unsigned long long)d.psHash, blend, mask, int(topo), attrCount);
        g_psos[key] = pipe;
        return pipe;
    }

    float AsFloat(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

    void SkipOnce(uint64_t key, const char* why, const DrawRecord& d)
    {
        if (g_loggedSkip[key]) return;
        g_loggedSkip[key] = true;
        Log("[draw-vk] skipping draws (vs %016llX ps %016llX prim %u): %s", (unsigned long long)d.vsHash, (unsigned long long)d.psHash, d.prim, why);
    }

    HostTarget* TargetFor(const DrawRecord& d)
    {
        uint32_t pitch = d.Reg(xreg::RB_SURFACE_INFO) & 0x3FFF;
        if (!pitch || pitch > 4096) pitch = 1280;
        uint32_t base = d.Reg(xreg::RB_COLOR_INFO) & 0xFFF;
        uint64_t key = (uint64_t(base) << 32) | pitch;
        HostTarget& t = g_targets[key];
        if (!t.tex.img)
        {
            t.gameW = pitch;
            t.hostW = uint32_t(std::ceil(pitch * g_scale));
            t.hostH = uint32_t(std::ceil(kRtGameHeight * g_scale));
            if (!CreateImage(t.hostW, t.hostH, kRtFormat,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY },
                             true, t.tex))
            {
                g_targets.erase(key);
                return nullptr;
            }
            VkFramebufferCreateInfo fci{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            fci.renderPass = g_rtPass;
            fci.attachmentCount = 1;
            fci.pAttachments = &t.tex.view;
            fci.width = t.hostW;
            fci.height = t.hostH;
            fci.layers = 1;
            if (vkCreateFramebuffer(g_dev, &fci, nullptr, &t.fb) != VK_SUCCESS)
            {
                vkDestroyImageView(g_dev, t.tex.view, nullptr);
                vkDestroyImage(g_dev, t.tex.img, nullptr);
                vkFreeMemory(g_dev, t.tex.mem, nullptr);
                g_targets.erase(key);
                return nullptr;
            }
            t.needsClear = true;
            Log("[draw-vk] surface base %u pitch %u -> host target %ux%u", base, pitch, t.hostW, t.hostH);
        }
        return &t;
    }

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

    bool Resolve(VkCommandBuffer cmd, FrameResources& fr, const DrawList& draws, size_t index, uint32_t frontBuffer)
    {
        const DrawRecord& d = *draws[index];
        uint32_t control = d.Reg(0x2318);
        if ((control & 7) >= 4) return false;
        uint32_t dest = d.Reg(0x2319) & 0x1FFFF000u;
        uint32_t pitchReg = d.Reg(0x231A), info = d.Reg(0x231B);
        uint32_t dw = pitchReg & 0x3FFF, dh = (pitchReg >> 16) & 0x3FFF;
        if (!dest || !dw || !dh) return false;
        if (dest != frontBuffer) dw = SampledWidth(draws, index + 1, dest, dw, dh);
        HostTarget* src = TargetFor(d);
        if (!src) return false;
        uint32_t tl = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_TL), br = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_BR);
        uint32_t x0 = tl & 0x7FFF, y0 = (tl >> 16) & 0x7FFF, x1 = br & 0x7FFF, y1 = (br >> 16) & 0x7FFF;
        if (x1 <= x0 || y1 <= y0) { x0 = y0 = 0; x1 = dw; y1 = dh; }
        x1 = std::min({ x1, dw, src->gameW });
        y1 = std::min({ y1, dh, kRtGameHeight });
        if (x1 <= x0 || y1 <= y0) return false;

        ResolvedTexture& r = g_resolved[dest];
        uint32_t hw = uint32_t(std::ceil(dw * g_scale)), hh = uint32_t(std::ceil(dh * g_scale));
        bool newlyCreated = false;
        if (!r.img || r.hostW != hw || r.hostH != hh)
        {
            for (auto& [sw, v] : r.viewBySwizzle) fr.release.push_back({ VK_NULL_HANDLE, v, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE });
            r.viewBySwizzle.clear();
            if (r.img) fr.release.push_back({ r.img, VK_NULL_HANDLE, r.mem, VK_NULL_HANDLE, VK_NULL_HANDLE });
            VkTex tmp{};
            if (!CreateImage(hw, hh, kRtFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY },
                             false, tmp))
            {
                g_resolved.erase(dest);
                return false;
            }
            r.img = tmp.img; r.mem = tmp.mem; r.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            r.gameW = dw; r.gameH = dh; r.hostW = hw; r.hostH = hh;
            newlyCreated = true;
            Log("[draw-vk] resolve target %08X: %ux%u (host %ux%u)", dest, dw, dh, hw, hh);
        }
        bool swap = (info >> 24) & 1;
        if (swap != r.swapRB)
        {
            r.swapRB = swap;
            for (auto& [sw, v] : r.viewBySwizzle) fr.release.push_back({ VK_NULL_HANDLE, v, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE });
            r.viewBySwizzle.clear();
        }
        if (src->needsClear)
        {
            // Ensure initial clear happened before copying out of a fresh target.
            BeginTargetPass(cmd, *src);
        }
        EndActivePass(cmd);
        TransitionImage(cmd, src->tex.img, src->tex.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        TransitionImage(cmd, r.img, r.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (newlyCreated)
        {
            // Vulkan device memory is uninitialized (unlike D3D12 committed resources); clear
            // newly created resolve targets so partial-scissor copies never expose dirty VRAM.
            VkClearColorValue zero{};
            VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cmd, r.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rng);
            VkImageMemoryBarrier cb{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            cb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            cb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            cb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            cb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            cb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            cb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            cb.image = r.img;
            cb.subresourceRange = rng;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &cb);
        }

        uint32_t bx0 = uint32_t(x0 * g_scale), by0 = uint32_t(y0 * g_scale);
        uint32_t bx1 = std::min<uint32_t>(uint32_t(std::ceil(x1 * g_scale)), std::min(src->hostW, hw));
        uint32_t by1 = std::min<uint32_t>(uint32_t(std::ceil(y1 * g_scale)), std::min(src->hostH, hh));
        if (bx1 > bx0 && by1 > by0)
        {
            VkImageCopy copy{};
            copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.srcOffset = { int32_t(bx0), int32_t(by0), 0 };
            copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.dstOffset = { int32_t(bx0), int32_t(by0), 0 };
            copy.extent = { bx1 - bx0, by1 - by0, 1 };
            vkCmdCopyImage(cmd, src->tex.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           r.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        TransitionImage(cmd, r.img, r.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return true;
    }

    VkDescriptorSet AllocTexSet(FrameResources& fr, const VkImageView views[kSlotsPerDraw], const VkSampler samplers[kSlotsPerDraw])
    {
        if (fr.texSetsUsed >= kMaxTexSetsPerFrame) return VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = fr.texPool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_texSetLayout;
        VkDescriptorSet ds = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(g_dev, &ai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;
        fr.texSetsUsed++;

        VkDescriptorImageInfo imgInfo[kSlotsPerDraw];
        VkDescriptorImageInfo smpInfo[kSlotsPerDraw];
        for (uint32_t i = 0; i < kSlotsPerDraw; ++i)
        {
            imgInfo[i] = { VK_NULL_HANDLE, views[i] ? views[i] : g_dummyTex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            smpInfo[i] = { samplers[i] ? samplers[i] : g_defaultPointSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        }
        VkWriteDescriptorSet writes[2]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = ds;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = kSlotsPerDraw;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = imgInfo;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = ds;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = kSlotsPerDraw;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = smpInfo;
        vkUpdateDescriptorSets(g_dev, 2, writes, 0, nullptr);
        return ds;
    }

    bool ExecuteDraw(VkCommandBuffer cmd, FrameResources& fr, const DrawRecord& d, HostTarget& rt)
    {
        if (!d.vsCode || !d.psCode || !d.numIndices) return false;
        uint32_t colorControl = d.Reg(xreg::RB_COLORCONTROL);
        bool alphaTest = (colorControl >> 3) & 1;
        uint32_t alphaFunc = colorControl & 7;
        if (alphaTest && alphaFunc == 0) return false;
        if ((d.Reg(xreg::RB_COLOR_MASK) & 0xF) == 0) return false;

        const TranslatedShader* vs = CachedShader(d.vsHash, false, *d.vsCode);
        const TranslatedShader* ps = CachedShader(d.psHash, true, *d.psCode);
        if (!vs || !ps) { SkipOnce(d.vsHash ^ d.psHash, "shader translation failed", d); return false; }

        VkPrimitiveTopology topo;
        uint32_t n = d.numIndices;
        static std::vector<uint16_t> indices;
        indices.clear();
        bool rectList = false;
        switch (d.prim)
        {
        case 4: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
        case 6: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        case 5:
            topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            for (uint32_t i = 1; i + 1 < n; i++) { indices.push_back(0); indices.push_back(uint16_t(i)); indices.push_back(uint16_t(i + 1)); }
            break;
        case 13:
            topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            for (uint32_t q = 0; q + 3 < n; q += 4)
                for (uint32_t k : { 0u, 1u, 2u, 0u, 2u, 3u }) indices.push_back(uint16_t(q + k));
            break;
        case 8: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; rectList = true; break;
        default: SkipOnce(d.prim * 0x9E3779B97F4A7C15ull, "unsupported primitive type", d); return false;
        }

        const auto& elements = vs->info.vertexElements;
        if (elements.size() > 16) return false;
        VkVertexInputAttributeDescription attrs[16];
        VkVertexInputBindingDescription bindings[16];
        uint32_t slotOf[16], elementBytes[16], streamIndex[16], strides[16];
        uint32_t attrCount = 0, streamCount = 0;
        for (size_t i = 0; i < elements.size(); i++)
        {
            const auto& e = elements[i];
            uint32_t bytes;
            VkFormat fmt = VertexVkFormat(e, bytes);
            if (fmt == VK_FORMAT_UNDEFINED) { SkipOnce(d.vsHash + e.format, "unsupported vertex format", d); return false; }
            uint32_t s = 0;
            for (; s < d.streams.size(); s++) if (d.streams[s].fetchSlot == e.fetchSlot) break;
            if (s == d.streams.size()) return false;
            uint32_t slot = 0;
            for (; slot < streamCount; slot++) if (streamIndex[slot] == s) break;
            if (slot == streamCount)
            {
                streamIndex[streamCount] = s;
                strides[streamCount] = std::max<uint32_t>(e.strideDwords * 4, 4);
                bindings[streamCount] = { streamCount, strides[streamCount], VK_VERTEX_INPUT_RATE_VERTEX };
                ++streamCount;
            }
            slotOf[i] = slot;
            elementBytes[i] = bytes;
            attrs[attrCount++] = { e.semanticIndex, slot, fmt, e.offsetDwords * 4 };
        }

        // Upload vertex streams
        uint32_t drawVertices = rectList ? (n / 3) * 6 : n;
        VkBuffer vbufs[16];
        VkDeviceSize voffs[16];
        for (uint32_t slot = 0; slot < streamCount; slot++)
        {
            const auto& src = d.streams[streamIndex[slot]].data;
            uint32_t stride = strides[slot];
            uint64_t size = uint64_t(stride) * drawVertices;
            uint64_t off = 0;
            uint8_t* dst = AllocUpload(fr, size, 16, vbufs[slot], off);
            if (!dst) return false;
            voffs[slot] = off;
            if (!rectList)
            {
                uint64_t copy = std::min<uint64_t>(size, src.size());
                memcpy(dst, src.data(), size_t(copy));
                if (copy < size) memset(dst + copy, 0, size_t(size - copy));
            }
            else
            {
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
                    int a = 1, b = 2, c = 0;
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
                        uint32_t offEl = elements[i].offsetDwords * 4;
                        if (offEl + elementBytes[i] > stride) continue;
                        CombineElement(vd + offEl, va_ + offEl, vb + offEl, vc + offEl, elements[i], elementBytes[i]);
                    }
                }
            }
        }

        // Upload textures BEFORE entering the render pass so vkCmdCopyBufferToImage is outside any pass.
        VkImageView texViews[kSlotsPerDraw];
        VkSampler texSamplers[kSlotsPerDraw];
        for (uint32_t s = 0; s < kSlotsPerDraw; ++s)
        {
            texViews[s] = g_dummyTex.view;
            texSamplers[s] = g_defaultPointSampler;
        }
        uint32_t used = ps->info.textureSlotMask | vs->info.textureSlotMask;
        int anisoSetting = GetSettings().anisotropy;
        for (uint32_t m = used; m; m &= m - 1)
        {
            uint32_t s = uint32_t(std::countr_zero(m));
            if (s >= kSlotsPerDraw) continue;
            const uint32_t* f = d.fetch + s * 6;
            texViews[s] = TextureFor(cmd, fr, f, d.textures[s]);
            texSamplers[s] = GetSampler(PackSampler(f, anisoSetting));
        }

        // Dynamic UBOs: raw register files + shared constants.
        auto writeRaw = [&](const uint32_t* consts, uint32_t& outOff) -> bool {
            uint8_t* p = AllocUbo(fr, kRawCbSize, outOff);
            if (!p) return false;
            memcpy(p, consts, 4096);
            memcpy(p + 4096, d.bools, 32);
            int32_t* loops = reinterpret_cast<int32_t*>(p + 4096 + 32);
            for (uint32_t i = 0; i < 32; i++)
            {
                uint32_t l = d.loops[i];
                loops[i * 4 + 0] = int32_t(l & 0xFF);
                loops[i * 4 + 1] = int32_t((l >> 8) & 0xFF);
                loops[i * 4 + 2] = int32_t(int8_t((l >> 16) & 0xFF));
                loops[i * 4 + 3] = 0;
            }
            return true;
        };
        bool sameBL = g_prevRawValid && g_prevDraw &&
                      memcmp(d.bools, g_prevDraw->bools, sizeof(d.bools)) == 0 &&
                      memcmp(d.loops, g_prevDraw->loops, sizeof(d.loops)) == 0;
        uint32_t vsRawOff = 0, psRawOff = 0, sharedOff = 0;
        if (sameBL && memcmp(d.vsConsts, g_prevDraw->vsConsts, sizeof(d.vsConsts)) == 0) vsRawOff = g_prevVsRawOff;
        else if (!writeRaw(d.vsConsts, vsRawOff)) return false;
        if (sameBL && memcmp(d.psConsts, g_prevDraw->psConsts, sizeof(d.psConsts)) == 0) psRawOff = g_prevPsRawOff;
        else if (!writeRaw(d.psConsts, psRawOff)) return false;
        g_prevDraw = &d;
        g_prevVsRawOff = vsRawOff;
        g_prevPsRawOff = psRawOff;
        g_prevRawValid = true;

        uint8_t* shared = AllocUbo(fr, kSharedCbSize, sharedOff);
        if (!shared) return false;
        memset(shared, 0, kSharedCbSize);
        uint32_t vte = d.Reg(xreg::PA_CL_VTE_CNTL);
        float vp[6];
        for (int i = 0; i < 6; i++) vp[i] = AsFloat(d.Reg(xreg::PA_CL_VPORT_XSCALE + i));
        float* c17 = reinterpret_cast<float*>(shared + 17 * 16);
        float* c18 = reinterpret_cast<float*>(shared + 18 * 16);
        float* c19 = reinterpret_cast<float*>(shared + 19 * 16);
        uint32_t spec = 0;
        float alphaRef = AsFloat(d.Reg(xreg::RB_ALPHA_REF));
        if (alphaTest && (alphaFunc == 4 || alphaFunc == 6)) spec |= 2;
        c17[0] = alphaFunc == 4 ? alphaRef + 1.0f / 512.0f : alphaRef;
        memcpy(&c17[1], &spec, 4);
        memcpy(&c17[2], &vte, 4);
        c18[0] = (vte & 1) ? vp[0] : 1.0f;
        c18[1] = (vte & 4) ? vp[2] : 1.0f;
        c18[2] = (vte & 2) ? vp[1] : 0.0f;
        c18[3] = (vte & 8) ? vp[3] : 0.0f;
        if (!(d.Reg(0x2302) & 1)) { c18[2] += 0.5f; c18[3] += 0.5f; }
        // Vulkan NDC: y = -1 is top, y = +1 is bottom (matches Xenos top-down screen y directly).
        c19[0] = 2.0f / float(rt.gameW);
        c19[1] = 2.0f / float(kRtGameHeight);
        c19[2] = -1.0f;
        c19[3] = -1.0f;

        VkPipeline pipe = PipelineFor(d, *vs, *ps, bindings, streamCount, attrs, attrCount, topo);
        if (!pipe) return false;
        VkDescriptorSet texSet = AllocTexSet(fr, texViews, texSamplers);
        if (!texSet) return false;

        // Scissor
        uint32_t tl = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_TL), br = d.Reg(xreg::PA_SC_WINDOW_SCISSOR_BR);
        int32_t sx0 = int32_t(tl & 0x7FFF), sy0 = int32_t((tl >> 16) & 0x7FFF);
        int32_t sx1 = int32_t(br & 0x7FFF), sy1 = int32_t((br >> 16) & 0x7FFF);
        if (sx1 <= sx0 || sy1 <= sy0) { sx0 = 0; sy0 = 0; sx1 = int32_t(rt.gameW); sy1 = int32_t(kRtGameHeight); }
        sx0 = std::max<int32_t>(0, int32_t(std::floor(sx0 * g_scale)));
        sy0 = std::max<int32_t>(0, int32_t(std::floor(sy0 * g_scale)));
        sx1 = std::min<int32_t>(int32_t(rt.hostW), int32_t(std::ceil(sx1 * g_scale)));
        sy1 = std::min<int32_t>(int32_t(rt.hostH), int32_t(std::ceil(sy1 * g_scale)));
        if (sx1 <= sx0 || sy1 <= sy0) return false;

        VkBuffer ibuf = VK_NULL_HANDLE;
        uint64_t ioff = 0;
        if (!indices.empty())
        {
            uint8_t* ip = AllocUpload(fr, indices.size() * 2, 16, ibuf, ioff);
            if (!ip) return false;
            memcpy(ip, indices.data(), indices.size() * 2);
        }

        BeginTargetPass(cmd, rt);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        uint32_t dynOffs[3] = { sharedOff, vsRawOff, psRawOff };
        VkDescriptorSet sets[2] = { fr.uboSet, texSet };
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 0, 2, sets, 3, dynOffs);
        float blendFactor[4] = { AsFloat(d.Reg(0x2105)), AsFloat(d.Reg(0x2106)), AsFloat(d.Reg(0x2107)), AsFloat(d.Reg(0x2108)) };
        vkCmdSetBlendConstants(cmd, blendFactor);
        VkRect2D sc{ { sx0, sy0 }, { uint32_t(sx1 - sx0), uint32_t(sy1 - sy0) } };
        vkCmdSetScissor(cmd, 0, 1, &sc);
        if (streamCount > 0) vkCmdBindVertexBuffers(cmd, 0, streamCount, vbufs, voffs);
        if (!indices.empty())
        {
            vkCmdBindIndexBuffer(cmd, ibuf, ioff, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cmd, uint32_t(indices.size()), 1, 0, 0, 0);
        }
        else
        {
            vkCmdDraw(cmd, drawVertices, 1, 0, 0);
        }
        return true;
    }

    bool CreateBlitPipeline()
    {
        static const char* kVs =
            "[[vk::binding(0, 0)]] cbuffer Blit { float4 g_Uv; float4 g_Texel; };\n"
            "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "V main(uint id : SV_VertexID) { V o; float2 p = float2((id << 1) & 2, id & 2);\n"
            "  o.pos = float4(p * float2(2, 2) + float2(-1, -1), 0, 1); o.uv = p * g_Uv.xy; return o; }\n";
        static const char* kPs =
            "[[vk::binding(0, 1)]] Texture2D<float4> g_Tex[16];\n"
            "[[vk::binding(1, 1)]] SamplerState g_Smp[16];\n"
            "[[vk::binding(0, 0)]] cbuffer Blit { float4 g_Uv; float4 g_Texel; };\n"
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
            Log("[draw-vk] blit shader compile failed: %s", err.c_str());
            return false;
        }
        VkShaderModule vsMod = ShaderModuleFor(0xB1170001ull, vs);
        VkShaderModule psMod = ShaderModuleFor(0xB1170002ull, ps);
        if (!vsMod || !psMod) return false;

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vsMod; stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = psMod; stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        vp.viewportCount = 1; vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba{};
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        cb.attachmentCount = 1; cb.pAttachments = &cba;
        VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dyn{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;

        VkGraphicsPipelineCreateInfo pci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        pci.stageCount = 2; pci.pStages = stages;
        pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp; pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms; pci.pColorBlendState = &cb;
        pci.pDynamicState = &dyn; pci.layout = g_pipeLayout;
        pci.renderPass = g_swapPass; pci.subpass = 0;
        return vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pci, nullptr, &g_blitPipe) == VK_SUCCESS;
    }

    void ResetEdram(FrameResources& fr)
    {
        for (auto& [k, t] : g_targets)
        {
            if (t.fb) fr.release.push_back({ VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, t.fb, VK_NULL_HANDLE });
            DeferFreeTex(fr, t.tex);
        }
        g_targets.clear();
        for (auto& [a, r] : g_resolved)
        {
            for (auto& [sw, v] : r.viewBySwizzle) fr.release.push_back({ VK_NULL_HANDLE, v, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE });
            if (r.img) fr.release.push_back({ r.img, VK_NULL_HANDLE, r.mem, VK_NULL_HANDLE, VK_NULL_HANDLE });
        }
        g_resolved.clear();
    }

    // Track which texture will be blitted after DrawRecordOffscreenVk finishes.
    VkImageView g_presentView = VK_NULL_HANDLE;
    uint32_t g_presentTexW = 1, g_presentTexH = 1;
    float g_presentU = 1.0f, g_presentV = 1.0f;
}

bool DrawInitVk(VkPhysicalDevice_T* physDevice, VkDevice_T* device, uint32_t queueFamily, VkQueue_T* queue,
                VkRenderPass_T* swapRenderPass, uint32_t framesInFlight)
{
    (void)queueFamily;
    g_phys = physDevice;
    g_dev = device;
    g_queue = queue;
    g_swapPass = swapRenderPass;
    g_frames = framesInFlight;

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_phys, &props);
    g_minUboAlign = std::max<uint64_t>(256, props.limits.minUniformBufferOffsetAlignment);
    g_copyAlign = std::max<uint64_t>(16, props.limits.optimalBufferCopyOffsetAlignment);
    VkPhysicalDeviceFeatures feats{};
    vkGetPhysicalDeviceFeatures(g_phys, &feats);
    g_hasBC = feats.textureCompressionBC != VK_FALSE;
    g_hasAniso = feats.samplerAnisotropy != VK_FALSE;
    g_maxAniso = g_hasAniso ? std::min(16.0f, props.limits.maxSamplerAnisotropy) : 1.0f;

    // Offscreen EDRAM render passes (load existing contents vs initial clear).
    auto makeRtPass = [&](VkAttachmentLoadOp loadOp, VkRenderPass& out) {
        VkAttachmentDescription att{};
        att.format = kRtFormat;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = loadOp;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkSubpassDependency deps[2]{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        VkRenderPassCreateInfo rpci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        rpci.attachmentCount = 1; rpci.pAttachments = &att;
        rpci.subpassCount = 1; rpci.pSubpasses = &sub;
        rpci.dependencyCount = 2; rpci.pDependencies = deps;
        return vkCreateRenderPass(g_dev, &rpci, nullptr, &out) == VK_SUCCESS;
    };
    if (!makeRtPass(VK_ATTACHMENT_LOAD_OP_LOAD, g_rtPass) ||
        !makeRtPass(VK_ATTACHMENT_LOAD_OP_CLEAR, g_rtClearPass))
        return false;

    // Set 0: 3 dynamic UBOs (binding 0 Shared, binding 1 VS Raw, binding 2 PS Raw)
    VkDescriptorSetLayoutBinding uboBindings[3]{};
    uboBindings[0] = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr };
    uboBindings[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
    uboBindings[2] = { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo dsl0{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dsl0.bindingCount = 3; dsl0.pBindings = uboBindings;
    if (vkCreateDescriptorSetLayout(g_dev, &dsl0, nullptr, &g_uboSetLayout) != VK_SUCCESS) return false;

    // Set 1: 32 sampled 2D images + 32 samplers
    VkDescriptorSetLayoutBinding texBindings[2]{};
    texBindings[0] = { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSlotsPerDraw, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr };
    texBindings[1] = { 1, VK_DESCRIPTOR_TYPE_SAMPLER, kSlotsPerDraw, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr };
    VkDescriptorSetLayoutCreateInfo dsl1{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dsl1.bindingCount = 2; dsl1.pBindings = texBindings;
    if (vkCreateDescriptorSetLayout(g_dev, &dsl1, nullptr, &g_texSetLayout) != VK_SUCCESS) return false;

    VkDescriptorSetLayout layouts[2] = { g_uboSetLayout, g_texSetLayout };
    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 2; plci.pSetLayouts = layouts;
    if (vkCreatePipelineLayout(g_dev, &plci, nullptr, &g_pipeLayout) != VK_SUCCESS) return false;

    VkDescriptorPoolSize uboPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, framesInFlight * 3 };
    VkDescriptorPoolCreateInfo upci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    upci.maxSets = framesInFlight;
    upci.poolSizeCount = 1; upci.pPoolSizes = &uboPoolSize;
    if (vkCreateDescriptorPool(g_dev, &upci, nullptr, &g_uboPool) != VK_SUCCESS) return false;

    g_frameRes.resize(framesInFlight);
    for (auto& fr : g_frameRes)
    {
        if (!CreateBuffer(kUboPerFrame, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, fr.ubo))
            return false;
        if (!CreateBuffer(kUploadPerFrame, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, fr.upload))
            return false;

        VkDescriptorSetAllocateInfo uai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        uai.descriptorPool = g_uboPool;
        uai.descriptorSetCount = 1; uai.pSetLayouts = &g_uboSetLayout;
        if (vkAllocateDescriptorSets(g_dev, &uai, &fr.uboSet) != VK_SUCCESS) return false;

        VkDescriptorBufferInfo bi[3] = {
            { fr.ubo.buf, 0, kSharedCbSize },
            { fr.ubo.buf, 0, kRawCbSize },
            { fr.ubo.buf, 0, kRawCbSize },
        };
        VkWriteDescriptorSet ws[3]{};
        for (int i = 0; i < 3; ++i)
        {
            ws[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            ws[i].dstSet = fr.uboSet;
            ws[i].dstBinding = uint32_t(i);
            ws[i].descriptorCount = 1;
            ws[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            ws[i].pBufferInfo = &bi[i];
        }
        vkUpdateDescriptorSets(g_dev, 3, ws, 0, nullptr);

        VkDescriptorPoolSize tps[2] = {
            { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxTexSetsPerFrame * kSlotsPerDraw },
            { VK_DESCRIPTOR_TYPE_SAMPLER, kMaxTexSetsPerFrame * kSlotsPerDraw },
        };
        VkDescriptorPoolCreateInfo tpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        tpci.maxSets = kMaxTexSetsPerFrame;
        tpci.poolSizeCount = 2; tpci.pPoolSizes = tps;
        if (vkCreateDescriptorPool(g_dev, &tpci, nullptr, &fr.texPool) != VK_SUCCESS) return false;
    }

    // 1x1 white dummy texture for unused shader slots.
    if (!CreateImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     { VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE },
                     true, g_dummyTex))
        return false;

    g_defaultPointSampler = GetSampler(kDefaultPointSampler);
    g_defaultLinearSampler = GetSampler(kDefaultLinearSampler);
    if (!CreateBlitPipeline()) return false;
    Log("[draw-vk] Vulkan draw translation ready (BC=%s, aniso=%.0fx, uboAlign=%llu, maxSamplers=%u, maxTex=%u)",
        g_hasBC ? "yes" : "no", g_maxAniso, (unsigned long long)g_minUboAlign,
        props.limits.maxPerStageDescriptorSamplers, props.limits.maxPerStageDescriptorSampledImages);
    return true;
}

void DrawShutdownVk()
{
    if (!g_dev) return;
    vkDeviceWaitIdle(g_dev);
    for (auto& fr : g_frameRes)
    {
        for (auto& d : fr.release)
        {
            if (d.fb) vkDestroyFramebuffer(g_dev, d.fb, nullptr);
            if (d.view) vkDestroyImageView(g_dev, d.view, nullptr);
            if (d.img) vkDestroyImage(g_dev, d.img, nullptr);
            if (d.buf) vkDestroyBuffer(g_dev, d.buf, nullptr);
            if (d.mem) vkFreeMemory(g_dev, d.mem, nullptr);
        }
        for (auto& o : fr.overflow) DestroyBuf(o);
        DestroyBuf(fr.upload);
        DestroyBuf(fr.ubo);
        if (fr.texPool) vkDestroyDescriptorPool(g_dev, fr.texPool, nullptr);
    }
    g_frameRes.clear();
    for (auto& [k, t] : g_targets)
    {
        if (t.fb) vkDestroyFramebuffer(g_dev, t.fb, nullptr);
        if (t.tex.view) vkDestroyImageView(g_dev, t.tex.view, nullptr);
        if (t.tex.img) vkDestroyImage(g_dev, t.tex.img, nullptr);
        if (t.tex.mem) vkFreeMemory(g_dev, t.tex.mem, nullptr);
    }
    g_targets.clear();
    for (auto& [a, r] : g_resolved)
    {
        for (auto& [sw, v] : r.viewBySwizzle) vkDestroyImageView(g_dev, v, nullptr);
        if (r.img) vkDestroyImage(g_dev, r.img, nullptr);
        if (r.mem) vkFreeMemory(g_dev, r.mem, nullptr);
    }
    g_resolved.clear();
    if (g_activeHd.tex.view) vkDestroyImageView(g_dev, g_activeHd.tex.view, nullptr);
    if (g_activeHd.tex.img) vkDestroyImage(g_dev, g_activeHd.tex.img, nullptr);
    if (g_activeHd.tex.mem) vkFreeMemory(g_dev, g_activeHd.tex.mem, nullptr);
    g_activeHd = {};
    g_hdPending.clear();
    for (auto& [k, c] : g_textures)
    {
        if (c.tex.view) vkDestroyImageView(g_dev, c.tex.view, nullptr);
        if (c.tex.img) vkDestroyImage(g_dev, c.tex.img, nullptr);
        if (c.tex.mem) vkFreeMemory(g_dev, c.tex.mem, nullptr);
    }
    g_textures.clear();
    if (g_dummyTex.view) vkDestroyImageView(g_dev, g_dummyTex.view, nullptr);
    if (g_dummyTex.img) vkDestroyImage(g_dev, g_dummyTex.img, nullptr);
    if (g_dummyTex.mem) vkFreeMemory(g_dev, g_dummyTex.mem, nullptr);
    g_dummyTex = {};
    for (auto& [k, s] : g_samplers) vkDestroySampler(g_dev, s, nullptr);
    g_samplers.clear();
    for (auto& [k, p] : g_psos) if (p) vkDestroyPipeline(g_dev, p, nullptr);
    g_psos.clear();
    if (g_blitPipe) { vkDestroyPipeline(g_dev, g_blitPipe, nullptr); g_blitPipe = VK_NULL_HANDLE; }
    for (auto& [k, m] : g_shaderModules) if (m) vkDestroyShaderModule(g_dev, m, nullptr);
    g_shaderModules.clear();
    if (g_uboPool) { vkDestroyDescriptorPool(g_dev, g_uboPool, nullptr); g_uboPool = VK_NULL_HANDLE; }
    if (g_pipeLayout) { vkDestroyPipelineLayout(g_dev, g_pipeLayout, nullptr); g_pipeLayout = VK_NULL_HANDLE; }
    if (g_texSetLayout) { vkDestroyDescriptorSetLayout(g_dev, g_texSetLayout, nullptr); g_texSetLayout = VK_NULL_HANDLE; }
    if (g_uboSetLayout) { vkDestroyDescriptorSetLayout(g_dev, g_uboSetLayout, nullptr); g_uboSetLayout = VK_NULL_HANDLE; }
    if (g_rtPass) { vkDestroyRenderPass(g_dev, g_rtPass, nullptr); g_rtPass = VK_NULL_HANDLE; }
    if (g_rtClearPass) { vkDestroyRenderPass(g_dev, g_rtClearPass, nullptr); g_rtClearPass = VK_NULL_HANDLE; }
    g_dev = VK_NULL_HANDLE;
}

uint32_t DrawRecordOffscreenVk(VkCommandBuffer_T* cmd, const float area[4], const DrawList& draws,
                               uint32_t frontBuffer, uint32_t frameSlot)
{
    g_presentView = VK_NULL_HANDLE;
    if (!g_pipeLayout || frameSlot >= g_frameRes.size()) return 0;
    FrameResources& fr = g_frameRes[frameSlot];
    for (auto& d : fr.release)
    {
        if (d.fb) vkDestroyFramebuffer(g_dev, d.fb, nullptr);
        if (d.view) vkDestroyImageView(g_dev, d.view, nullptr);
        if (d.img) vkDestroyImage(g_dev, d.img, nullptr);
        if (d.buf) vkDestroyBuffer(g_dev, d.buf, nullptr);
        if (d.mem) vkFreeMemory(g_dev, d.mem, nullptr);
    }
    fr.release.clear();
    for (auto& o : fr.overflow) DestroyBuf(o);
    fr.overflow.clear();
    fr.ubo.used = 0;
    fr.upload.used = 0;
    vkResetDescriptorPool(g_dev, fr.texPool, 0);
    fr.texSetsUsed = 0;
    g_prevDraw = nullptr;
    g_prevRawValid = false;
    g_activePass = nullptr;
    ++g_frameCounter;

    // Drain physical memory invalidation queue
    std::vector<std::pair<uint32_t, uint32_t>> invalidRanges;
    if (g_invalidPhysicalPending.load(std::memory_order_acquire))
    {
        {
            std::lock_guard<std::mutex> g(g_invalidPhysicalLock);
            invalidRanges.swap(g_invalidPhysical);
            g_invalidPhysicalPending.store(false, std::memory_order_release);
        }
        for (auto it = g_resolved.begin(); it != g_resolved.end();)
        {
            uint32_t dest = it->first;
            bool hit = false;
            for (auto [r0, r1] : invalidRanges) if (dest >= r0 && dest < r1) { hit = true; break; }
            if (hit)
            {
                for (auto& [sw, v] : it->second.viewBySwizzle) fr.release.push_back({ VK_NULL_HANDLE, v, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE });
                if (it->second.img) fr.release.push_back({ it->second.img, VK_NULL_HANDLE, it->second.mem, VK_NULL_HANDLE, VK_NULL_HANDLE });
                it = g_resolved.erase(it);
            }
            else ++it;
        }
    }

    if (g_dummyTex.layout == VK_IMAGE_LAYOUT_UNDEFINED)
        TransitionImage(cmd, g_dummyTex.img, g_dummyTex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    DrainHdUploads(cmd, fr);

    float scale = std::max({ 1.0f, area[2] / kGameWidth, float(std::clamp(GetSettings().renderScale, 1, 4)) });
    if (std::fabs(scale - g_scale) > 0.001f)
    {
        ResetEdram(fr);
        g_scale = scale;
        Log("[draw-vk] render scale %.2f", g_scale);
    }

    uint32_t executed = 0;
    for (size_t i = 0; i < draws.size(); ++i)
    {
        const DrawRecord& d = *draws[i];
        uint32_t mode = d.Reg(0x2208) & 7;
        if (mode == 6)
        {
            if (Resolve(cmd, fr, draws, i, frontBuffer)) executed++;
            continue;
        }
        if (mode != 4) continue;
        HostTarget* t = TargetFor(d);
        if (!t) continue;
        if (ExecuteDraw(cmd, fr, d, *t)) executed++;
    }
    EndActivePass(cmd);
    g_prevDraw = nullptr;
    g_prevRawValid = false;

    // Pick front buffer to blit in DrawBlitVk and transition it to SHADER_READ_ONLY_OPTIMAL.
    auto front = frontBuffer ? g_resolved.find(frontBuffer) : g_resolved.end();
    if (front != g_resolved.end() && front->second.img)
    {
        auto& r = front->second;
        TransitionImage(cmd, r.img, r.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        // Identity view (no swapRB) for direct present blit.
        g_presentView = ResolvedView(r, 0xFFFFFFFFu);
        g_presentTexW = r.hostW;
        g_presentTexH = r.hostH;
        g_presentU = std::min(1.0f, kGameWidth / float(r.gameW));
        g_presentV = std::min(1.0f, kGameHeight / float(r.gameH));
    }
    else
    {
        HostTarget* widest = nullptr;
        for (auto& [k, t] : g_targets) if (!widest || t.gameW > widest->gameW) widest = &t;
        if (widest && widest->tex.img)
        {
            TransitionImage(cmd, widest->tex.img, widest->tex.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            g_presentView = widest->tex.view;
            g_presentTexW = widest->hostW;
            g_presentTexH = widest->hostH;
            g_presentU = std::min(1.0f, kGameWidth / float(widest->gameW));
            g_presentV = kGameHeight / float(kRtGameHeight);
        }
    }

    if (!invalidRanges.empty())
    {
        for (auto it = g_textures.begin(); it != g_textures.end();)
        {
            if (it->second.lastFrame >= g_frameCounter) { ++it; continue; }
            const uint32_t start = it->first.address & 0x1FFFFFFFu;
            const uint64_t end = uint64_t(start) + std::max(1u, it->second.guestBytes);
            bool hit = false;
            for (auto [lo, hi] : invalidRanges) if (start < hi && end > lo) { hit = true; break; }
            if (!hit) { ++it; continue; }
            if (it->second.hdToken) g_hdPending.erase(it->second.hdToken);
            DeferFreeTex(fr, it->second.tex);
            it = g_textures.erase(it);
        }
    }
    if ((g_frameCounter % 600) == 0)
    {
        for (auto it = g_textures.begin(); it != g_textures.end();)
        {
            const uint64_t maxIdle = it->second.isHd ? 1800ull : 600ull;
            if (g_frameCounter - it->second.lastFrame > maxIdle)
            {
                if (it->second.hdToken) g_hdPending.erase(it->second.hdToken);
                DeferFreeTex(fr, it->second.tex);
                it = g_textures.erase(it);
            }
            else ++it;
        }
    }
    return executed;
}

void DrawBlitVk(VkCommandBuffer_T* cmd, uint32_t rtW, uint32_t rtH, const float area[4],
                uint32_t frontBuffer, uint32_t frameSlot)
{
    (void)rtW; (void)rtH; (void)frontBuffer;
    if (!g_blitPipe || !g_presentView || frameSlot >= g_frameRes.size()) return;
    FrameResources& fr = g_frameRes[frameSlot];
    uint32_t sharedOff = 0;
    float* cb = reinterpret_cast<float*>(AllocUbo(fr, kSharedCbSize, sharedOff));
    if (!cb) return;
    cb[0] = g_presentU; cb[1] = g_presentV; cb[2] = 0.0f; cb[3] = 0.0f;
    cb[4] = 1.0f / float(std::max(1u, g_presentTexW));
    cb[5] = 1.0f / float(std::max(1u, g_presentTexH));
    cb[6] = GetSettings().fxaa ? 1.0f : 0.0f;
    cb[7] = 0.0f;

    VkImageView views[kSlotsPerDraw];
    VkSampler smps[kSlotsPerDraw];
    for (uint32_t i = 0; i < kSlotsPerDraw; ++i)
    {
        views[i] = (i == 0) ? g_presentView : g_dummyTex.view;
        smps[i] = g_defaultLinearSampler;
    }
    VkDescriptorSet texSet = AllocTexSet(fr, views, smps);
    if (!texSet) return;

    VkViewport vp{ area[0], area[1], area[2], area[3], 0.0f, 1.0f };
    int32_t sx = std::max<int32_t>(0, int32_t(area[0]));
    int32_t sy = std::max<int32_t>(0, int32_t(area[1]));
    uint32_t sw = std::min<uint32_t>(rtW > uint32_t(sx) ? rtW - uint32_t(sx) : 1u, uint32_t(std::max(1.0f, area[2] + 0.5f)));
    uint32_t sh = std::min<uint32_t>(rtH > uint32_t(sy) ? rtH - uint32_t(sy) : 1u, uint32_t(std::max(1.0f, area[3] + 0.5f)));
    VkRect2D sc{ { sx, sy }, { sw, sh } };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_blitPipe);
    uint32_t dynOffs[3] = { sharedOff, 0, 0 };
    VkDescriptorSet sets[2] = { fr.uboSet, texSet };
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeLayout, 0, 2, sets, 3, dynOffs);
    vkCmdDraw(cmd, 3, 1, 0, 0);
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
