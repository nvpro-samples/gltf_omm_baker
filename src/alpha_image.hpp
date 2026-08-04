/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

#include <cgltf/cgltf.h>

namespace gltfomm {

class GltfScene;

// single-channel UNORM8 alpha plane of an image, mip 0 only
struct AlphaImage
{
  uint32_t             width  = 0;
  uint32_t             height = 0;
  std::vector<uint8_t> alpha;

  // image had no alpha channel at all (treated as constant 1.0)
  bool constantOpaque = false;

  bool valid() const { return constantOpaque || (width && height && alpha.size() == size_t(width) * height); }
};

// decodes the alpha channel of a glTF image (KTX2 via nv_ktx incl. BC block
// formats, PNG/JPG/... via stb_image); returns false on unsupported input
bool decodeAlphaImage(const GltfScene& scene, const cgltf_image* image, AlphaImage& out);

// Lazy, refcounted image cache: bake jobs acquire their image on demand from
// worker threads; the first acquirer decodes, others wait. Once the number of
// releases reaches the pre-declared job count, the alpha data (and optional
// backend data) is freed — peak memory is bounded by images in flight.
class AlphaImageCache
{
public:
  struct Entry
  {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    ready  = false;
    bool                    failed = false;
    AlphaImage              image;
    uint32_t                pendingJobs = 0;  // set by job collection
    std::shared_ptr<void>   backendData;      // per-image backend object (e.g. ommCpuTexture)

    // stats
    std::atomic_uint32_t decodedOnce{0};
  };

  void init(const GltfScene* scene);

  // declare that `count` bake jobs will use this image (before baking starts)
  void addPendingJobs(const cgltf_image* image, uint32_t count);

  // blocks until decoded; returns nullptr if decode failed
  Entry* acquire(const cgltf_image* image);

  // signals that one job using this image finished; frees data at zero
  void release(const cgltf_image* image);

  // stats
  uint32_t peakLiveImages() const { return m_peakLive.load(); }
  uint32_t decodedImages() const { return m_decoded.load(); }

private:
  const GltfScene*                    m_scene = nullptr;
  std::vector<std::unique_ptr<Entry>> m_entries;  // one per cgltf image
  std::atomic_uint32_t                m_live{0};
  std::atomic_uint32_t                m_peakLive{0};
  std::atomic_uint32_t                m_decoded{0};
};

}  // namespace gltfomm
