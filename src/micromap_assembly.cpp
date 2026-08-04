/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "micromap_assembly.hpp"
#include "gltf_writer.hpp"

#include <algorithm>
#include <fstream>

#include <nvutils/file_operations.hpp>
#include <nvutils/logger.hpp>

namespace gltfomm {

static const char* EXTENSION_NAME = "EXT_mesh_opacity_micromap";

// glTF accessor component types
static constexpr int COMPONENT_TYPE_SHORT = 5122;
static constexpr int COMPONENT_TYPE_INT   = 5124;

static void alignTo4(std::vector<uint8_t>& blob)
{
  blob.resize((blob.size() + 3) & ~size_t(3));
}

bool assembleMicromaps(const BakeJobList&             jobList,
                       const std::vector<BakeResult>& results,
                       GltfWriter&                    writer,
                       const std::filesystem::path&   ommBinPath,
                       AssemblyStats&                 stats)
{
  assert(jobList.jobs.size() == results.size());

  std::vector<uint8_t> blob;

  // the single new buffer gets the current buffer count as its JSON index
  const size_t ommBufferIndex = writer.bufferCount();

  GltfWriter::json micromapsArray = GltfWriter::json::array();

  for(size_t jobIdx = 0; jobIdx < jobList.jobs.size(); jobIdx++)
  {
    const BakeJob&    job    = jobList.jobs[jobIdx];
    const BakeResult& result = results[jobIdx];

    if(!result.success || result.constantOpaque)
    {
      stats.skippedFailed++;
      continue;
    }

    // uniform special state across all triangles -> no micromap needed
    const bool allSame = !result.indices.empty()
                         && std::all_of(result.indices.begin(), result.indices.end(),
                                        [&](int32_t v) { return v == result.indices[0]; });
    if(allSame && result.indices[0] < 0)
    {
      stats.skippedUniform++;
      continue;
    }

    if(result.triangles.empty() || result.usage.empty())
    {
      // mixed special-only results cannot form a valid micromap object
      stats.skippedUniform++;
      continue;
    }

    // ---- binary data -> new buffer ----

    alignTo4(blob);
    const size_t dataOffset = blob.size();
    blob.insert(blob.end(), result.arrayData.begin(), result.arrayData.end());
    const size_t dataView = writer.appendBufferView(ommBufferIndex, dataOffset, result.arrayData.size());

    alignTo4(blob);
    const size_t triOffset = blob.size();
    blob.insert(blob.end(), (const uint8_t*)result.triangles.data(),
                (const uint8_t*)result.triangles.data() + result.triangles.size() * sizeof(MicromapTriangle));
    const size_t triView = writer.appendBufferView(ommBufferIndex, triOffset, result.triangles.size() * sizeof(MicromapTriangle));

    // ---- micromapIndices accessor (smallest signed type that fits) ----

    int32_t maxIndex = 0;
    for(int32_t index : result.indices)
    {
      maxIndex = std::max(maxIndex, index);
    }

    alignTo4(blob);
    const size_t indexOffset = blob.size();
    int          componentType;
    size_t       indexByteSize;
    if(maxIndex <= 32767)
    {
      componentType = COMPONENT_TYPE_SHORT;
      indexByteSize = result.indices.size() * sizeof(int16_t);
      blob.reserve(blob.size() + indexByteSize);
      for(int32_t index : result.indices)
      {
        int16_t v = int16_t(index);
        blob.insert(blob.end(), (const uint8_t*)&v, (const uint8_t*)&v + sizeof(v));
      }
    }
    else
    {
      componentType = COMPONENT_TYPE_INT;
      indexByteSize = result.indices.size() * sizeof(int32_t);
      blob.insert(blob.end(), (const uint8_t*)result.indices.data(), (const uint8_t*)result.indices.data() + indexByteSize);
    }

    const size_t indexView     = writer.appendBufferView(ommBufferIndex, indexOffset, indexByteSize);
    const size_t indexAccessor = writer.appendAccessor(indexView, 0, componentType, "SCALAR", result.indices.size());

    // ---- extension objects ----

    GltfWriter::json usageCounts  = GltfWriter::json::array();
    GltfWriter::json usageLevels  = GltfWriter::json::array();
    GltfWriter::json usageFormats = GltfWriter::json::array();
    for(const UsageEntry& usage : result.usage)
    {
      usageCounts.push_back(usage.count);
      usageLevels.push_back(usage.subdivisionLevel);
      usageFormats.push_back(usage.format);
    }

    const size_t micromapIndex = micromapsArray.size();
    micromapsArray.push_back({{"data", dataView},
                              {"triangles", triView},
                              {"usageCounts", std::move(usageCounts)},
                              {"usageLevels", std::move(usageLevels)},
                              {"usageFormats", std::move(usageFormats)}});

    for(const BakeJob::PrimRef& primRef : job.primitives)
    {
      if(!writer.setPrimitiveExtension(primRef.meshIndex, primRef.primIndex, EXTENSION_NAME,
                                       {{"micromap", micromapIndex}, {"micromapIndices", indexAccessor}}))
      {
        LOGE("failed to patch mesh %zu primitive %zu\n", primRef.meshIndex, primRef.primIndex);
        return false;
      }
      stats.patchedPrimitives++;
    }

    stats.micromaps++;
    stats.dataBytes += result.arrayData.size();
    stats.triangleBytes += result.triangles.size() * sizeof(MicromapTriangle);
    stats.indexBytes += indexByteSize;
  }

  if(stats.micromaps == 0)
  {
    LOGW("no micromaps produced, output document is unmodified\n");
    return true;
  }

  writer.addExtensionUsed(EXTENSION_NAME);
  writer.setRootExtension(EXTENSION_NAME, {{"micromaps", std::move(micromapsArray)}});
  writer.appendBuffer(nvutils::utf8FromPath(ommBinPath.filename()), blob.size());

  std::ofstream binFile(ommBinPath, std::ios::binary);
  if(!binFile || !binFile.write((const char*)blob.data(), std::streamsize(blob.size())))
  {
    LOGE("failed to write %s\n", nvutils::utf8FromPath(ommBinPath).c_str());
    return false;
  }

  return true;
}

}  // namespace gltfomm
