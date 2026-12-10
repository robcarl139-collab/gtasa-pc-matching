// PC: the Vulkan backend's textures and render targets (#4687), rq/es2/RQES2Texture.cpp's commands. PC's formats:
// 8888 as it is, 888 widened to 8888, the 16-bit ones in Vulkan's packed formats of the same bit order where the
// device samples them (else widened), luminance through a swizzle, DXT1/1A/3/5 as BC1 (RGB, RGBA), BC2 and BC3 (else
// decompressed by RWMBR's DXTTextureSwizzler). Each texture's sampler is GL's texture parameters. A render target's
// texture is its colour attachment (kept in GENERAL, sampled there), with a depth and stencil image of its own or
// shared; the back buffer (RQVKDevice.cpp) is the NULL target. The camera's copy of the back buffer into a texture is a
// blit on the GPU (rqTextureFromBackBuffer, #4650's).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <map>

#include "RQVK.h"
#include "../RQVector.h"
#include "../../../../OSWrapper/OS_BASE/OS/OSSystem.h"

// defined in DXTTextureSwizzler.cpp
void *ConvertDXTToRaw8888(const void *src, RQTextureFormat format, unsigned int w, unsigned int h);

class VKTexture : public RQTexture
{
public:
    VKImage image;
    bool isTarget = false;
    // how the image is converted at an upload (Convert), and its sampler's state (GL's texture parameters)
    int conversion = 0;
    RQWrapMode wrapS = WM_Clamp, wrapT = WM_Clamp;
    RQMipMode mip = MM_None;
    RQAnisoMode aniso = AM_Normal;

