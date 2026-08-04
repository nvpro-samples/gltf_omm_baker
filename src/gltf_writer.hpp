/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// nvpro_core2's `nlohmann_json` target exposes third_party/tinygltf on the include path
#include <json.hpp>

namespace gltfomm {

// Lossless glTF output: loads the ORIGINAL document text (JSON, or the JSON
// chunk of a GLB) into nlohmann::ordered_json and only appends/patches the
// objects related to EXT_mesh_opacity_micromap. Everything else — including
// extensions unknown to this tool — is passed through untouched.
//
// This intentionally avoids cgltf_write, which regenerates the whole document
// and drops extensions it does not know.
class GltfWriter
{
public:
  using json = nlohmann::ordered_json;

  // loads the original document; glb extracts the JSON chunk and keeps the
  // BIN chunk (and any other chunks) for pass-through
  bool load(const std::filesystem::path& path);

  // document access for patching
  json&       document() { return m_document; }
  const json& document() const { return m_document; }

  // current array sizes, used to compute JSON indices for appended objects
  size_t bufferCount() const { return arraySize("buffers"); }
  size_t bufferViewCount() const { return arraySize("bufferViews"); }
  size_t accessorCount() const { return arraySize("accessors"); }

  // ---- patch helpers (pure appends) ----

  // adds name to extensionsUsed if not present
  void addExtensionUsed(const std::string& name);

  // appends and returns the new object's index
  size_t appendBuffer(const std::string& uri, size_t byteLength);
  size_t appendBufferView(size_t buffer, size_t byteOffset, size_t byteLength, size_t byteStride = 0);
  size_t appendAccessor(size_t bufferView, size_t byteOffset, int componentType, const std::string& type, size_t count);

  // sets root extensions.<name> = value
  void setRootExtension(const std::string& name, json value);

  // sets meshes[meshIndex].primitives[primIndex].extensions.<name> = value
  bool setPrimitiveExtension(size_t meshIndex, size_t primIndex, const std::string& name, json value);

  // writes .gltf (JSON) or .glb (patched JSON chunk + original other chunks),
  // decided by the output extension
  bool save(const std::filesystem::path& path) const;

private:
  size_t arraySize(const char* name) const
  {
    auto it = m_document.find(name);
    return it != m_document.end() && it->is_array() ? it->size() : 0;
  }

  struct GlbChunk
  {
    uint32_t             type = 0;
    std::vector<uint8_t> data;
  };

  json m_document;
  bool m_isGlb        = false;
  bool m_prettyOutput = false;  // matches input style for .gltf output

  // glb pass-through chunks after the JSON chunk (BIN etc.)
  uint32_t              m_glbVersion = 2;
  std::vector<GlbChunk> m_glbChunks;
};

}  // namespace gltfomm
