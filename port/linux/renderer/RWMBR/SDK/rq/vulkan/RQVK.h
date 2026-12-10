// PC: the render queue's Vulkan backend (#4687), beside rq/es2's GL ES 2 one: the same commands (RQCommands.inl),
// executed on the render queue's thread with Vulkan 1.3 (dynamic rendering, extended dynamic state) and
// VK_KHR_push_descriptor. Not Android's: the port's own, built in place of rq/es2 with GTASA_PORT_RENDERER=vulkan
// (docs/linux-port.md#vulkan).
//
// Its images keep GL's row order: nothing is flipped as it's drawn (a vertex shader's clip space is GL's, its depth
// mapped to Vulkan's 0..1), so a render target's first row is the bottom one as in a GL framebuffer, a viewport or
// scissor rectangle has GL's numbers, and GL's counter-clockwise front faces are Vulkan's clockwise ones. Only the
// swap's pass to the window turns the back buffer the right way up.
#pragma once

#if defined(__ANDROID__)
#include <volk.h>
#else
#include <vulkan/vulkan.h>
#endif

#include <string>
#include <vector>

#include "../RenderQueue.h"
#include "../RQBuffer.h"
#include "../RQRenderTarget.h"
#include "../RQShader.h"
#include "../RQTexture.h"
#include "RQVKGLSL.h"

// a vector's elements (its data(), which VC7's C++ library, the Windows exe's, #4724, doesn't have), NULL if it's empty
template <typename T> inline T *Data(std::vector<T> &v) { return v.empty() ? NULL : &v[0]; }
template <typename T> inline const T *Data(const std::vector<T> &v) { return v.empty() ? NULL : &v[0]; }

// defined in ../RenderQueue.cpp, set by rqInit
extern int RQMaxBones;

// a piece of one of RQVKMemory.cpp's blocks
struct VKAllocation
{
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    void *mapped = NULL;  // where it's host-visible
    void *block = NULL;
    uint32_t type = 0;
    bool linear = false;
};

// an image and its view, with what the backend tracks of it
struct VKImage
{
    VkImage image = VK_NULL_HANDLE;
    VKAllocation memory;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView attachmentView = VK_NULL_HANDLE;  // view's twin without its swizzle, when it has one: what's drawn to
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    unsigned width = 0, height = 0, mips = 1;
    bool drawnTo = false;  // written as an attachment since the last barrier: sampling it needs one
    bool sampled = false;  // sampled since it was last drawn to: drawing to it again waits for those reads
    unsigned recorded = 0;  // the vkFrameSerial of the last frame whose commands use it (its uploads are then theirs)
    unsigned uploaded = 0;  // the upload commands' batch (RQVKDevice.cpp) that turns it to SHADER_READ_ONLY_OPTIMAL
};

// a buffer and its memory (mapped where it's host-visible)
struct VKBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VKAllocation memory;
    void *mapped = NULL;
    VkDeviceSize size = 0;
};

// a slice of the frame's ring buffer: where data for this frame's commands goes (vertices, indices, uniforms, uploads)
struct VKSlice
{
    VkBuffer buffer;
    VkDeviceSize offset;
    void *mapped;
};

class VKTexture;
class VKRenderTarget;
class VKShader;

