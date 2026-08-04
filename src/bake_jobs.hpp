/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <vector>

#include <cgltf/cgltf.h>

#include "config.hpp"

namespace gltfomm {

class GltfScene;
class AlphaImageCache;

// One unique bake: all primitives that are identical by content (same decoded
// UVs + indices, same alpha-relevant texture and bake parameters) share one
// job and thus one glTF micromap object.
struct BakeJob
{
  struct PrimRef
  {
    size_t meshIndex;
    size_t primIndex;
  };
  std::vector<PrimRef> primitives;

  const cgltf_accessor* uvAccessor    = nullptr;
  const cgltf_accessor* indexAccessor = nullptr;  // null = non-indexed
  const cgltf_image*    image         = nullptr;
  uint32_t              triangleCount = 0;

  // sampler state (GL enums, cgltf defaults when no sampler)
  int  wrapS         = 10497;  // REPEAT
  int  wrapT         = 10497;
  bool filterNearest = false;

  cgltf_alpha_mode alphaMode   = cgltf_alpha_mode_opaque;
  float            alphaCutoff = 0.5f;  // effective (baseColorFactor.a folded in)
  uint32_t         format      = 4;     // 2-state or 4-state

  bool                    hasTransform = false;
  cgltf_texture_transform transform    = {};

  uint64_t contentHash = 0;
};

struct JobCollectionStats
{
  uint32_t primitivesTotal      = 0;
  uint32_t primitivesBaked      = 0;
  uint32_t skippedAlphaMode     = 0;  // OPAQUE or mode disabled via CLI
  uint32_t skippedNonTriangles  = 0;
  uint32_t skippedNoTexture     = 0;  // no baseColor texture / constant alpha
  uint32_t skippedTransparent   = 0;  // baseColorFactor.a == 0
  uint32_t skippedHasExtension  = 0;  // already has micromap (no --force)
  uint32_t skippedNoUvs         = 0;
  uint32_t skippedUnsupported   = 0;  // draco etc.
  uint32_t dedupedPrimitives    = 0;  // primitives that joined an existing job
};

struct BakeJobList
{
  std::vector<BakeJob> jobs;
  JobCollectionStats   stats;
};

// scans all primitives, applies the MASK/BLEND filters from the config,
// hashes decoded content for cross-mesh dedup and registers the per-image
// job counts with the cache
bool collectBakeJobs(const GltfScene& scene, const BakeConfig& config, AlphaImageCache& imageCache, BakeJobList& out);

// decodes the job's UVs (KHR_texture_transform applied) and indices
// (identity indices generated for non-indexed primitives)
bool loadJobGeometry(const GltfScene& scene, const BakeJob& job, std::vector<float>& uvs, std::vector<uint32_t>& indices);

}  // namespace gltfomm
