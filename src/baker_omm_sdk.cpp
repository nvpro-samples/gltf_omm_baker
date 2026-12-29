/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

// Bake backend built on the NVIDIA Opacity Micro-Map SDK CPU baker.
// Only compiled when USE_OMM_SDK is enabled.

#include "baker_backend.hpp"

#include "alpha_image.hpp"
#include "gltf_scene.hpp"

#include <cassert>
#include <cstring>

#include <omm.h>

#include <nvutils/logger.hpp>

namespace gltfomm {

void printOmmSdkVersion()
{
  const ommLibraryDesc desc = ommGetLibraryDesc();
  LOGI("OMM SDK version: %u.%u.%u\n", desc.versionMajor, desc.versionMinor, desc.versionBuild);
}

static void ommMessage(ommMessageSeverity severity, const char* message, void* /*userArg*/)
{
  switch(severity)
  {
    case ommMessageSeverity_Error:
    case ommMessageSeverity_Fatal:
      LOGE("omm: %s\n", message);
      break;
    case ommMessageSeverity_PerfWarning:
      LOGW("omm: %s\n", message);
      break;
    default:
      LOGI("omm: %s\n", message);
      break;
  }
}

static ommTextureAddressMode addressModeFromGL(int glWrap)
{
  switch(glWrap)
  {
    case 33071:  // GL_CLAMP_TO_EDGE
      return ommTextureAddressMode_Clamp;
    case 33648:  // GL_MIRRORED_REPEAT
      return ommTextureAddressMode_Mirror;
    case 10497:  // GL_REPEAT
    default:
      return ommTextureAddressMode_Wrap;
  }
}

class OmmSdkBackend : public IBakerBackend
{
public:
  OmmSdkBackend()
  {
    ommBakerCreationDesc desc             = {};
    desc.type                             = ommBakerType_CPU;
    desc.messageInterface.messageCallback = ommMessage;

    if(ommCreateBaker(&desc, &m_baker) != ommResult_SUCCESS)
    {
      LOGE("ommCreateBaker failed\n");
      m_baker = 0;
    }
  }

  ~OmmSdkBackend() override
  {
    if(m_baker)
    {
      ommDestroyBaker(m_baker);
    }
  }

  bool valid() const { return m_baker != 0; }

  const char* name() const override { return "omm"; }