namespace vk {

extern VkInstance instance;
extern VkPhysicalDevice physicalDevice;
extern VkDevice device;
extern VkQueue queue;
extern VkPhysicalDeviceProperties properties;
extern VkPhysicalDeviceFeatures features;
extern VkFormat depthFormat;
extern VkDescriptorSetLayout setLayout;
extern VkPipelineLayout pipelineLayout;
extern PFN_vkCmdPushDescriptorSetKHR cmdPushDescriptorSet;

// the frame's command buffer, begun when the first command needs it
VkCommandBuffer Cmd();
// ends the dynamic rendering if it's on (transfers and barriers come outside it)
void EndRendering();
// a barrier between what's recorded and what's next (outside a rendering), from the stages and accesses before it to
// those after
void Barrier(VkPipelineStageFlags srcStages, VkAccessFlags srcAccess, VkPipelineStageFlags dstStages,
             VkAccessFlags dstAccess);
// the image into a layout, with a barrier from what its old layout is for to what its new one is (in the frame's
// commands, or with cmd those of another command buffer)
void Transition(VKImage &image, VkImageLayout layout, VkCommandBuffer cmd = VK_NULL_HANDLE);
// the frame's upload commands (RQVKDevice.cpp): a command buffer submitted before the frame's own, for copies into
// buffers and images that the frame's commands haven't used yet (so nothing ends a rendering for them). Its end makes
// the copies visible to every later command; UploadImage's images are turned to SHADER_READ_ONLY_OPTIMAL there
VkCommandBuffer UploadCmd();
// a texture's mip copied in by the upload commands where its image isn't used by the frame's commands yet (true), or
// false: the caller copies it in the frame's commands
bool UploadImage(VKImage &image, VkBuffer buffer, const VkBufferImageCopy &copy);
// the rendering on the selected target, begun if it isn't
void BeginRendering();
#if defined(__ANDROID__)
// Try an attachment load-op clear when starting a fresh full-target rendering.
bool TryBeginRenderingWithClear(const VkClearAttachment *attachments, uint32_t count);
#endif
// the data of this frame's commands
VKSlice Allocate(VkDeviceSize size, VkDeviceSize alignment);
// run once the frame that's recording has finished on the GPU: a copy of the function (a lambda), kept as
// std::function would keep it, which VC7's C++ library (the Windows exe's, #4724) doesn't have
struct DeferredBase
{
    virtual ~DeferredBase() {}
    virtual void Run() = 0;
};
template <typename Function> struct Deferred : DeferredBase
{
    Function function;
    explicit Deferred(const Function &f) : function(f) {}
    void Run() { function(); }
};
void DeferRun(DeferredBase *deferred);
template <typename Function> void Defer(const Function &destroy) { DeferRun(new Deferred<Function>(destroy)); }
// submits what's recorded and waits for it (a read-back); recording goes on after it
void SubmitAndWait();

// RQVKMemory.cpp's: what memory is for, and a piece of a block for it
enum MemoryUse
{
    MEMORY_DEVICE,  // the GPU's own (device-local)
    MEMORY_SHARED,  // written by the host and device-local where there's such memory (integrated GPUs, CPUs)
    MEMORY_UPLOAD,  // written by the host (the frame's ring, staging)
    MEMORY_READBACK,  // read by the host (cached where there's such memory)
};
void MemoryInit();
void MemoryShutdown();
uint32_t MemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties);
bool HasMemory(VkMemoryPropertyFlags flags);
bool AllocateMemory(const VkMemoryRequirements &requirements, MemoryUse use, bool linear, VKAllocation &allocation);
void FreeMemory(VKAllocation &allocation);
// a buffer in memory for that use (mapped where it's host-visible)
bool CreateBuffer(VKBuffer &buffer, VkDeviceSize size, VkBufferUsageFlags usage, MemoryUse use = MEMORY_UPLOAD);
// a buffer with its data, for vertices or indices: device-local, filled through the frame's ring and the upload
// commands, or written in place where the device's memory is the host's ($GTASA_PORT_VULKAN_STAGING=1 or 0 forces
// one or the other)
bool CreateStaticBuffer(VKBuffer &buffer, const void *data, VkDeviceSize size, VkBufferUsageFlags usage);
void DestroyBuffer(VKBuffer &buffer);  // deferred
void FreeBufferNow(VKBuffer &buffer);  // once nothing uses it
bool CreateImage(VKImage &image, unsigned width, unsigned height, unsigned mips, VkFormat format,
                 VkImageUsageFlags usage, VkImageAspectFlags aspect, const VkComponentMapping *swizzle = NULL,
                 VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
void DestroyImage(VKImage &image);  // deferred
// a module of a source's SPIR-V: from the cache on disk or shaderc, or the precompiled table (the Windows exe); NULL
// if it can't be made, named by its shader's flags
VkShaderModule CompileGLSL(const std::string &source, bool vertex, const char *name, unsigned flags);

// the caches on disk (RQVKCache.cpp, #4717): the pipeline cache every pipeline is made with, loaded at the start and
// saved when it has grown (at most every 300 frames, or forced), and the SPIR-V of each GLSL source
extern VkPipelineCache pipelineCache;
void CacheInit();
void CachePipelineMade();
void CacheSave(int frame, bool force);
bool CacheLoadSPIRV(uint64_t key, std::vector<uint32_t> &code);
void CacheStoreSPIRV(uint64_t key, const void *code, size_t size);
// a shader flag set the precompiled table lacks, kept in vulkan/missing-shaders.txt
void CacheNoteMissingShader(unsigned flags);

// $GTASA_PORT_VULKAN_STATS: a line a frame on stderr (RQVKDevice.cpp's Present) with the frame's time on the render
// queue's thread and these counters, for the measurements of #4716/#4717
struct Stats
{
    unsigned memoryLive;  // VkDeviceMemory allocations alive (maxMemoryAllocationCount's count)
    unsigned memoryMade;  // vkAllocateMemory calls, in all
    unsigned compiles;  // GLSL compiled by shaderc
    unsigned spirvLoads;  // SPIR-V read from the cache instead (RQVKCache.cpp)
    unsigned long long compileNs;
    unsigned pipelines;  // pipelines made
    unsigned long long pipelineNs;
};
extern Stats stats;
extern bool statsEnabled;

// the back buffer's images (RQVKDevice.cpp): BackColor is the resolve of a multisampled back buffer (PC's
// Antialiasing, docs/linux-port.md#antialiasing), up to date after ResolveBack, which whatever reads it calls first;
// BackSamples is the count the draws into the back buffer rasterize with (its depth's)
VKImage *BackColor();
VKImage *BackDepth();
VkSampleCountFlagBits BackSamples();
void ResolveBack();
// the selected render target: NULL for the back buffer
extern VKRenderTarget *currentTarget;
// the target's images (the back buffer's for NULL) and its size
VKImage *TargetColor(VKRenderTarget *target);
VKImage *TargetDepth(VKRenderTarget *target);
void TargetSize(VKRenderTarget *target, unsigned &width, unsigned &height);

// the state's (RQVKState.cpp): marks the dynamic state to be set again on a new command buffer
void InvalidateState();
// GL's viewport and scissor (GL's numbers: RQVK.h), and what glClear reads of the state
void SetViewport(int x, int y, int width, int height);
void SetScissor(bool enabled, int x, int y, int width, int height);
bool ClearRect(int &x, int &y, int &width, int &height);
bool DepthWriteEnabled();
uint32_t StencilWriteMask();
void TargetChanged();
// before a draw: the pipeline for the shader, the vertex layout and the topology, bound, and the dynamic state
bool PrepareDraw(VKShader *shader, VkPrimitiveTopology topology, const uint32_t *strides, const VkFormat *formats);
// the textures the draws sample (RQVKTexture.cpp): slot's, or a black one; made readable before the rendering begins
void PrepareTextures(VKShader *shader);
void TextureDescriptor(unsigned slot, VkDescriptorImageInfo &info);
void TexturesInit();
void TexturesShutdown();

}  // namespace vk

