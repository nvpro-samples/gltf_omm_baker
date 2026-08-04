/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "bake_jobs.hpp"
#include "config.hpp"

namespace gltfomm {

class GltfScene;
class AlphaImageCache;

// special per-triangle index values (match ommSpecialIndex and the extension spec)
enum SpecialIndex : int32_t
{
  SpecialIndex_FullyTransparent        = -1,
  SpecialIndex_FullyOpaque             = -2,
  SpecialIndex_FullyUnknownTransparent = -3,
  SpecialIndex_FullyUnknownOpaque      = -4,
};

// layout-identical to the extension's 8-byte triangle record,
// VkMicromapTriangleKHR and ommCpuOpacityMicromapDesc
struct MicromapTriangle
{
  uint32_t dataOffset;
  uint16_t subdivisionLevel;
  uint16_t format;  // 1 = 2-state, 2 = 4-state
};
static_assert(sizeof(MicromapTriangle) == 8);

// layout-identical to ommCpuOpacityMicromapUsageCount
struct UsageEntry
{
  uint32_t count;
  uint16_t subdivisionLevel;
  uint16_t format;
};
static_assert(sizeof(UsageEntry) == 8);

// maps 1:1 onto one extension micromap object
struct BakeResult
{
  std::vector<uint8_t>          arrayData;  // packed opacity bits
  std::vector<MicromapTriangle> triangles;
  std::vector<UsageEntry>       usage;    // histogram over `triangles`
  std::vector<int32_t>          indices;  // per geometry triangle, or special values

  bool success = false;

  // baked against an image without alpha channel -> nothing to store
  bool constantOpaque = false;
};

class IBakerBackend
{
public:
  virtual ~IBakerBackend() = default;

  virtual const char* name() const = 0;

  // thread-safe, called concurrently from the parallel bake loop;
  // acquires/releases the job's image through the cache itself
  virtual bool bake(const GltfScene& scene, const BakeJob& job, AlphaImageCache& imageCache, const BakeConfig& config, BakeResult& out) = 0;
};

// NVIDIA OMM SDK CPU baker; returns nullptr when not compiled in (USE_OMM_SDK)
std::unique_ptr<IBakerBackend> createOmmSdkBackend();

// meshoptimizer-based fallback baker
std::unique_ptr<IBakerBackend> createFallbackBackend();

}  // namespace gltfomm