    VKTexture(RQTextureFormat f, unsigned int w, unsigned int h, bool mips)
        : RQTexture(f, w, h, mips)
    {
    }
    VKTexture(RQRenderTarget *forTarget, unsigned int w, unsigned int h)
        : RQTexture(forTarget->GetColorType() == TCT_RGB_565 ? TF_RGB_565 : TF_RGBA_8888, w, h, false)
    {
        target = forTarget;
        isTarget = true;
    }
    virtual ~VKTexture();
    VkImageLayout ReadLayout() const
    {
        return isTarget ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    // the main thread's: RQES2Texture.cpp's ES2Texture::UploadMip and Select
    virtual void UploadMip(unsigned int mipLevel, const void *data);
    virtual void Select(unsigned int slot);
};

class VKRenderTarget : public RQRenderTarget
{
public:
    VKImage depth;
    VKRenderTarget(unsigned int width, unsigned int height, RQTargetColorType colorType, RQTargetDepthType depthType)
        : RQRenderTarget(colorType, depthType)
    {
        targetTexture = new VKTexture(this, width, height);
    }
    VKRenderTarget(unsigned int width, unsigned int height, RQTargetColorType colorType, VKRenderTarget *shared)
        : RQRenderTarget(colorType, shared->GetDepthType())
    {
        sharedDepth = shared;
        targetTexture = new VKTexture(this, width, height);
    }
    VKTexture *Texture() { return (VKTexture *)targetTexture; }
};

namespace {

enum
{
    CONVERT_NONE,
    CONVERT_RGB888,
    CONVERT_565,
    CONVERT_5551,
    CONVERT_4444,
    CONVERT_DXT,
    CONVERT_UNSUPPORTED,
};

VKTexture *slotTextures[3];
VKImage blackImage;
std::map<unsigned, VkSampler> samplers;

bool Samples(VkFormat format, VkFormatFeatureFlags feature = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
{
    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(vk::physicalDevice, format, &properties);
    return (properties.optimalTilingFeatures & feature) == feature;
}

VkSampler Sampler(const VKTexture *tex)
{
    unsigned key = tex->wrapS | tex->wrapT << 1 | tex->mip << 2 | tex->aniso << 4;
    VkSampler &sampler = samplers[key];
    if (sampler)
        return sampler;
    VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = info.minFilter = VK_FILTER_LINEAR;
    // GL_LINEAR (the base level only), GL_LINEAR_MIPMAP_NEAREST or GL_LINEAR_MIPMAP_LINEAR
    info.mipmapMode = tex->mip == MM_LinearLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.maxLod = tex->mip == MM_None ? 0.0f : VK_LOD_CLAMP_NONE;
    info.addressModeU =
        tex->wrapS == WM_Repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV =
        tex->wrapT == WM_Repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    // RQES2Texture.cpp's anisotropy: 2, or 4 for AM_High, where the device has it
    if (RQHasCap(RQC_Aniso))
    {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = tex->aniso == AM_High ? 4.0f : 2.0f;
        if (info.maxAnisotropy > vk::properties.limits.maxSamplerAnisotropy)
            info.maxAnisotropy = vk::properties.limits.maxSamplerAnisotropy;
    }
    if (vkCreateSampler(vk::device, &info, NULL, &sampler) != VK_SUCCESS)
        sampler = VK_NULL_HANDLE;
    return sampler;
}

// the image's format for PC's texture format, and how its data is converted
VkFormat TextureFormat(RQTextureFormat format, int &conversion, VkComponentMapping &swizzle)
{
    conversion = CONVERT_NONE;
    swizzle.r = swizzle.g = swizzle.b = swizzle.a = VK_COMPONENT_SWIZZLE_IDENTITY;
    switch (format)
    {
    case TF_RGBA_8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case TF_RGB_888:
        conversion = CONVERT_RGB888;
        return VK_FORMAT_R8G8B8A8_UNORM;
    // GL's GL_UNSIGNED_SHORT_5_6_5, _5_5_5_1 and _4_4_4_4 have red in the top bits, as Vulkan's R*_PACK16
    case TF_RGB_565:
        if (Samples(VK_FORMAT_R5G6B5_UNORM_PACK16))
            return VK_FORMAT_R5G6B5_UNORM_PACK16;
        conversion = CONVERT_565;
        return VK_FORMAT_R8G8B8A8_UNORM;
    case TF_RGBA_5551:
        if (Samples(VK_FORMAT_R5G5B5A1_UNORM_PACK16))
            return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
        conversion = CONVERT_5551;
        return VK_FORMAT_R8G8B8A8_UNORM;
    case TF_RGBA_4444:
        if (Samples(VK_FORMAT_R4G4B4A4_UNORM_PACK16))
            return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
        conversion = CONVERT_4444;
        return VK_FORMAT_R8G8B8A8_UNORM;
    // GL_LUMINANCE (L, L, L, 1) and GL_LUMINANCE_ALPHA (L, L, L, A)
    case TF_L_8:
        swizzle.r = swizzle.g = swizzle.b = VK_COMPONENT_SWIZZLE_R;
        swizzle.a = VK_COMPONENT_SWIZZLE_ONE;
        return VK_FORMAT_R8_UNORM;
    case TF_LA_88:
        swizzle.r = swizzle.g = swizzle.b = VK_COMPONENT_SWIZZLE_R;
        swizzle.a = VK_COMPONENT_SWIZZLE_G;
        return VK_FORMAT_R8G8_UNORM;
    case TF_DXT1:
    case TF_DXT1A:
    case TF_DXT3:
    case TF_DXT5:
    {
        static const VkFormat bc[4] = {VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                       VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK};
        VkFormat f = bc[format - TF_DXT1];
        if (vk::features.textureCompressionBC && Samples(f))
            return f;
        conversion = CONVERT_DXT;
        return VK_FORMAT_R8G8B8A8_UNORM;
    }
    default:
        // ATC, PVRTC and ETC1, Android's GPUs' formats, which PC's textures never are
        conversion = CONVERT_UNSUPPORTED;
        return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

unsigned char Expand(unsigned value, unsigned bits) { return (unsigned char)((value * 255 + ((1u << bits) - 1) / 2) / ((1u << bits) - 1)); }

// a mip's pixels as the image's format has them, into the frame's ring
VKSlice ConvertMip(VKTexture *tex, unsigned width, unsigned height, const void *data, unsigned size,
                   VkDeviceSize &bytes)
{
    const unsigned char *src = (const unsigned char *)data;
    VKSlice slice;
    switch (tex->conversion)
    {
    case CONVERT_NONE:
        bytes = size;
        slice = vk::Allocate(size, 16);
        memcpy(slice.mapped, data, size);
        return slice;
    case CONVERT_DXT:
    {
        bytes = (VkDeviceSize)width * height * 4;
        slice = vk::Allocate(bytes, 16);
        void *raw = ConvertDXTToRaw8888(data, tex->GetFormat(), width, height);
        if (raw)
        {
            memcpy(slice.mapped, raw, bytes);
            free(raw);
        }
        else
            memset(slice.mapped, 0, bytes);
        return slice;
    }
    default:
        break;
    }
    bytes = (VkDeviceSize)width * height * 4;
    slice = vk::Allocate(bytes, 16);
    unsigned char *dst = (unsigned char *)slice.mapped;
    for (unsigned i = 0; i < width * height; i++, dst += 4)
    {
        switch (tex->conversion)
        {
        case CONVERT_RGB888:
            dst[0] = src[i * 3];
            dst[1] = src[i * 3 + 1];
            dst[2] = src[i * 3 + 2];
            dst[3] = 255;
            break;
        case CONVERT_565:
        {
            unsigned v = ((const unsigned short *)src)[i];
            dst[0] = Expand(v >> 11, 5);
            dst[1] = Expand((v >> 5) & 63, 6);
            dst[2] = Expand(v & 31, 5);
            dst[3] = 255;
            break;
        }
        case CONVERT_5551:
        {
            unsigned v = ((const unsigned short *)src)[i];
            dst[0] = Expand(v >> 11, 5);
            dst[1] = Expand((v >> 6) & 31, 5);
            dst[2] = Expand((v >> 1) & 31, 5);
            dst[3] = v & 1 ? 255 : 0;
            break;
        }
        case CONVERT_4444:
        {
            unsigned v = ((const unsigned short *)src)[i];
            dst[0] = Expand(v >> 12, 4);
            dst[1] = Expand((v >> 8) & 15, 4);
            dst[2] = Expand((v >> 4) & 15, 4);
            dst[3] = Expand(v & 15, 4);
            break;
        }
        default:
            dst[0] = dst[1] = dst[2] = 0;
            dst[3] = 255;
            break;
        }
    }
    return slice;
}

unsigned MipCount(unsigned width, unsigned height)
{
    unsigned mips = 1;
    while (width > 1 || height > 1)
    {
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
        mips++;
    }
    return mips;
}

}  // namespace

VKTexture::~VKTexture()
{
    for (unsigned i = 0; i < 3; i++)
    {
        if (slotTextures[i] == this)
            slotTextures[i] = NULL;
    }
    vk::DestroyImage(image);
}

namespace vk {

VKImage *TargetColor(VKRenderTarget *target) { return target ? &target->Texture()->image : BackColor(); }

VKImage *TargetDepth(VKRenderTarget *target)
{
    if (!target)
        return BackDepth();
    if (target->GetSharedDepth())
        target = (VKRenderTarget *)target->GetSharedDepth();
    return target->depth.image ? &target->depth : NULL;
}

void TargetSize(VKRenderTarget *target, unsigned &width, unsigned &height)
{
    VKImage *color = TargetColor(target);
    width = color->width;
    height = color->height;
}

void PrepareTextures(VKShader *shader)
{
    for (unsigned slot = 0; slot < 3; slot++)
    {
        VKTexture *tex = slotTextures[slot];
        if (!(shader->samplerMask & (1u << slot)) || !tex || !tex->image.image)
            continue;
        if (tex->image.layout != tex->ReadLayout())
        {
            EndRendering();
            Transition(tex->image, tex->ReadLayout());
        }
        else if (tex->image.drawnTo)
        {
            // a render target drawn to (or copied into), then sampled
            EndRendering();
            Barrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT);
            tex->image.drawnTo = false;
        }
        tex->image.recorded = vkFrameSerial;
        if (tex->isTarget)
            tex->image.sampled = true;
    }
}

void TextureDescriptor(unsigned slot, VkDescriptorImageInfo &info)
{
    VKTexture *tex = slotTextures[slot];
    if (tex && tex->image.image && tex->image.layout == tex->ReadLayout())
    {
        info.sampler = Sampler(tex);
        info.imageView = tex->image.view;
        info.imageLayout = tex->ReadLayout();
    }
    else
    {
        // GL's texture 0 (RQES2Texture.cpp's unbound unit): black
        static VKTexture *none;
        if (!none)
            none = new VKTexture(TF_RGBA_8888, 1, 1, false);
        info.sampler = Sampler(none);
        info.imageView = blackImage.view;
        info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
}

void TexturesInit()
{
    CreateImage(blackImage, 1, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    Transition(blackImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(Cmd(), blackImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    Transition(blackImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void TexturesShutdown() {}

}  // namespace vk

// ---- the main thread's (RQES2Texture.cpp's) ----

void VKTexture::UploadMip(unsigned int mipLevel, const void *data)
{
    unsigned int mipsize = GetMipSize(mipLevel);
    // the pixels go into the queue when they fit; else the queue gets the caller's pointer and is flushed, so the
    // render thread has read them before this returns (ES2Texture::UploadMip's)
    if (renderQueue->HasFree(mipsize + 64))
    {
        renderQueue->QueueCommand(rqTextureMip);
        {
            const VKTexture *send = this;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->QueueData(&mipLevel, sizeof(mipLevel));
        renderQueue->QueueData(&mipsize, sizeof(mipsize));
        unsigned int padded = (mipsize + 3) & ~3;
        renderQueue->QueueData(&padded, sizeof(padded));
        renderQueue->QueueDataAligned(data, mipsize);
        renderQueue->ApplyQueued();
    }
    else
    {
        renderQueue->QueueCommand(rqTextureMip);
        {
            const VKTexture *send = this;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->QueueData(&mipLevel, sizeof(mipLevel));
        renderQueue->QueueData(&mipsize, sizeof(mipsize));
        {
            const unsigned int send = 0;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->QueueDataAligned(&data, sizeof(data));
        renderQueue->ApplyQueued();
        renderQueue->Flush();
    }
}

void VKTexture::Select(unsigned int slot)
{
    selected[slot] = this;
    renderQueue->QueueCommand(rqSelectTexture);
    {
        const VKTexture *send = this;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(&slot, sizeof(slot));
    renderQueue->ApplyQueued();
}

RQTexture *RQTexture::Create(RQTextureFormat f, unsigned int w, unsigned int h, bool mips)
{
    VKTexture *ret = new VKTexture(f, w, h, mips);
    renderQueue->QueueCommand(rqInitTexture);
    {
        const VKTexture *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

void RQTexture::Delete(RQTexture *toDelete)
{
    for (unsigned int i = 0; i < 4; i++)
    {
        if (selected[i] == toDelete)
            selected[i] = NULL;
    }
    renderQueue->QueueCommand(rqDeleteTexture);
    {
        const VKTexture *send = (VKTexture *)toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

void RQTexture::CopyFromBackBuffer(RQTexture *toTexture, const int rect[8])
{
    renderQueue->QueueCommand(rqTextureFromBackBuffer);
    {
        const VKTexture *send = (VKTexture *)toTexture;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->QueueData(rect, 8 * sizeof(int));
    renderQueue->ApplyQueued();
}

RQRenderTarget *RQRenderTarget::Create(unsigned int width, unsigned int height, RQTargetColorType colorType,
                                       RQTargetDepthType depthType)
{
    VKRenderTarget *ret = new VKRenderTarget(width, height, colorType, depthType);
    renderQueue->QueueCommand(rqTargetCreate);
    {
        const VKRenderTarget *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

RQRenderTarget *RQRenderTarget::Create(unsigned int width, unsigned int height, RQTargetColorType colorType,
                                       RQRenderTarget *sharedDepth)
{
    VKRenderTarget *ret = new VKRenderTarget(width, height, colorType, (VKRenderTarget *)sharedDepth);
    renderQueue->QueueCommand(rqTargetCreate);
    {
        const VKRenderTarget *send = ret;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
    return ret;
}

void RQRenderTarget::Select(RQRenderTarget *toSelect, bool force)
{
    if (selected != toSelect || force)
    {
        selected = toSelect;
        renderQueue->QueueCommand(rqTargetSelect);
        {
            const VKRenderTarget *send = (VKRenderTarget *)toSelect;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
        // culling is turned off while a square target is selected, back on otherwise (RQES2Texture.cpp's)
        renderQueue->QueueCommand(rqDisableCull);
        {
            const unsigned int send = toSelect && toSelect->GetWidth() == toSelect->GetHeight();
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
    }
}

void RQRenderTarget::Delete(RQRenderTarget *toDelete)
{
    if (selected == toDelete)
    {
        renderQueue->QueueCommand(rqTargetSelect);
        {
            const VKRenderTarget *send = NULL;
            renderQueue->QueueData(&send, sizeof(send));
        }
        renderQueue->ApplyQueued();
        selected = NULL;
    }
    renderQueue->QueueCommand(rqTargetDelete);
    {
        const VKRenderTarget *send = (VKRenderTarget *)toDelete;
        renderQueue->QueueData(&send, sizeof(send));
    }
    renderQueue->ApplyQueued();
}

// ---- the render queue's ----

void RQ_Command_rqCleanup(char *&qData) {}

void RQ_Command_rqInitTexture(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    VkComponentMapping swizzle;
    VkFormat format = TextureFormat(tex->GetFormat(), tex->conversion, swizzle);
    if (tex->conversion == CONVERT_UNSUPPORTED)
        fprintf(stderr, "renderer: Vulkan: texture format %d isn't PC's: black\n", (int)tex->GetFormat());
    vk::CreateImage(tex->image, tex->GetWidth(), tex->GetHeight(),
                    tex->HasMips() ? MipCount(tex->GetWidth(), tex->GetHeight()) : 1, format,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &swizzle);
}

void RQ_Command_rqDeleteTexture(char *&qData)
{
    VKTexture *toDelete = RQ_PopFromQueue<VKTexture *>(qData);
    delete toDelete;
}

void RQ_Command_rqSelectTexture(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    unsigned int slot = RQ_PopFromQueue<unsigned int>(qData);
    if (slot < 3)
        slotTextures[slot] = tex;
}

void RQ_Command_rqTextureMipMode(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    tex->mip = (RQMipMode)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqTextureAniso(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    tex->aniso = (RQAnisoMode)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqTextureWrap(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    tex->wrapS = (RQWrapMode)RQ_PopFromQueue<unsigned int>(qData);
    tex->wrapT = (RQWrapMode)RQ_PopFromQueue<unsigned int>(qData);
}

void RQ_Command_rqTextureMip(char *&qData)
{
    VKTexture *tex = RQ_PopFromQueue<VKTexture *>(qData);
    unsigned int level = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int dataSize = RQ_PopFromQueue<unsigned int>(qData);
    const void *imgData;
    if (dataSize)
        imgData = RQ_GetDataQueue(qData, size);
    else
        imgData = RQ_PopFromQueueAligned<const void *>(qData);
    if (level >= tex->image.mips || !imgData || tex->conversion == CONVERT_UNSUPPORTED)
        return;
    unsigned width = RQMax(tex->GetWidth() >> level, 1u);
    unsigned height = RQMax(tex->GetHeight() >> level, 1u);
    VkDeviceSize bytes;
    // DXT's data is whole 4x4 blocks (RQTexture::GetMipDimensions); its decompression is at those sizes
    unsigned convertWidth = width, convertHeight = height;
    if (tex->conversion == CONVERT_DXT)
    {
        convertWidth = RQMax(width, 4u);
        convertHeight = RQMax(height, 4u);
    }
    VKSlice slice = ConvertMip(tex, convertWidth, convertHeight, imgData, size, bytes);
    VkBufferImageCopy copy = {};
    copy.bufferOffset = slice.offset;
    copy.bufferRowLength = convertWidth != width ? convertWidth : 0;
    copy.bufferImageHeight = convertHeight != height ? convertHeight : 0;
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.mipLevel = level;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent.width = width;
    copy.imageExtent.height = height;
    copy.imageExtent.depth = 1;
    // through the upload commands, before the frame's, unless the frame's commands have used the image already (a
    // texture changed after it was drawn with: GL's later draws see the new mip, the earlier ones the old)
    if (!tex->isTarget && vk::UploadImage(tex->image, slice.buffer, copy))
        return;
    vk::EndRendering();
    if (tex->image.layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        vk::Transition(tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(vk::Cmd(), slice.buffer, tex->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
}

void RQ_Command_rqTargetCreate(char *&qData)
{
    VKRenderTarget *target = RQ_PopFromQueue<VKRenderTarget *>(qData);
    VKTexture *texture = target->Texture();
    const unsigned int width = texture->GetWidth();
    const unsigned int height = texture->GetHeight();
    // GL_RGB's texture (RQES2Texture.cpp's 565 target) samples an alpha of 1
    VkComponentMapping swizzle = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY,
                                  target->GetColorType() == TCT_RGB_565 ? VK_COMPONENT_SWIZZLE_ONE
                                                                        : VK_COMPONENT_SWIZZLE_IDENTITY};
    vk::CreateImage(texture->image, width, height, 1, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &swizzle);
    if (!target->GetSharedDepth() && target->GetDepthType() != TDT_None)
        // cleared below by vkCmdClearDepthStencilImage, a transfer: VK_IMAGE_USAGE_TRANSFER_DST_BIT (#4719)
        vk::CreateImage(target->depth, width, height, 1, vk::depthFormat,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    vk::EndRendering();
    vk::Transition(texture->image, VK_IMAGE_LAYOUT_GENERAL);
    VkClearColorValue clear = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(vk::Cmd(), texture->image.image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
    if (target->depth.image)
    {
        vk::Transition(target->depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearDepthStencilValue depth = {1.0f, 0};
        VkImageSubresourceRange depthRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(vk::Cmd(), target->depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depth, 1,
                                    &depthRange);
        vk::Transition(target->depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    // the colour's clear, before it's drawn to or sampled
    vk::Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
}

void RQ_Command_rqTargetSelect(char *&qData)
{
    VKRenderTarget *target = RQ_PopFromQueue<VKRenderTarget *>(qData);
    if (target != vk::currentTarget)
        vk::EndRendering();
    vk::currentTarget = target;
    unsigned width, height;
    vk::TargetSize(target, width, height);
    // RQES2Texture.cpp's: the back buffer's viewport is the video mode's
    if (!target)
        vk::SetViewport(0, 0, OS_ScreenGetWidth(), OS_ScreenGetHeight());
    else
        vk::SetViewport(0, 0, width, height);
    vk::TargetChanged();
}

void RQ_Command_rqTargetDelete(char *&qData)
{
    VKRenderTarget *target = RQ_PopFromQueue<VKRenderTarget *>(qData);
    if (target == vk::currentTarget)
    {
        vk::EndRendering();
        vk::currentTarget = NULL;
    }
    if (target->GetTexture())
        delete target->GetTexture();
    vk::DestroyImage(target->depth);
    delete target;
}

// one axis of a blit's two rectangles clipped to their images' sizes (0..srcSize and 0..dstSize), as
// glBlitFramebuffer's: a cut from one cuts the matching length from the other, in their ratio. Either rectangle may run
// backwards (a flip). False when nothing is left
static bool ClipBlit(int32_t &s0, int32_t &s1, int32_t &d0, int32_t &d1, int32_t srcSize, int32_t dstSize)
{
    if (s0 == s1 || d0 == d1)
        return false;
    // the source's ends, then the destination's, each moved inside its image with the other's end it maps to
    for (int pass = 0; pass < 2; pass++)
    {
        int32_t &a0 = pass ? d0 : s0, &a1 = pass ? d1 : s1, &b0 = pass ? s0 : d0, &b1 = pass ? s1 : d1;
        const int32_t size = pass ? dstSize : srcSize;
        const double scale = (double)(b1 - b0) / (double)(a1 - a0);
        const int32_t lo0 = a0, lo1 = a1, from0 = b0;
        int32_t c0 = RQMax(0, RQMin(lo0, size)), c1 = RQMax(0, RQMin(lo1, size));
        if (c0 == c1)
            return false;
        b0 = from0 + (int32_t)floor((c0 - lo0) * scale + 0.5);
        b1 = from0 + (int32_t)floor((c1 - lo0) * scale + 0.5);
        a0 = c0;
        a1 = c1;
        if (b0 == b1)
            return false;
    }
    return true;
}

// the camera's copy into a texture (basprigl.cpp), glBlitFramebuffer's rectangles: the back buffer's and the
// texture's top mip's, either upside down by its corners' order
void RQ_Command_rqTextureFromBackBuffer(char *&qData)
{
    VKTexture *texture = RQ_PopFromQueue<VKTexture *>(qData);
    int rect[8];
    for (int i = 0; i < 8; i++)
        rect[i] = RQ_PopFromQueue<int>(qData);
    if (!texture->image.image || !Samples(texture->image.format, VK_FORMAT_FEATURE_BLIT_DST_BIT))
        return;
    vk::ResolveBack();
    VKImage *back = vk::BackColor();
    VkImageBlit blit = {};
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource = blit.srcSubresource;
    for (int corner = 0; corner < 2; corner++)
    {
        blit.srcOffsets[corner].x = rect[corner * 2];
        blit.srcOffsets[corner].y = rect[corner * 2 + 1];
        blit.srcOffsets[corner].z = corner;
        blit.dstOffsets[corner].x = rect[4 + corner * 2];
        blit.dstOffsets[corner].y = rect[4 + corner * 2 + 1];
        blit.dstOffsets[corner].z = corner;
    }
    // inside both images, as glBlitFramebuffer clips: a part of one rectangle that is outside its image takes the
    // matching part of the other with it, so the copy keeps its scale (clamping each alone stretched a 640-wide
    // camera's copy, whose rectangles are as wide as the 800-wide one it had before a mode change, #4719)
    if (!ClipBlit(blit.srcOffsets[0].x, blit.srcOffsets[1].x, blit.dstOffsets[0].x, blit.dstOffsets[1].x,
                  (int32_t)back->width, (int32_t)texture->image.width) ||
        !ClipBlit(blit.srcOffsets[0].y, blit.srcOffsets[1].y, blit.dstOffsets[0].y, blit.dstOffsets[1].y,
                  (int32_t)back->height, (int32_t)texture->image.height))
        return;
    vk::EndRendering();
    VkImageLayout layout = texture->image.layout;
    if (layout != VK_IMAGE_LAYOUT_GENERAL)
        vk::Transition(texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // the back buffer's drawing before the copy reads it; a target texture's draws and samples before it's written
    vk::Barrier(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    texture->image.recorded = vkFrameSerial;
    vkCmdBlitImage(vk::Cmd(), back->image, VK_IMAGE_LAYOUT_GENERAL, texture->image.image, texture->image.layout, 1,
                   &blit, VK_FILTER_NEAREST);
    // the copy before the texture is sampled (or drawn to, a target's) and the back buffer drawn to again
    vk::Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
}

void RQ_Command_rqTargetViewport(char *&qData)
{
    int x = RQ_PopFromQueue<int>(qData);
    int y = RQ_PopFromQueue<int>(qData);
    unsigned int width = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int height = RQ_PopFromQueue<unsigned int>(qData);
    vk::SetViewport(x, y, width, height);
}

void RQ_Command_rqTargetScissor(char *&qData)
{
    int x = RQ_PopFromQueue<int>(qData);
    int y = RQ_PopFromQueue<int>(qData);
    unsigned int width = RQ_PopFromQueue<unsigned int>(qData);
    unsigned int height = RQ_PopFromQueue<unsigned int>(qData);
    // RQES2Texture.cpp's: an empty rectangle turns the scissor test off; y counts from the top, GL's from the bottom
    if (x + y + width + height == 0)
        vk::SetScissor(false, 0, 0, 0, 0);
    else
    {
        int targetHeight = vk::currentTarget ? (int)vk::currentTarget->GetHeight() : (int)OS_ScreenGetHeight();
        vk::SetScissor(true, x, targetHeight - (int)(y + height), width, height);
    }
}

// glClear's: inside the scissor when it's on, depth only while it's written (glDepthMask), stencil while its write
// mask has bits
void RQ_Command_rqTargetClear(char *&qData)
{
    unsigned int flags = RQ_PopFromQueue<unsigned int>(qData);
    const RQVector *clearColor = RQ_GetFromQueue<RQVector>(qData);
    float clearDepth = RQ_PopFromQueue<float>(qData);
    int stencil = RQ_PopFromQueue<int>(qData);
    VKImage *depth = vk::TargetDepth(vk::currentTarget);
    VkClearAttachment attachments[2];
    uint32_t count = 0;
    if (flags & CC_Color)
    {
        VkClearAttachment color = {};
        color.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        color.colorAttachment = 0;
        memcpy(color.clearValue.color.float32, clearColor->arr, sizeof(float) * 4);
        attachments[count++] = color;
    }
    VkImageAspectFlags depthAspects = 0;
    if (depth && (flags & CC_Depth) && vk::DepthWriteEnabled())
        depthAspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (depth && (flags & CC_Stencil) && vk::StencilWriteMask())
        depthAspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (depthAspects)
    {
        VkClearAttachment depthStencil = {};
        depthStencil.aspectMask = depthAspects;
        depthStencil.clearValue.depthStencil.depth = clearDepth;
        depthStencil.clearValue.depthStencil.stencil = stencil;
        attachments[count++] = depthStencil;
    }
    if (!count)
        return;
    unsigned width, height;
    vk::TargetSize(vk::currentTarget, width, height);
    int x0 = 0, y0 = 0, x1 = width, y1 = height;
    int sx, sy, sw, sh;
    if (vk::ClearRect(sx, sy, sw, sh))
    {
        x0 = RQMax(sx, 0);
        y0 = RQMax(sy, 0);
        x1 = RQMin(sx + sw, (int)width);
        y1 = RQMin(sy + sh, (int)height);
        if (x1 <= x0 || y1 <= y0)
            return;
    }
#if defined(__ANDROID__)
    // Only a complete target clear may replace its attachment load operation.
    // Existing in-pass clears and scissored clears retain their original behavior.
    if (x0 == 0 && y0 == 0 && x1 == (int)width && y1 == (int)height &&
        vk::TryBeginRenderingWithClear(attachments, count))
        return;
#endif
    VkClearRect rect = {{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
    vk::BeginRendering();
    vkCmdClearAttachments(vk::Cmd(), count, attachments, 1, &rect);
}
