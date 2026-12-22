// Xenos draw translation: types shared by the command processor (gpu.cpp), the shader
// translator (xenos_shader.cpp) and the D3D12 draw executor (draw.cpp).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Register indices (dwords) used by draw translation.
namespace xreg
{
    constexpr uint32_t ALU_CONSTANTS = 0x4000;      // VS c0-c255 at 0x4000, PS c0-c255 at 0x4400
    constexpr uint32_t FETCH_CONSTANTS = 0x4800;    // 32 slots x 6 dwords (texture) = 96 x 2 (vertex)
    constexpr uint32_t BOOL_CONSTANTS = 0x4900;     // 8 dwords = 256 bits
    constexpr uint32_t LOOP_CONSTANTS = 0x4908;     // 32 dwords
    constexpr uint32_t STATE_BASE = 0x2000;         // render state block captured per draw
    constexpr uint32_t STATE_COUNT = 0x400;
    constexpr uint32_t RB_SURFACE_INFO = 0x2000;
    constexpr uint32_t RB_COLOR_INFO = 0x2001;
    constexpr uint32_t PA_SC_WINDOW_OFFSET = 0x2080;
    constexpr uint32_t PA_SC_WINDOW_SCISSOR_TL = 0x2081;
    constexpr uint32_t PA_SC_WINDOW_SCISSOR_BR = 0x2082;
    constexpr uint32_t RB_COLOR_MASK = 0x2104;
    constexpr uint32_t RB_ALPHA_REF = 0x210E;
    constexpr uint32_t PA_CL_VPORT_XSCALE = 0x210F; // XSCALE, XOFFSET, YSCALE, YOFFSET, ZSCALE, ZOFFSET
    constexpr uint32_t RB_DEPTHCONTROL = 0x2200;
    constexpr uint32_t RB_BLENDCONTROL0 = 0x2201;
    constexpr uint32_t RB_COLORCONTROL = 0x2202;
    constexpr uint32_t PA_SU_SC_MODE_CNTL = 0x2205;
    constexpr uint32_t PA_CL_VTE_CNTL = 0x2206;
}

// One vertex attribute read by a vfetch instruction of a vertex shader.
struct XVertexElement
{
    uint32_t fetchSlot = 0;        // vertex fetch constant index (0-95)
    uint32_t offsetDwords = 0;     // from the vertex start
    uint32_t strideDwords = 0;
    uint32_t format = 0;           // Xenos VertexFormat
    bool isSigned = false;         // formatCompAll
    bool isInteger = false;        // numFormatAll (0 = normalized fraction)
    uint32_t semanticIndex = 0;    // TEXCOORD<n> in the translated shader
};

// Static facts about a shader's microcode (computed once per hash).
struct ShaderInfo
{
    bool isPixel = false;
    std::vector<XVertexElement> vertexElements;   // vertex shaders
    uint32_t textureSlotMask = 0;                // texture fetch slots used
    uint32_t vertexSlotMask[3] = {};             // vertex fetch slots used (96 bits)
};

// Walk a shader's control flow and fetch instructions (microcode as big-endian dwords).
ShaderInfo AnalyzeShader(bool pixel, const std::vector<uint32_t>& beWords);

// Microcode -> HLSL (XenosRecomp) -> DXIL (dxcompiler.dll). Cached by hash; null on failure.
struct TranslatedShader
{
    ShaderInfo info;
    std::vector<uint8_t> dxil;
};
std::shared_ptr<const TranslatedShader> TranslateShader(uint64_t hash, bool pixel, const std::vector<uint32_t>& beWords);
void PrefetchShader(uint64_t hash, bool pixel, std::vector<uint32_t> beWords);
// Plain HLSL -> DXIL with the same compiler (runtime-owned shaders, e.g. the present blit).
bool CompileHlsl(const std::string& hlsl, const wchar_t* target, std::vector<uint8_t>& dxil, std::string& errors);

// A vertex buffer copied out of guest memory at draw time, byte-swapped to little-endian.
struct VertexStream
{
    uint32_t fetchSlot = 0;
    std::vector<uint8_t> data;
};

struct TextureSnapshot;   // see below

// Everything needed to replay one draw on the host, captured when the GPU thread executes it.
struct DrawRecord
{
    uint64_t vsHash = 0, psHash = 0;
    std::shared_ptr<const std::vector<uint32_t>> vsCode, psCode;
    uint32_t prim = 0, numIndices = 0;
    uint32_t vsConsts[1024], psConsts[1024];   // 256 float4 each
    uint32_t bools[8], loops[32];
    uint32_t fetch[32 * 6];
    uint32_t state[xreg::STATE_COUNT];
    std::vector<VertexStream> streams;
    uint32_t textureSlotMask = 0;
    std::shared_ptr<const TextureSnapshot> textures[32];   // per texture fetch slot used by the shaders
    uint32_t Reg(uint32_t index) const { return state[index - xreg::STATE_BASE]; }
};

