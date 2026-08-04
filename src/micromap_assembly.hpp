/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <filesystem>
#include <vector>

#include "baker_backend.hpp"

namespace gltfomm {

class GltfWriter;

struct AssemblyStats
{
  uint32_t micromaps         = 0;  // extension micromap objects written
  uint32_t patchedPrimitives = 0;
  uint32_t skippedUniform    = 0;  // jobs where every triangle had the same special state
  uint32_t skippedFailed     = 0;  // jobs whose bake failed / image had no alpha
  uint64_t dataBytes         = 0;  // packed opacity data
  uint64_t triangleBytes     = 0;  // 8-byte records
  uint64_t indexBytes        = 0;  // micromapIndices accessors
};

// Turns the bake results into EXT_mesh_opacity_micromap content:
// appends all binary data to a NEW separate buffer (written to ommBinPath,
// referenced by uri relative to the output gltf), patches the writer's JSON
// (root extension, bufferViews, accessors, per-primitive extensions).
// Existing buffers/objects of the document are never touched.
bool assembleMicromaps(const BakeJobList&           jobList,
                       const std::vector<BakeResult>& results,
                       GltfWriter&                  writer,
                       const std::filesystem::path& ommBinPath,
                       AssemblyStats&               stats);

}  // namespace gltfomm
