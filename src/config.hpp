/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace gltfomm {

// All CLI-tweakable settings of the baker.
struct BakeConfig
{
  std::filesystem::path inputFile;
  std::filesystem::path outputFile;  // empty: derived as <input>_omm.<ext>

  // which material alpha modes get micromaps baked
  bool bakeMask  = true;
  bool bakeBlend = true;

  // < 0: use each material's own alphaCutoff (glTF default 0.5),
  // otherwise overrides the cutoff for all MASK materials
  float alphaCutoff = -1.0f;

  // 2 = OC1_2_State, 4 = OC1_4_State (BLEND always bakes 4-state)
  uint32_t format = 4;

  uint32_t maxSubdivLevel = 8;  // [0,12]

  // approx. size of a microtriangle in texels (adaptive subdivision)
  float subdivScale = 2.0f;

  // 0 = hardware concurrency
  uint32_t threads = 0;

  // "auto" (omm if compiled in, else fallback), "omm", "fallback"
  std::string backend = "auto";

  // OMM SDK mixed-state promotion: nearest, opaque, or transparent
  std::string unknownStatePromotion = "nearest";

  // rebake primitives that already carry EXT_mesh_opacity_micromap
  bool force = false;

  // verbose per-primitive statistics
  bool stats = false;
};

}  // namespace gltfomm
