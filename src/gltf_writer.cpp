/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gltf_writer.hpp"

#include <cstring>
#include <fstream>

#include <nvutils/file_operations.hpp>
#include <nvutils/logger.hpp>

namespace gltfomm {

static constexpr uint32_t GLB_MAGIC      = 0x46546C67;  // "glTF"
static constexpr uint32_t GLB_CHUNK_JSON = 0x4E4F534A;  // "JSON"
static constexpr uint32_t GLB_CHUNK_BIN  = 0x004E4942;  // "BIN\0"

bool GltfWriter::load(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary);
  if(!file)
  {
    LOGE("GltfWriter: cannot open %s\n", nvutils::utf8FromPath(path).c_str());
    return false;
  }

  std::vector<uint8_t> content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

  std::string_view jsonText;

  m_isGlb = content.size() >= 12 && memcmp(content.data(), &GLB_MAGIC, 4) == 0;
  if(m_isGlb)
  {
    memcpy(&m_glbVersion, content.data() + 4, 4);

    uint32_t totalLength = 0;
    memcpy(&totalLength, content.data() + 8, 4);
    totalLength = std::min(totalLength, uint32_t(content.size()));

    // iterate chunks: first must be JSON, the rest are passed through verbatim
    size_t offset    = 12;
    bool   foundJson = false;
    while(offset + 8 <= totalLength)
    {
      uint32_t chunkLength = 0;
      uint32_t chunkType   = 0;
      memcpy(&chunkLength, content.data() + offset, 4);
      memcpy(&chunkType, content.data() + offset + 4, 4);
      offset += 8;

      if(offset + chunkLength > totalLength)
      {
        LOGE("GltfWriter: corrupt glb chunk at offset %zu\n", offset - 8);
        return false;
      }

      if(chunkType == GLB_CHUNK_JSON && !foundJson)
      {
        jsonText  = std::string_view((const char*)content.data() + offset, chunkLength);
        foundJson = true;
      }
      else
      {
        GlbChunk chunk;
        chunk.type = chunkType;
        chunk.data.assign(content.begin() + offset, content.begin() + offset + chunkLength);
        m_glbChunks.push_back(std::move(chunk));
      }

      offset += chunkLength;
    }

    if(!foundJson)
    {
      LOGE("GltfWriter: glb has no JSON chunk\n");
      return false;
    }
  }
  else
  {
    jsonText = std::string_view((const char*)content.data(), content.size());
  }

  // preserve the input's formatting style for .gltf output
  m_prettyOutput = jsonText.substr(0, 256).find('\n') != std::string_view::npos;

  m_document = json::parse(jsonText, nullptr, false);
  if(m_document.is_discarded())
  {
    LOGE("GltfWriter: JSON parse error in %s\n", nvutils::utf8FromPath(path).c_str());
    return false;
  }

  return true;
}

void GltfWriter::addExtensionUsed(const std::string& name)
{
  json& used = m_document["extensionsUsed"];
  if(!used.is_array())
    used = json::array();
  for(const auto& entry : used)
  {
    if(entry == name)
      return;
  }
  used.push_back(name);
}

size_t GltfWriter::appendBuffer(const std::string& uri, size_t byteLength)
{
  json& buffers = m_document["buffers"];
  if(!buffers.is_array())
    buffers = json::array();
  buffers.push_back({{"uri", uri}, {"byteLength", byteLength}});
  return buffers.size() - 1;
}

size_t GltfWriter::appendBufferView(size_t buffer, size_t byteOffset, size_t byteLength, size_t byteStride)
{
  json& views = m_document["bufferViews"];
  if(!views.is_array())
    views = json::array();
  json view = {{"buffer", buffer}, {"byteOffset", byteOffset}, {"byteLength", byteLength}};
  if(byteStride)
    view["byteStride"] = byteStride;
  views.push_back(std::move(view));
  return views.size() - 1;
}

size_t GltfWriter::appendAccessor(size_t bufferView, size_t byteOffset, int componentType, const std::string& type, size_t count)
{
  json& accessors = m_document["accessors"];
  if(!accessors.is_array())
    accessors = json::array();
  json accessor = {{"bufferView", bufferView}, {"componentType", componentType}, {"type", type}, {"count", count}};
  if(byteOffset)
    accessor["byteOffset"] = byteOffset;
  accessors.push_back(std::move(accessor));
  return accessors.size() - 1;
}

void GltfWriter::setRootExtension(const std::string& name, json value)
{
  m_document["extensions"][name] = std::move(value);
}

bool GltfWriter::setPrimitiveExtension(size_t meshIndex, size_t primIndex, const std::string& name, json value)
{
  auto meshes = m_document.find("meshes");
  if(meshes == m_document.end() || !meshes->is_array() || meshIndex >= meshes->size())
    return false;

  json& mesh  = (*meshes)[meshIndex];
  auto  prims = mesh.find("primitives");
  if(prims == mesh.end() || !prims->is_array() || primIndex >= prims->size())
    return false;

  (*prims)[primIndex]["extensions"][name] = std::move(value);
  return true;
}

bool GltfWriter::save(const std::filesystem::path& path) const
{
  const bool outputGlb = nvutils::utf8FromPath(path.extension()) == ".glb";

  std::ofstream file(path, std::ios::binary);
  if(!file)
  {
    LOGE("GltfWriter: cannot write %s\n", nvutils::utf8FromPath(path).c_str());
    return false;
  }

  if(outputGlb)
  {
    if(!m_isGlb)
    {
      // .gltf -> .glb conversion would require inlining buffer uris; out of scope
      LOGE("GltfWriter: writing .glb from a .gltf input is not supported\n");
      return false;
    }

    std::string jsonText = m_document.dump();
    // JSON chunk must be 4-byte aligned, padded with spaces
    while(jsonText.size() % 4)
      jsonText.push_back(' ');

    size_t totalLength = 12 + 8 + jsonText.size();
    for(const GlbChunk& chunk : m_glbChunks)
    {
      totalLength += 8 + ((chunk.data.size() + 3) & ~size_t(3));
    }

    if(totalLength > 0xFFFFFFFFull)
    {
      LOGE("GltfWriter: glb output exceeds 4GB\n");
      return false;
    }

    auto writeU32 = [&](uint32_t value) { file.write((const char*)&value, 4); };

    writeU32(GLB_MAGIC);
    writeU32(m_glbVersion);
    writeU32(uint32_t(totalLength));

    writeU32(uint32_t(jsonText.size()));
    writeU32(GLB_CHUNK_JSON);
    file.write(jsonText.data(), std::streamsize(jsonText.size()));

    for(const GlbChunk& chunk : m_glbChunks)
    {
      const size_t paddedSize = (chunk.data.size() + 3) & ~size_t(3);
      writeU32(uint32_t(paddedSize));
      writeU32(chunk.type);
      file.write((const char*)chunk.data.data(), std::streamsize(chunk.data.size()));
      for(size_t i = chunk.data.size(); i < paddedSize; i++)
        file.put(0);
    }
  }
  else
  {
    if(m_isGlb)
    {
      LOGE("GltfWriter: writing .gltf from a .glb input is not supported\n");
      return false;
    }

    const std::string jsonText = m_prettyOutput ? m_document.dump(2) : m_document.dump();
    file.write(jsonText.data(), std::streamsize(jsonText.size()));
  }

  return file.good();
}

}  // namespace gltfomm
