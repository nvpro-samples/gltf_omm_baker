/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <cgltf/cgltf.h>

namespace gltfomm {

// Loads a glTF/glb document with cgltf. All buffers (and the document itself)
// are accessed through memory-mapped files, so nothing is copied to the heap
// and the OS pages data in on demand — required for large scenes.
// The cgltf data is strictly read-only; the tool never mutates it, output is
// produced by the JSON-patch writer (gltf_writer.hpp).
class GltfScene
{
public:
  GltfScene();  // defined in .cpp, FileMappingList is incomplete here
  ~GltfScene();

  GltfScene(const GltfScene&)            = delete;
  GltfScene& operator=(const GltfScene&) = delete;

  // parses the document and loads (maps) all buffers
  bool load(const std::filesystem::path& path);

  const cgltf_data* data() const { return m_data; }
  bool              isGlb() const { return m_isGlb; }

  const std::filesystem::path& path() const { return m_path; }
  std::filesystem::path        baseDir() const { return m_path.parent_path(); }

  // Reads the accessor's element data as tightly packed floats
  // (component count = cgltf_num_components(accessor->type)).
  // Handles EXT_meshopt_compression by decoding on demand into `scratch`.
  bool readAccessorFloats(const cgltf_accessor* accessor, float* dst, std::vector<uint8_t>& scratch) const;

  // Reads the accessor as uint32 indices (any supported component type).
  // Handles EXT_meshopt_compression by decoding on demand into `scratch`.
  bool readAccessorIndices(const cgltf_accessor* accessor, uint32_t* dst, std::vector<uint8_t>& scratch) const;

  // Raw bytes of a buffer view, decoding EXT_meshopt_compression into
  // `scratch` when present (returned pointer then points into scratch).
  const uint8_t* readBufferView(const cgltf_buffer_view* view, std::vector<uint8_t>& scratch) const;

  // stable indices for patch emission
  size_t meshIndex(const cgltf_mesh* mesh) const { return size_t(mesh - m_data->meshes); }
  size_t imageIndex(const cgltf_image* image) const { return size_t(image - m_data->images); }

  // public: accessed by the cgltf file callbacks
  struct FileMappingList;

private:
  std::filesystem::path            m_path;
  bool                             m_isGlb = false;
  cgltf_data*                      m_data  = nullptr;
  std::unique_ptr<FileMappingList> m_mappings;
};

}  // namespace gltfomm
