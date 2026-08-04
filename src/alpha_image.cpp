/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "alpha_image.hpp"
#include "gltf_scene.hpp"

#include <algorithm>
#include <cstring>

#include <nvimageformats/nv_dds.h>
#include <nvimageformats/nv_ktx.h>
#include <nvimageformats/texture_formats.h>
#include <nvutils/file_mapping.hpp>
#include <nvutils/file_operations.hpp>
#include <nvutils/logger.hpp>

#define BCDEC_IMPLEMENTATION
#include <bcdec/bcdec.h>

// STB_IMAGE_STATIC: the OMM SDK links its own stb_image with external linkage
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#include <stb_image.h>

namespace gltfomm {

//////////////////////////////////////////////////////////////////////////
// decoding

// extracts the alpha plane from BC-compressed 4x4 blocks
template <size_t BLOCK_SIZE, typename FnDecodeBlock>
static void decodeAlphaFromBCBlocks(const uint8_t* blocks, AlphaImage& out, FnDecodeBlock&& decodeBlock)
{
  const uint32_t blocksX = (out.width + 3) / 4;
  const uint32_t blocksY = (out.height + 3) / 4;

  for(uint32_t by = 0; by < blocksY; by++)
  {
    for(uint32_t bx = 0; bx < blocksX; bx++)
    {
      uint8_t rgba[4 * 4 * 4];
      decodeBlock(blocks + (by * blocksX + bx) * BLOCK_SIZE, rgba);

      const uint32_t maxY = std::min(out.height - by * 4, 4u);
      const uint32_t maxX = std::min(out.width - bx * 4, 4u);
      for(uint32_t y = 0; y < maxY; y++)
      {
        for(uint32_t x = 0; x < maxX; x++)
        {
          out.alpha[(by * 4 + y) * out.width + (bx * 4 + x)] = rgba[(y * 4 + x) * 4 + 3];
        }
      }
    }
  }
}

// extracts the alpha plane from the base mip of a VkFormat-typed image
// (shared by the KTX1/KTX2 and DDS paths); src must hold width x height texels
static bool extractAlphaFromVkFormat(VkFormat format, const uint8_t* src, const char* name, AlphaImage& out)
{
  out.alpha.resize(size_t(out.width) * out.height);

  switch(format)
  {
    // BC formats with alpha
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
      decodeAlphaFromBCBlocks<BCDEC_BC1_BLOCK_SIZE>(src, out, [](const uint8_t* block, uint8_t* rgba) {
        bcdec_bc1(block, rgba, 4 * 4);
      });
      return true;
    case VK_FORMAT_BC2_UNORM_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
      decodeAlphaFromBCBlocks<BCDEC_BC2_BLOCK_SIZE>(src, out, [](const uint8_t* block, uint8_t* rgba) {
        bcdec_bc2(block, rgba, 4 * 4);
      });
      return true;
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
      decodeAlphaFromBCBlocks<BCDEC_BC3_BLOCK_SIZE>(src, out, [](const uint8_t* block, uint8_t* rgba) {
        bcdec_bc3(block, rgba, 4 * 4);
      });
      return true;
    case VK_FORMAT_BC7_UNORM_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
      decodeAlphaFromBCBlocks<BCDEC_BC7_BLOCK_SIZE>(src, out, [](const uint8_t* block, uint8_t* rgba) {
        bcdec_bc7(block, rgba, 4 * 4);
      });
      return true;

    // BC formats without alpha
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK:
    case VK_FORMAT_BC6H_UFLOAT_BLOCK:
    case VK_FORMAT_BC6H_SFLOAT_BLOCK:
      out.alpha.clear();
      out.constantOpaque = true;
      return true;

    // uncompressed formats with 8-bit alpha in the 4th component
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: {
      for(size_t i = 0; i < size_t(out.width) * out.height; i++)
      {
        out.alpha[i] = src[i * 4 + 3];
      }
      return true;
    }

    // float formats with alpha (nv_dds decompresses some bitmask files to RGBA32F)
    case VK_FORMAT_R32G32B32A32_SFLOAT: {
      const float* pixels = (const float*)src;
      for(size_t i = 0; i < size_t(out.width) * out.height; i++)
      {
        const float a = pixels[i * 4 + 3];
        out.alpha[i]  = uint8_t(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
      }
      return true;
    }
    case VK_FORMAT_R16G16B16A16_UNORM: {
      const uint16_t* pixels = (const uint16_t*)src;
      for(size_t i = 0; i < size_t(out.width) * out.height; i++)
      {
        out.alpha[i] = uint8_t(pixels[i * 4 + 3] >> 8);
      }
      return true;
    }

    // uncompressed formats without alpha
    case VK_FORMAT_R8G8B8_UNORM:
    case VK_FORMAT_R8G8B8_SRGB:
    case VK_FORMAT_B8G8R8_UNORM:
    case VK_FORMAT_B8G8R8_SRGB:
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R32G32B32_SFLOAT:
      out.alpha.clear();
      out.constantOpaque = true;
      return true;

    default:
      LOGE("%s: unsupported VkFormat %d for alpha extraction\n", name, int(format));
      return false;
  }
}

static bool decodeAlphaFromKtx(const uint8_t* fileData, size_t fileSize, const char* name, AlphaImage& out)
{
  // nv_ktx reads both KTX1 (GL formats auto-converted to VkFormat) and KTX2
  nv_ktx::KTXImage     ktx;
  nv_ktx::ReadSettings settings;
  settings.mips = false;  // only need the base mip

  nv_ktx::ErrorWithText result = ktx.readFromMemory((const char*)fileData, fileSize, settings);
  if(result.has_value())
  {
    LOGE("KTX read failed for %s: %s\n", name, result->c_str());
    return false;
  }

  out.width  = ktx.mip_0_width;
  out.height = std::max(ktx.mip_0_height, 1u);

  const std::vector<char>& mip0 = ktx.subresource(0, 0, 0);
  return extractAlphaFromVkFormat(ktx.format, (const uint8_t*)mip0.data(), name, out);
}

static bool decodeAlphaFromDds(const uint8_t* fileData, size_t fileSize, const char* name, AlphaImage& out)
{
  nv_dds::Image        dds;
  nv_dds::ReadSettings settings;
  settings.mips = false;  // only need the base mip

  nv_dds::ErrorWithText result = dds.readFromMemory((const char*)fileData, fileSize, settings);
  if(result.has_value())
  {
    LOGE("DDS read failed for %s: %s\n", name, result->c_str());
    return false;
  }

  out.width  = dds.getWidth(0);
  out.height = dds.getHeight(0);

  const VkFormat format = texture_formats::dxgiToVulkan(dds.dxgiFormat);
  if(format == VK_FORMAT_UNDEFINED)
  {
    LOGE("DDS %s: unknown DXGI format %u\n", name, dds.dxgiFormat);
    return false;
  }

  const nv_dds::Subresource& mip0 = dds.subresource(0, 0, 0);
  return extractAlphaFromVkFormat(format, (const uint8_t*)mip0.data.data(), name, out);
}

static bool decodeAlphaFromStb(const uint8_t* fileData, size_t fileSize, const char* name, AlphaImage& out)
{
  int width = 0, height = 0, componentsInFile = 0;

  stbi_uc* pixels = stbi_load_from_memory(fileData, int(fileSize), &width, &height, &componentsInFile, 4);
  if(!pixels)
  {
    LOGE("stb_image failed for %s: %s\n", name, stbi_failure_reason());
    return false;
  }

  out.width  = uint32_t(width);
  out.height = uint32_t(height);

  if(componentsInFile == 4 || componentsInFile == 2)  // RGBA or gray+alpha
  {
    out.alpha.resize(size_t(width) * height);
    for(size_t i = 0; i < out.alpha.size(); i++)
    {
      out.alpha[i] = pixels[i * 4 + 3];
    }
  }
  else
  {
    out.alpha.clear();
    out.constantOpaque = true;
  }

  stbi_image_free(pixels);
  return true;
}

bool decodeAlphaImage(const GltfScene& scene, const cgltf_image* image, AlphaImage& out)
{
  const uint8_t* fileData = nullptr;
  size_t         fileSize = 0;

  nvutils::FileReadMapping fileMapping;
  std::vector<uint8_t>     scratch;
  std::string              name = image->name ? image->name : (image->uri ? image->uri : "<embedded>");

  if(image->uri && strncmp(image->uri, "data:", 5) != 0)
  {
    // external file, resolved relative to the gltf, uri-decoded
    std::string uri(image->uri);
    cgltf_decode_uri(uri.data());
    uri.resize(strlen(uri.c_str()));

    std::filesystem::path filePath = scene.baseDir() / nvutils::pathFromUtf8(uri);
    if(!fileMapping.open(filePath))
    {
      LOGE("cannot open image file: %s\n", nvutils::utf8FromPath(filePath).c_str());
      return false;
    }
    fileData = (const uint8_t*)fileMapping.data();
    fileSize = fileMapping.size();
  }
  else if(image->buffer_view)
  {
    fileData = scene.readBufferView(image->buffer_view, scratch);
    fileSize = image->buffer_view->size;
    if(!fileData)
    {
      LOGE("cannot read image buffer view for %s\n", name.c_str());
      return false;
    }
  }
  else
  {
    LOGE("image %s has no usable data source\n", name.c_str());
    return false;
  }

  // dispatch by magic: KTX1 ("«KTX 11»"), KTX2 ("«KTX 20»"), DDS ("DDS "), else stb
  static const uint8_t ktx1Magic[] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB};
  static const uint8_t ktx2Magic[] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB};
  static const uint8_t ddsMagic[]  = {0x44, 0x44, 0x53, 0x20};  // "DDS "