  bool bake(const GltfScene& scene, const BakeJob& job, AlphaImageCache& imageCache, const BakeConfig& config, BakeResult& out) override
  {
    AlphaImageCache::Entry* entry = imageCache.acquire(job.image);
    if(!entry)
    {
      imageCache.release(job.image);
      return false;
    }

    if(entry->image.constantOpaque)
    {
      out.constantOpaque = true;
      out.success        = true;
      imageCache.release(job.image);
      return true;
    }

    // lazily create the SDK texture object shared by all jobs of this image
    ommCpuTexture texture = getOrCreateTexture(entry);
    if(!texture)
    {
      imageCache.release(job.image);
      return false;
    }

    std::vector<float>    uvs;
    std::vector<uint32_t> indices;
    if(!loadJobGeometry(scene, job, uvs, indices))
    {
      imageCache.release(job.image);
      return false;
    }

    ommCpuBakeInputDesc input = ommCpuBakeInputDescDefault();

    input.bakeFlags                         = ommCpuBakeFlags_Force32BitIndices;
    input.texture                           = texture;
    input.runtimeSamplerDesc.addressingMode = addressModeFromGL(job.wrapS);
    input.runtimeSamplerDesc.filter = job.filterNearest ? ommTextureFilterMode_Nearest : ommTextureFilterMode_Linear;
    input.runtimeSamplerDesc.borderAlpha = 0.0f;
    input.alphaMode               = job.alphaMode == cgltf_alpha_mode_blend ? ommAlphaMode_Blend : ommAlphaMode_Test;
    input.texCoordFormat          = ommTexCoordFormat_UV32_FLOAT;
    input.texCoords               = uvs.data();
    input.texCoordStrideInBytes   = 2 * sizeof(float);
    input.indexFormat             = ommIndexFormat_UINT_32;
    input.indexBuffer             = indices.data();
    input.indexCount              = uint32_t(indices.size());
    input.alphaCutoff             = job.alphaCutoff;
    input.format                  = job.format == 2 ? ommFormat_OC1_2_State : ommFormat_OC1_4_State;
    input.unknownStatePromotion   = config.unknownStatePromotion == "opaque" ? ommUnknownStatePromotion_ForceOpaque :
                                    config.unknownStatePromotion == "transparent" ? ommUnknownStatePromotion_ForceTransparent :
                                                                                    ommUnknownStatePromotion_Nearest;
    input.maxSubdivisionLevel     = uint8_t(config.maxSubdivLevel);
    input.dynamicSubdivisionScale = config.subdivScale;

    ommCpuBakeResult bakeResult = 0;
    ommResult        result     = ommCpuBake(m_baker, &input, &bakeResult);
    if(result != ommResult_SUCCESS)
    {
      LOGE("ommCpuBake failed (%d) for image %zu (%u triangles)\n", int(result), scene.imageIndex(job.image), job.triangleCount);
      imageCache.release(job.image);
      return false;
    }

    const ommCpuBakeResultDesc* desc = nullptr;
    if(ommCpuGetBakeResultDesc(bakeResult, &desc) != ommResult_SUCCESS || !desc)
    {
      LOGE("ommCpuGetBakeResultDesc failed\n");
      ommCpuDestroyBakeResult(bakeResult);
      imageCache.release(job.image);
      return false;
    }

    // copy out — layouts verified identical by static_asserts below
    out.arrayData.assign((const uint8_t*)desc->arrayData, (const uint8_t*)desc->arrayData + desc->arrayDataSize);

    out.triangles.resize(desc->descArrayCount);
    memcpy(out.triangles.data(), desc->descArray, desc->descArrayCount * sizeof(MicromapTriangle));

    out.usage.resize(desc->descArrayHistogramCount);
    memcpy(out.usage.data(), desc->descArrayHistogram, desc->descArrayHistogramCount * sizeof(UsageEntry));

    // result indexBuffer holds ONE omm index per geometry triangle
    assert(desc->indexFormat == ommIndexFormat_UINT_32);
    assert(desc->indexCount == job.triangleCount);
    out.indices.resize(desc->indexCount);
    memcpy(out.indices.data(), desc->indexBuffer, out.indices.size() * sizeof(int32_t));

    out.success = true;

    ommCpuDestroyBakeResult(bakeResult);
    imageCache.release(job.image);
    return true;
  }

private:
  ommCpuTexture getOrCreateTexture(AlphaImageCache::Entry* entry)
  {
    std::lock_guard lock(entry->mutex);

    if(entry->backendData)
    {
      return (ommCpuTexture)(uintptr_t)entry->backendData.get();
    }

    ommCpuTextureMipDesc mip = ommCpuTextureMipDescDefault();
    mip.width                = entry->image.width;
    mip.height               = entry->image.height;
    mip.rowPitch             = entry->image.width;
    mip.textureData          = entry->image.alpha.data();

    ommCpuTextureDesc desc = ommCpuTextureDescDefault();
    desc.format            = ommCpuTextureFormat_UNORM8;
    desc.mips              = &mip;
    desc.mipCount          = 1;
    // alphaCutoff stays unset (-1) so one texture serves jobs with different cutoffs

    ommCpuTexture texture = 0;
    if(ommCpuCreateTexture(m_baker, &desc, &texture) != ommResult_SUCCESS)
    {
      LOGE("ommCpuCreateTexture failed (%ux%u)\n", entry->image.width, entry->image.height);
      return 0;
    }

    // stored as shared_ptr<void> whose deleter destroys the SDK object
    ommBaker baker     = m_baker;
    entry->backendData = std::shared_ptr<void>((void*)(uintptr_t)texture, [baker](void* tex) {
      if(tex)
      {
        ommCpuDestroyTexture(baker, (ommCpuTexture)(uintptr_t)tex);
      }
    });

    return texture;
  }

  ommBaker m_baker = 0;
};

static_assert(sizeof(MicromapTriangle) == sizeof(ommCpuOpacityMicromapDesc));
static_assert(offsetof(MicromapTriangle, dataOffset) == offsetof(ommCpuOpacityMicromapDesc, offset));
static_assert(offsetof(MicromapTriangle, subdivisionLevel) == offsetof(ommCpuOpacityMicromapDesc, subdivisionLevel));
static_assert(offsetof(MicromapTriangle, format) == offsetof(ommCpuOpacityMicromapDesc, format));
static_assert(sizeof(UsageEntry) == sizeof(ommCpuOpacityMicromapUsageCount));

std::unique_ptr<IBakerBackend> createOmmSdkBackend()
{
  auto backend = std::make_unique<OmmSdkBackend>();
  return backend->valid() ? std::move(backend) : nullptr;
}

}  // namespace gltfomm
