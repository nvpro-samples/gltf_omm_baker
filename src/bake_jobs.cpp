/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bake_jobs.hpp"
#include "alpha_image.hpp"
#include "gltf_scene.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include <nvutils/logger.hpp>
#include <nvutils/parallel_work.hpp>

namespace gltfomm {

//////////////////////////////////////////////////////////////////////////

static uint64_t fnv1a64(const void* data, size_t size, uint64_t hash = 0xcbf29ce484222325ull)
{
  const uint8_t* bytes = (const uint8_t*)data;
  for(size_t i = 0; i < size; i++)
  {
    hash = (hash ^ bytes[i]) * 0x100000001b3ull;
  }
  return hash;
}

template <typename T>
static uint64_t fnv1a64Value(const T& value, uint64_t hash)
{
  return fnv1a64(&value, sizeof(T), hash);
}

//////////////////////////////////////////////////////////////////////////

bool loadJobGeometry(const GltfScene& scene, const BakeJob& job, std::vector<float>& uvs, std::vector<uint32_t>& indices)
{
  std::vector<uint8_t> scratch;

  uvs.resize(job.uvAccessor->count * 2);
  if(!scene.readAccessorFloats(job.uvAccessor, uvs.data(), scratch))
  {
    return false;
  }

  if(job.hasTransform)
  {
    // KHR_texture_transform: uv' = translate(offset) * rotate(rotation) * scale(scale) * uv
    // rotation is CW in UV space for positive values
    const float co = cosf(job.transform.rotation);
    const float si = sinf(job.transform.rotation);
    const float sx = job.transform.scale[0];
    const float sy = job.transform.scale[1];
    const float ox = job.transform.offset[0];
    const float oy = job.transform.offset[1];

    for(size_t i = 0; i < uvs.size(); i += 2)
    {
      const float u = uvs[i + 0] * sx;
      const float v = uvs[i + 1] * sy;
      uvs[i + 0]    = co * u + si * v + ox;
      uvs[i + 1]    = -si * u + co * v + oy;
    }
  }

  indices.resize(job.triangleCount * 3);
  if(job.indexAccessor)
  {
    if(!scene.readAccessorIndices(job.indexAccessor, indices.data(), scratch))
    {
      return false;
    }
  }
  else
  {
    for(uint32_t i = 0; i < job.triangleCount * 3; i++)
    {
      indices[i] = i;
    }
  }

  return true;
}

//////////////////////////////////////////////////////////////////////////

namespace {
// per-primitive candidate before dedup
struct Candidate
{
  BakeJob            job;   // single primitive job (primitives[0] filled)
  const cgltf_image* image = nullptr;
};
}  // namespace

bool collectBakeJobs(const GltfScene& scene, const BakeConfig& config, AlphaImageCache& imageCache, BakeJobList& out)
{
  const cgltf_data* data = scene.data();

  std::vector<Candidate> candidates;

  //////////////////////////////////////////////////////////////////////////
  // pass 1: sequential filtering

  for(size_t m = 0; m < data->meshes_count; m++)
  {
    const cgltf_mesh& mesh = data->meshes[m];
    for(size_t p = 0; p < mesh.primitives_count; p++)
    {
      const cgltf_primitive& prim = mesh.primitives[p];
      out.stats.primitivesTotal++;

      const cgltf_material* material = prim.material;
      if(!material || material->alpha_mode == cgltf_alpha_mode_opaque
         || (material->alpha_mode == cgltf_alpha_mode_mask && !config.bakeMask)
         || (material->alpha_mode == cgltf_alpha_mode_blend && !config.bakeBlend))
      {
        out.stats.skippedAlphaMode++;
        continue;
      }

      if(prim.type != cgltf_primitive_type_triangles)
      {
        out.stats.skippedNonTriangles++;
        continue;
      }

      if(prim.has_draco_mesh_compression)
      {
        LOGW("mesh %zu prim %zu: draco compression not supported, skipped\n", m, p);
        out.stats.skippedUnsupported++;
        continue;
      }

      if(prim.has_opacity_micromap && !config.force)
      {
        out.stats.skippedHasExtension++;
        continue;
      }

      if(!material->has_pbr_metallic_roughness || !material->pbr_metallic_roughness.base_color_texture.texture)
      {
        // constant alpha only — a micromap adds no spatial information
        out.stats.skippedNoTexture++;
        continue;
      }

      const cgltf_texture_view& texView = material->pbr_metallic_roughness.base_color_texture;
      const cgltf_texture*      texture = texView.texture;
      const cgltf_image*        image   = texture->image ? texture->image : texture->basisu_image;
      if(!image)
      {
        out.stats.skippedNoTexture++;
        continue;
      }

      const float factorAlpha = material->pbr_metallic_roughness.base_color_factor[3];
      if(factorAlpha <= 0.0f)
      {
        LOGW("mesh %zu prim %zu: baseColorFactor.a == 0, fully transparent, skipped\n", m, p);
        out.stats.skippedTransparent++;
        continue;
      }

      // resolve UV set (transform may override the texcoord index)
      int texcoordIndex = texView.texcoord;
      if(texView.has_transform && texView.transform.has_texcoord)
      {
        texcoordIndex = texView.transform.texcoord;
      }

      const cgltf_accessor* uvAccessor = nullptr;
      for(size_t a = 0; a < prim.attributes_count; a++)
      {
        if(prim.attributes[a].type == cgltf_attribute_type_texcoord && prim.attributes[a].index == texcoordIndex)
        {
          uvAccessor = prim.attributes[a].data;
          break;
        }
      }
      if(!uvAccessor)
      {
        out.stats.skippedNoUvs++;
        continue;
      }

      Candidate candidate;
      BakeJob&  job = candidate.job;

      job.primitives    = {{m, p}};
      job.uvAccessor    = uvAccessor;
      job.indexAccessor = prim.indices;
      job.image         = image;
      job.triangleCount = uint32_t((prim.indices ? prim.indices->count : uvAccessor->count) / 3);
      job.alphaMode     = material->alpha_mode;

      if(texture->sampler)
      {
        job.wrapS         = texture->sampler->wrap_s;
        job.wrapT         = texture->sampler->wrap_t;
        job.filterNearest = texture->sampler->mag_filter == 9728;  // GL_NEAREST
      }

      // effective cutoff: fold baseColorFactor.a into the material cutoff
      float cutoff = config.alphaCutoff >= 0.0f ? config.alphaCutoff :
                     (material->alpha_mode == cgltf_alpha_mode_mask ? material->alpha_cutoff : 0.5f);
      job.alphaCutoff = std::min(cutoff / factorAlpha, 1.0f);

      // BLEND always needs unknown states
      job.format = (material->alpha_mode == cgltf_alpha_mode_blend) ? 4 : config.format;

      if(texView.has_transform)
      {
        job.hasTransform = true;
        job.transform    = texView.transform;
      }

      if(job.triangleCount == 0)
      {
        out.stats.skippedUnsupported++;
        continue;
      }

      candidate.image = image;
      candidates.push_back(std::move(candidate));
    }
  }

  //////////////////////////////////////////////////////////////////////////
  // pass 2: parallel content hashing (decode -> hash -> discard)

  std::vector<uint64_t> hashes(candidates.size());
  std::atomic_bool      hadError{false};

  nvutils::parallel_batches_pooled<1>(
      candidates.size(),
      [&](uint64_t idx, uint32_t /*threadIdx*/) {
        const BakeJob& job = candidates[idx].job;

        std::vector<float>    uvs;
        std::vector<uint32_t> indices;
        if(!loadJobGeometry(scene, job, uvs, indices))
        {
          hadError = true;
          return;
        }

        uint64_t hash = fnv1a64(uvs.data(), uvs.size() * sizeof(float));
        hash          = fnv1a64(indices.data(), indices.size() * sizeof(uint32_t), hash);

        // image identity: uri when external, buffer view content otherwise
        if(job.image->uri)
        {
          hash = fnv1a64(job.image->uri, strlen(job.image->uri), hash);
        }
        else if(job.image->buffer_view)
        {
          std::vector<uint8_t> scratch;
          const uint8_t*       imageData = scene.readBufferView(job.image->buffer_view, scratch);
          if(imageData)
          {
            hash = fnv1a64(imageData, job.image->buffer_view->size, hash);
          }
        }

        // bake-relevant parameters
        hash = fnv1a64Value(job.wrapS, hash);
        hash = fnv1a64Value(job.wrapT, hash);
        hash = fnv1a64Value(job.filterNearest, hash);
        hash = fnv1a64Value(job.alphaMode, hash);
        hash = fnv1a64Value(job.alphaCutoff, hash);
        hash = fnv1a64Value(job.format, hash);

        hashes[idx] = hash;
      },
      config.threads);

  if(hadError)
  {
    LOGE("failed to decode primitive data during job collection\n");
    return false;
  }

  //////////////////////////////////////////////////////////////////////////
  // pass 3: sequential dedup into unique jobs

  std::unordered_map<uint64_t, size_t> hashToJob;

  for(size_t c = 0; c < candidates.size(); c++)
  {
    auto [it, isNew] = hashToJob.try_emplace(hashes[c], out.jobs.size());
    if(isNew)
    {
      BakeJob& job    = out.jobs.emplace_back(std::move(candidates[c].job));
      job.contentHash = hashes[c];
    }
    else
    {
      out.jobs[it->second].primitives.push_back(candidates[c].job.primitives[0]);
      out.stats.dedupedPrimitives++;
    }
    out.stats.primitivesBaked++;
  }

  // sort by image so decodes cluster and images can be released early
  std::sort(out.jobs.begin(), out.jobs.end(),
            [](const BakeJob& a, const BakeJob& b) { return a.image < b.image; });

  for(const BakeJob& job : out.jobs)
  {
    imageCache.addPendingJobs(job.image, 1);
  }

  return true;
}

}  // namespace gltfomm