  if(fileSize >= 8 && (memcmp(fileData, ktx2Magic, 8) == 0 || memcmp(fileData, ktx1Magic, 8) == 0))
  {
    return decodeAlphaFromKtx(fileData, fileSize, name.c_str(), out);
  }
  if(fileSize >= 4 && memcmp(fileData, ddsMagic, 4) == 0)
  {
    return decodeAlphaFromDds(fileData, fileSize, name.c_str(), out);
  }
  return decodeAlphaFromStb(fileData, fileSize, name.c_str(), out);
}

//////////////////////////////////////////////////////////////////////////
// cache

void AlphaImageCache::init(const GltfScene* scene)
{
  m_scene = scene;
  m_entries.resize(scene->data()->images_count);
  for(auto& entry : m_entries)
  {
    entry = std::make_unique<Entry>();
  }
}

void AlphaImageCache::addPendingJobs(const cgltf_image* image, uint32_t count)
{
  m_entries[m_scene->imageIndex(image)]->pendingJobs += count;
}

AlphaImageCache::Entry* AlphaImageCache::acquire(const cgltf_image* image)
{
  Entry* entry = m_entries[m_scene->imageIndex(image)].get();

  std::unique_lock lock(entry->mutex);
  if(!entry->ready)
  {
    if(entry->decodedOnce.exchange(1) == 0)
    {
      // first acquirer decodes while holding the entry lock;
      // other jobs of this image wait on the condition variable
      entry->failed = !decodeAlphaImage(*m_scene, image, entry->image);
      entry->ready  = true;
      m_decoded++;

      uint32_t live = ++m_live;
      uint32_t peak = m_peakLive.load();
      while(live > peak && !m_peakLive.compare_exchange_weak(peak, live))
      {
      }
      entry->cv.notify_all();
    }
    else
    {
      entry->cv.wait(lock, [&] { return entry->ready; });
    }
  }

  return entry->failed ? nullptr : entry;
}

void AlphaImageCache::release(const cgltf_image* image)
{
  Entry* entry = m_entries[m_scene->imageIndex(image)].get();

  std::unique_lock lock(entry->mutex);
  assert(entry->pendingJobs > 0);
  entry->pendingJobs--;
  if(entry->pendingJobs == 0 && entry->ready)
  {
    // last job done: free alpha plane and backend object
    entry->image.alpha = {};
    entry->backendData.reset();
    if(!entry->failed)
    {
      m_live--;
    }
  }
}

}  // namespace gltfomm
