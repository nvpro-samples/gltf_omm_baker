/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#define _CRT_SECURE_NO_WARNINGS

#include "gltf_scene.hpp"

#include <cassert>
#include <cstring>

#include <meshoptimizer.h>
#include <nvutils/file_mapping.hpp>
#include <nvutils/file_operations.hpp>
#include <nvutils/logger.hpp>

#define CGLTF_IMPLEMENTATION
#if !defined(NDEBUG)
#define CGLTF_VALIDATE_ENABLE_ASSERTS 1
#endif
#include <cgltf/cgltf.h>

namespace gltfomm {

//////////////////////////////////////////////////////////////////////////
// memory-mapped file provider for cgltf
// (pattern from nvpro-samples vk_lod_clusters scene_gltf.cpp)

struct GltfScene::FileMappingList
{
  struct Entry
  {
    nvutils::FileReadMapping mapping;
    int64_t                  refCount = 1;
  };

  std::unordered_map<std::string, Entry>       m_nameToMapping;
  std::unordered_map<const void*, std::string> m_dataToName;

  bool open(const char* path, size_t* size, void** data)
  {
    std::string pathStr(path);

    auto it = m_nameToMapping.find(pathStr);
    if(it != m_nameToMapping.end())
    {
      *data = const_cast<void*>(it->second.mapping.data());
      *size = it->second.mapping.size();
      it->second.refCount++;
      return true;
    }

    Entry entry;
    if(entry.mapping.open(std::filesystem::path(std::string_view(path))))
    {
      const void* mappingData = entry.mapping.data();
      *data                   = const_cast<void*>(mappingData);
      *size                   = entry.mapping.size();
      m_dataToName.insert({mappingData, pathStr});
      m_nameToMapping.insert({pathStr, std::move(entry)});
      return true;
    }

    return false;
  }