using DrawList = std::vector<std::shared_ptr<const DrawRecord>>;

// GPU thread -> renderer: the draws of one finished frame (at VdSwap's marker).
// frontBuffer: physical address of the texture VdSwap displays (0 if unknown).
void RendererSubmitDraws(DrawList&& draws, uint32_t frontBuffer);
// The title flipped to its next queued frame (hooks.cpp, from its vblank / flip handlers).
void RendererGuestFlip();

// Host draw execution: D3D12 (draw.cpp on Windows) or Vulkan (draw_vk.cpp on Linux/macOS).
#ifdef _WIN32
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
bool DrawInit(ID3D12Device* device, uint32_t framesInFlight);
// Record `draws` into `list` (render target already bound state: RENDER_TARGET), using the
// per-frame resources of `frameSlot` (the caller has waited for that slot's previous frame).
// Returns the number of draws executed.
// Draws go to host render targets (EDRAM model); resolves copy into host textures. The texture
// resolved to `frontBuffer` (else the widest render target) is then scaled into `rtvHandle`
// (the back buffer, state RENDER_TARGET) at `gameArea` = {x, y, width, height}.
uint32_t DrawFrame(ID3D12GraphicsCommandList* list, size_t rtvHandle, uint32_t rtWidth, uint32_t rtHeight,
                   const float gameArea[4], const DrawList& draws, uint32_t frontBuffer, uint32_t frameSlot);
#else
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;
struct VkCommandBuffer_T;
struct VkRenderPass_T;
struct VkFramebuffer_T;
bool DrawInitVk(VkPhysicalDevice_T* physDevice, VkDevice_T* device, uint32_t queueFamily, VkQueue_T* queue,
                VkRenderPass_T* swapRenderPass, uint32_t framesInFlight);
void DrawShutdownVk();
// Record Xenos offscreen EDRAM draws + resolves into `cmd` BEFORE the swapchain render pass begins,
// then call DrawBlitVk inside the swapchain render pass (before ImGui overlay) to present the front buffer.
uint32_t DrawRecordOffscreenVk(VkCommandBuffer_T* cmd, const float gameArea[4], const DrawList& draws,
                               uint32_t frontBuffer, uint32_t frameSlot);
void DrawBlitVk(VkCommandBuffer_T* cmd, uint32_t rtWidth, uint32_t rtHeight, const float gameArea[4],
                uint32_t frontBuffer, uint32_t frameSlot);
#endif

// Texture decoding shared with the preview (render.cpp): mip 0 to BGRA8.
struct GuestTextureInfo;
bool DecodeGuestTexture(const GuestTextureInfo& t, std::vector<uint32_t>& out, const uint8_t* snapshot = nullptr, size_t snapshotSize = 0);
bool GuestTextureFootprint(const GuestTextureInfo& t, uint32_t& bytes);
// DXT textures uploaded as they are (BC1/2/3): copies mip 0's blocks in row order into `dst`
// (rows of `dstPitch` bytes), byte order fixed. False if the texture can't go this way
// (not DXT, size not a multiple of 4, byte order 8in32/16in32, footprint not readable).
bool CopyGuestDxtBlocks(const GuestTextureInfo& t, uint8_t* dst, uint32_t dstPitch, const uint8_t* snapshot, size_t snapshotSize);
bool GuestR8Uploadable(const GuestTextureInfo& t);
bool CopyGuestR8(const GuestTextureInfo& t, uint8_t* dst, uint32_t dstPitch, const uint8_t* snapshot, size_t snapshotSize);
bool GuestDxtUploadable(const GuestTextureInfo& t, uint32_t& bytesPerBlock);

// Queue invalidation on free or reuse. Each cache drains on its owning thread.
void GpuInvalidatePhysical(uint32_t physBase, uint32_t size);
void DrawInvalidatePhysical(uint32_t physBase, uint32_t size);

// Texture memory copied when a draw is recorded (the title may overwrite it right after the
// GPU signals the draw done, e.g. Bink's next movie frame). Shared between draws while the
// memory is unchanged.
struct TextureSnapshot
{
    uint32_t address = 0;              // guest address of mip 0
    uint64_t id = 0;                   // unique content generation id (draw.cpp caches by id without pinning data)
    std::vector<uint8_t> data;         // the footprint, as in memory (empty on lightweight cache-hit tokens)
};
