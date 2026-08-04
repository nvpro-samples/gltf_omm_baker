/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

// Fallback bake backend built on meshoptimizer's experimental opacity
// micromap generator (meshopt_opacityMap{Measure,Rasterize,EntrySize,Compact}).
//
// Known approximations versus the OMM SDK backend:
// - the rasterizer thresholds at a fixed 0.5 alpha cutoff; other cutoffs are
//   handled by monotonically remapping the alpha plane so the effective cutoff
//   lands at 0.5 (exact at texel centers, approximate under bilinear filtering)
// - texture addressing is always WRAP; CLAMP/MIRROR samplers are approximated
// - BLEND mode uses the same 4-state classification as MASK around the cutoff

#include "baker_backend.hpp"

#include "alpha_image.hpp"
#include "gltf_scene.hpp"

#include <cmath>
#include <map>

#include <meshoptimizer.h>
#include <nvutils/logger.hpp>

namespace gltfomm {

class FallbackBackend : public IBakerBackend
{
public:
  const char* name() const override { return "fallback"; }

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

    const uint32_t width  = entry->image.width;
    const uint32_t height = entry->image.height;

    if(width >= 16384 || height >= 16384)
    {
      LOGE("fallback: image %zu too large (%ux%u, meshopt limit is 16k)\n", scene.imageIndex(job.image), width, height);
      imageCache.release(job.image);
      return false;
    }

    if(job.wrapS != 10497 /*GL_REPEAT*/)
    {
      LOGW("fallback: sampler wrap mode %d approximated as REPEAT (image %zu)\n", job.wrapS, scene.imageIndex(job.image));
    }

    // remap alpha so the job's cutoff lands at the rasterizer's fixed 0.5
    const uint8_t*       alphaData = entry->image.alpha.data();
    std::vector<uint8_t> remapped;
    if(fabsf(job.alphaCutoff - 0.5f) > 1e-3f)
    {
      const float cutoff = job.alphaCutoff;
      uint8_t     lut[256];
      for(int i = 0; i < 256; i++)
      {
        const float a      = float(i) / 255.0f;
        const float mapped = a <= cutoff ? (a / cutoff) * 0.5f : 0.5f + ((a - cutoff) / (1.0f - cutoff)) * 0.5f;
        lut[i]             = uint8_t(std::min(mapped * 255.0f + 0.5f, 255.0f));
      }
      remapped.resize(entry->image.alpha.size());
      for(size_t i = 0; i < remapped.size(); i++)
      {
        remapped[i] = lut[entry->image.alpha[i]];
      }
      alphaData = remapped.data();
    }

    std::vector<float>    uvs;
    std::vector<uint32_t> indices;
    if(!loadJobGeometry(scene, job, uvs, indices))
    {
      imageCache.release(job.image);
      return false;
    }

    const int states = int(job.format);  // 2 or 4

    // 1) per-triangle subdivision levels + UV-identical triangle dedup
    std::vector<uint8_t>  levels(job.triangleCount);
    std::vector<uint32_t> sources(job.triangleCount);
    out.indices.resize(job.triangleCount);

    size_t ommCount = meshopt_opacityMapMeasure(levels.data(), sources.data(), out.indices.data(), indices.data(),
                                                indices.size(), uvs.data(), uvs.size() / 2, 2 * sizeof(float), width,
                                                height, int(config.maxSubdivLevel), config.subdivScale);

    // 2) rasterize each unique entry
    std::vector<uint32_t> offsets(ommCount);
    size_t                dataSize = 0;
    for(size_t i = 0; i < ommCount; i++)
    {
      offsets[i] = uint32_t(dataSize);
      dataSize += meshopt_opacityMapEntrySize(levels[i], states);
    }

    std::vector<uint8_t> data(dataSize);
    for(size_t i = 0; i < ommCount; i++)
    {
      const uint32_t tri = sources[i];
      const float*   uv0 = &uvs[indices[tri * 3 + 0] * 2];
      const float*   uv1 = &uvs[indices[tri * 3 + 1] * 2];
      const float*   uv2 = &uvs[indices[tri * 3 + 2] * 2];

      meshopt_opacityMapRasterize(data.data() + offsets[i], levels[i], states, uv0, uv1, uv2, alphaData, 1, width, width, height);
    }

    // 3) merge identical entries, emit special indices for uniform ones
    size_t compactCount = meshopt_opacityMapCompact(data.data(), data.size(), levels.data(), offsets.data(), ommCount,
                                                    out.indices.data(), job.triangleCount, states);

    // 4) build extension-facing outputs
    const uint16_t format = uint16_t(job.format == 2 ? 1 : 2);  // extension: 1 = 2-state, 2 = 4-state

    if(compactCount)
    {
      const size_t trimmedSize = offsets[compactCount - 1] + meshopt_opacityMapEntrySize(levels[compactCount - 1], states);
      data.resize(trimmedSize);
      out.arrayData = std::move(data);
    }

    out.triangles.resize(compactCount);
    std::map<uint16_t, uint32_t> histogram;  // level -> count (format is uniform per job)
    for(size_t i = 0; i < compactCount; i++)
    {
      out.triangles[i] = {offsets[i], uint16_t(levels[i]), format};
      histogram[levels[i]]++;
    }

    out.usage.reserve(histogram.size());
    for(auto [level, count] : histogram)
    {
      out.usage.push_back({count, level, format});
    }

    out.success = true;
    imageCache.release(job.image);
    return true;
  }
};

std::unique_ptr<IBakerBackend> createFallbackBackend()
{
  return std::make_unique<FallbackBackend>();
}

}  // namespace gltfomm