// the main thread's side of the shader's constants, as ES2Shader's (es2/RQES2.h): sent with rqSelectShader when they
// change
struct VKVectorBinding
{
    float value[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    unsigned numVals = 4;
    bool isDirty = true;
};

struct VKMatrixBinding
{
    float value[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    bool isDirty = true;
};

// a shader (RQVKShader.cpp): the ES2 builder's GLSL, as Vulkan GLSL (RQVKGLSL.h) and SPIR-V, and its uniforms' block
class VKShader : public RQShader
{
public:
    // the main thread's
    VKVectorBinding vBindings[SCV_MAX];
    VKMatrixBinding mBindings[SCM_MAX];
    static float colorAttribute[4];
    static bool colorAttributeDirty;
    // the render queue's
    VkShaderModule vertexModule = VK_NULL_HANDLE, pixelModule = VK_NULL_HANDLE;
    unsigned id = 0;  // the pipelines' key
    std::vector<VKUniform> uniforms;
    int vectorOffsets[SCV_MAX];
    int vectorSizes[SCV_MAX];
    int matrixOffsets[SCM_MAX];
    int matrixSizes[SCM_MAX];  // 9 or 16
    int bonesOffset = -1;
    unsigned bonesCapacity = 0;
    std::vector<unsigned char> block;  // the uniforms' std140 block
    bool blockDirty = true;
    VkBuffer blockBuffer = VK_NULL_HANDLE;
    VkDeviceSize blockOffset = 0;
    unsigned blockFrame = ~0u;
    unsigned attributeMask = 0;  // the VAT_ locations the vertex shader reads
    unsigned samplerMask = 0;  // the texture slots the pixel shader samples
    unsigned flags = 0;

    VKShader();
    virtual ~VKShader();
    bool Build(const char *pCode, const char *vCode);
    virtual void SetVectorConstant(RQShaderVectorConstantID id, const float *val, int numVals);
    virtual void SetMatrixConstant(RQShaderMatrixConstantID id, const float *val);
    virtual void SetBonesConstant(int boneCount, const float *val);
    virtual void SetColorAttribute(const float *val);
    virtual void Select();
    static VKShader *activeShader;
};

// the frame's counter (RQVKDevice.cpp), for what's valid within one frame's ring buffer
extern unsigned vkFrameSerial;
// GL's constant colour attribute (glVertexAttrib4fv(VAT_Color)): a disabled VAT_Color reads it
extern float vkConstantColor[4];