  void close(void* data)
  {
    auto itName = m_dataToName.find(data);
    if(itName != m_dataToName.end())
    {
      auto itMapping = m_nameToMapping.find(itName->second);
      if(itMapping != m_nameToMapping.end())
      {
        itMapping->second.refCount--;
        if(!itMapping->second.refCount)
        {
          m_nameToMapping.erase(itMapping);
          m_dataToName.erase(itName);
        }
      }
    }
  }
};

static cgltf_result cgltfRead(const struct cgltf_memory_options* memory_options,
                              const struct cgltf_file_options*   file_options,
                              const char*                        path,
                              cgltf_size*                        size,
                              void**                             data)
{
  (void)memory_options;
  GltfScene::FileMappingList* mappings = (GltfScene::FileMappingList*)file_options->user_data;
  return mappings->open(path, size, data) ? cgltf_result_success : cgltf_result_io_error;
}

static void cgltfRelease(const struct cgltf_memory_options* memory_options, const struct cgltf_file_options* file_options, void* data)
{
  (void)memory_options;
  GltfScene::FileMappingList* mappings = (GltfScene::FileMappingList*)file_options->user_data;
  mappings->close(data);
}

//////////////////////////////////////////////////////////////////////////

GltfScene::GltfScene() = default;

GltfScene::~GltfScene()
{
  if(m_data)
  {
    cgltf_free(m_data);
    m_data = nullptr;
  }
  // mappings must outlive cgltf_free, which releases the mapped files
  m_mappings.reset();
}

bool GltfScene::load(const std::filesystem::path& path)
{
  assert(!m_data && "load() must only be called once");

  m_path     = path;
  m_mappings = std::make_unique<FileMappingList>();

  cgltf_options options   = {};
  options.file.read       = cgltfRead;
  options.file.release    = cgltfRelease;
  options.file.user_data  = m_mappings.get();

  std::string pathUtf8 = nvutils::utf8FromPath(path);

  cgltf_result result = cgltf_parse_file(&options, pathUtf8.c_str(), &m_data);
  if(result != cgltf_result_success)
  {
    LOGE("cgltf_parse_file failed (%d): %s\n", int(result), pathUtf8.c_str());
    return false;
  }

  m_isGlb = m_data->file_type == cgltf_file_type_glb;

  result = cgltf_load_buffers(&options, m_data, pathUtf8.c_str());
  if(result != cgltf_result_success)
  {
    LOGE("cgltf_load_buffers failed (%d): %s\n", int(result), pathUtf8.c_str());
    return false;
  }

  result = cgltf_validate(m_data);
  if(result != cgltf_result_success)
  {
    LOGW("cgltf_validate reported issues (%d): %s\n", int(result), pathUtf8.c_str());
    // not fatal, cgltf is stricter than needed for our purposes
  }

  return true;
}

//////////////////////////////////////////////////////////////////////////
// accessor reading with on-demand EXT_meshopt_compression decode

const uint8_t* GltfScene::readBufferView(const cgltf_buffer_view* view, std::vector<uint8_t>& scratch) const
{
  if(!view)
    return nullptr;

  if(view->has_meshopt_compression)
  {
    // decoding logic derived from `decompressMeshopt` in
    // https://github.com/zeux/meshoptimizer/blob/master/gltf/parsegltf.cpp
    const cgltf_meshopt_compression* mc = &view->meshopt_compression;

    const unsigned char* source = (const unsigned char*)mc->buffer->data;
    if(!source)
      return nullptr;
    source += mc->offset;

    scratch.resize(mc->count * mc->stride);
    void* result = scratch.data();

    int rc = -1;
    switch(mc->mode)
    {
      case cgltf_meshopt_compression_mode_attributes:
        rc = meshopt_decodeVertexBuffer(result, mc->count, mc->stride, source, mc->size);
        break;
      case cgltf_meshopt_compression_mode_triangles:
        rc = meshopt_decodeIndexBuffer(result, mc->count, mc->stride, source, mc->size);
        break;
      case cgltf_meshopt_compression_mode_indices:
        rc = meshopt_decodeIndexSequence(result, mc->count, mc->stride, source, mc->size);
        break;
      default:
        break;
    }

    if(rc != 0)
    {
      LOGE("meshopt decode of buffer view %zu failed\n", size_t(view - m_data->buffer_views));
      return nullptr;
    }

    switch(mc->filter)
    {
      case cgltf_meshopt_compression_filter_octahedral:
        meshopt_decodeFilterOct(result, mc->count, mc->stride);
        break;
      case cgltf_meshopt_compression_filter_quaternion:
        meshopt_decodeFilterQuat(result, mc->count, mc->stride);
        break;
      case cgltf_meshopt_compression_filter_exponential:
        meshopt_decodeFilterExp(result, mc->count, mc->stride);
        break;
      default:
        break;
    }

    return scratch.data();
  }

  if(!view->buffer || !view->buffer->data)
    return nullptr;

  return (const uint8_t*)view->buffer->data + view->offset;
}

// converts a single component to float honoring normalization
static float componentToFloat(const uint8_t* src, cgltf_component_type type, bool normalized)
{
  switch(type)
  {
    case cgltf_component_type_r_32f:
      return *(const float*)src;
    case cgltf_component_type_r_8: {
      int8_t v = *(const int8_t*)src;
      return normalized ? std::max(float(v) / 127.0f, -1.0f) : float(v);
    }
    case cgltf_component_type_r_8u: {
      uint8_t v = *(const uint8_t*)src;
      return normalized ? float(v) / 255.0f : float(v);
    }
    case cgltf_component_type_r_16: {
      int16_t v = *(const int16_t*)src;
      return normalized ? std::max(float(v) / 32767.0f, -1.0f) : float(v);
    }
    case cgltf_component_type_r_16u: {
      uint16_t v = *(const uint16_t*)src;
      return normalized ? float(v) / 65535.0f : float(v);
    }
    case cgltf_component_type_r_32u:
      return float(*(const uint32_t*)src);
    default:
      return 0.0f;
  }
}

bool GltfScene::readAccessorFloats(const cgltf_accessor* accessor, float* dst, std::vector<uint8_t>& scratch) const
{
  if(!accessor || accessor->is_sparse)
  {
    LOGE("unsupported accessor (sparse or null)\n");
    return false;
  }

  const uint8_t* base = readBufferView(accessor->buffer_view, scratch);
  if(!base)
    return false;

  const size_t numComponents = cgltf_num_components(accessor->type);
  const size_t componentSize = cgltf_component_size(accessor->component_type);
  const size_t stride        = accessor->stride ? accessor->stride : numComponents * componentSize;

  const uint8_t* src = base + accessor->offset;

  if(accessor->component_type == cgltf_component_type_r_32f && stride == numComponents * sizeof(float))
  {
    memcpy(dst, src, accessor->count * numComponents * sizeof(float));
    return true;
  }

  for(size_t i = 0; i < accessor->count; i++)
  {
    const uint8_t* elem = src + i * stride;
    for(size_t c = 0; c < numComponents; c++)
    {
      dst[i * numComponents + c] = componentToFloat(elem + c * componentSize, accessor->component_type, accessor->normalized);
    }
  }
  return true;
}

bool GltfScene::readAccessorIndices(const cgltf_accessor* accessor, uint32_t* dst, std::vector<uint8_t>& scratch) const
{
  if(!accessor || accessor->is_sparse)
  {
    LOGE("unsupported index accessor (sparse or null)\n");
    return false;
  }

  const uint8_t* base = readBufferView(accessor->buffer_view, scratch);
  if(!base)
    return false;

  const size_t componentSize = cgltf_component_size(accessor->component_type);
  const size_t stride        = accessor->stride ? accessor->stride : componentSize;
  const uint8_t* src         = base + accessor->offset;

  switch(accessor->component_type)
  {
    case cgltf_component_type_r_8u:
      for(size_t i = 0; i < accessor->count; i++)
        dst[i] = src[i * stride];
      return true;
    case cgltf_component_type_r_16u:
      for(size_t i = 0; i < accessor->count; i++)
        dst[i] = *(const uint16_t*)(src + i * stride);
      return true;
    case cgltf_component_type_r_32u:
      if(stride == sizeof(uint32_t))
      {
        memcpy(dst, src, accessor->count * sizeof(uint32_t));
      }
      else
      {
        for(size_t i = 0; i < accessor->count; i++)
          dst[i] = *(const uint32_t*)(src + i * stride);
      }
      return true;
    default:
      LOGE("unsupported index component type %d\n", int(accessor->component_type));
      return false;
  }
}

}  // namespace gltfomm
