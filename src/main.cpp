/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

// gltf_omm_baker
//
// Console tool that bakes opacity micromaps for glTF files and stores them
// using the EXT_mesh_opacity_micromap extension.

#include <algorithm>
#include <atomic>
#include <chrono>

#include <nvutils/file_operations.hpp>
#include <nvutils/logger.hpp>
#include <nvutils/parameter_parser.hpp>
#include <nvutils/parameter_registry.hpp>

#include <nvutils/parallel_work.hpp>

#include "alpha_image.hpp"
#include "bake_jobs.hpp"
#include "baker_backend.hpp"
#include "config.hpp"
#include "gltf_scene.hpp"
#include "gltf_writer.hpp"
#include "micromap_assembly.hpp"

using namespace gltfomm;

namespace gltfomm {
#ifdef USE_OMM_SDK
void printOmmSdkVersion();
#endif
}  // namespace gltfomm

int main(int argc, char** argv)
{
  BakeConfig config;

  nvutils::ParameterRegistry registry;
  nvutils::ParameterParser   parser(
      "gltf_omm_baker: bakes opacity micromaps into glTF files (EXT_mesh_opacity_micromap)\n"
        "usage: gltf_omm_baker <input.gltf|glb> [options]");

  // positional input triggered by extension alone
  registry.add({"input", "input glTF file"}, {".gltf", ".glb"}, &config.inputFile);
  registry.add({"output", "output file path (default: <input>_omm.<ext>)", "o"}, &config.outputFile);
  registry.add({"mask", "bake micromaps for alphaMode MASK materials"}, &config.bakeMask);
  registry.add({"blend", "bake micromaps for alphaMode BLEND materials (always 4-state)"}, &config.bakeBlend);
  registry.add({"alphacutoff", "override material alphaCutoff for MASK materials, < 0 uses per-material value"},
               &config.alphaCutoff, -1.0f, 1.0f);
  registry.add({"format", "micromap format: 2 = 2-state, 4 = 4-state"}, &config.format, 2u, 4u);
  registry.add({"maxsubdivlevel", "maximum micromap subdivision level"}, &config.maxSubdivLevel, 0u, 12u);
  registry.add({"subdivscale", "approx. microtriangle size in texels for adaptive subdivision"}, &config.subdivScale, 0.01f, 4096.0f);
  registry.add({"threads", "number of worker threads, 0 = hardware concurrency"}, &config.threads);
  registry.add({"backend", "bake backend: auto, omm, fallback"}, &config.backend);
  registry.add({"unknownstatepromotion", "OMM SDK mixed-state promotion: nearest (default), opaque, transparent"},
               &config.unknownStatePromotion);
  registry.add({"force", "rebake primitives that already have the extension"}, &config.force, true);
  registry.add({"stats", "print verbose per-primitive statistics"}, &config.stats, true);

  parser.add(registry);

  if(argc <= 1)
  {
    parser.printHelp();
    return 0;
  }

  parser.parse(argc, argv);

  if(config.inputFile.empty())
  {
    LOGE("no input file provided\n");
    parser.printHelp();
    return -1;
  }

  if(config.format != 2 && config.format != 4)
  {
    LOGE("--format must be 2 or 4\n");
    return -1;
  }

  if(config.unknownStatePromotion != "nearest" && config.unknownStatePromotion != "opaque" && config.unknownStatePromotion != "transparent")
  {
    LOGE("--unknownstatepromotion must be nearest, opaque or transparent\n");
    return -1;
  }

  if(config.outputFile.empty())
  {
    config.outputFile = config.inputFile;
    config.outputFile.replace_extension("");
    config.outputFile += "_omm";
    config.outputFile += config.inputFile.extension();
  }

  // the document is patched in place, so its relative buffer/image uris only resolve next to the input
  std::filesystem::path outputDir = config.outputFile.parent_path();
  std::filesystem::path inputDir  = config.inputFile.parent_path();
  std::error_code       ec;
  if(!std::filesystem::equivalent(outputDir.empty() ? "." : outputDir, inputDir.empty() ? "." : inputDir, ec))
  {
    config.outputFile = inputDir / config.outputFile.filename();
    LOGW("output moved next to the input so relative uris keep working\n");
  }

  LOGI("input:  %s\n", nvutils::utf8FromPath(config.inputFile).c_str());
  LOGI("output: %s\n", nvutils::utf8FromPath(config.outputFile).c_str());
#ifdef USE_OMM_SDK
  printOmmSdkVersion();
#endif

  // load the scene through cgltf (memory-mapped buffers, read-only)
  GltfScene scene;
  if(!scene.load(config.inputFile))
  {
    return -1;
  }
  LOGI("loaded: %zu meshes, %zu materials, %zu images, %zu buffers\n", scene.data()->meshes_count,
       scene.data()->materials_count, scene.data()->images_count, scene.data()->buffers_count);

  if(scene.data()->opacity_micromaps_count)
  {
    size_t primsWithMicromap = 0;
    for(size_t m = 0; m < scene.data()->meshes_count; m++)
    {
      for(size_t p = 0; p < scene.data()->meshes[m].primitives_count; p++)
      {
        primsWithMicromap += scene.data()->meshes[m].primitives[p].has_opacity_micromap ? 1 : 0;
      }
    }
    LOGI("existing EXT_mesh_opacity_micromap: %zu micromaps, %zu primitives\n", scene.data()->opacity_micromaps_count, primsWithMicromap);
  }

  // load the original document for lossless patch-based output
  GltfWriter writer;
  if(!writer.load(config.inputFile))
  {
    return -1;
  }

  // collect bake jobs: one job per unique (geometry, texture, parameters) content
  AlphaImageCache imageCache;
  imageCache.init(&scene);

  BakeJobList jobList;
  if(!collectBakeJobs(scene, config, imageCache, jobList))
  {
    return -1;
  }

  const JobCollectionStats& jstats = jobList.stats;
  LOGI("bake jobs: %zu unique (from %u primitives, %u deduped)\n", jobList.jobs.size(), jstats.primitivesBaked, jstats.dedupedPrimitives);
  LOGI("skipped primitives: %u alphaMode, %u no-texture, %u fully-transparent, %u has-extension, %u no-uvs, %u non-triangles, %u unsupported (of %u total)\n",
       jstats.skippedAlphaMode, jstats.skippedNoTexture, jstats.skippedTransparent, jstats.skippedHasExtension,
       jstats.skippedNoUvs, jstats.skippedNonTriangles, jstats.skippedUnsupported, jstats.primitivesTotal);

  if(config.stats)
  {
    for(size_t i = 0; i < jobList.jobs.size(); i++)
    {
      const BakeJob& job = jobList.jobs[i];
      LOGI("  job %3zu: %6u tris, %2zu prims, image %2zu (%s), %s, cutoff %.3f, %u-state\n", i, job.triangleCount,
           job.primitives.size(), scene.imageIndex(job.image), job.image->uri ? job.image->uri : "<embedded>",
           job.alphaMode == cgltf_alpha_mode_mask ? "MASK" : "BLEND", job.alphaCutoff, job.format);
    }
  }

  // select bake backend
  std::unique_ptr<IBakerBackend> backend;
  if(config.backend == "auto")
  {
#ifdef USE_OMM_SDK
    backend = createOmmSdkBackend();
#endif
    if(!backend)
    {
      backend = createFallbackBackend();
    }
  }
  else if(config.backend == "omm")
  {
#ifdef USE_OMM_SDK
    backend = createOmmSdkBackend();
#else
    LOGE("--backend omm requested, but the tool was built without USE_OMM_SDK\n");
#endif
  }
  else if(config.backend == "fallback")
  {
    backend = createFallbackBackend();
  }
  else
  {
    LOGE("unknown --backend '%s' (use auto, omm or fallback)\n", config.backend.c_str());
  }

  if(!backend)
  {
    return -1;
  }
  LOGI("backend: %s\n", backend->name());

  // parallel bake, images stream in and out through the lazy cache
  std::vector<BakeResult> results(jobList.jobs.size());
  auto                    bakeStart = std::chrono::steady_clock::now();

  // progress in ~10% steps, printed by whichever worker completes the step
  const size_t        totalJobs    = jobList.jobs.size();
  const size_t        progressStep = std::max<size_t>(1, totalJobs / 10);
  std::atomic<size_t> jobsDone{0};

  nvutils::parallel_batches_pooled<1>(
      totalJobs,
      [&](uint64_t idx, uint32_t /*threadIdx*/) {
        backend->bake(scene, jobList.jobs[idx], imageCache, config, results[idx]);

        const size_t done = ++jobsDone;
        if(done == totalJobs || (done % progressStep == 0 && totalJobs - done >= progressStep))
        {
          const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - bakeStart).count();
          LOGI("baking: %zu/%zu jobs (%.0f%%), %.1fs\n", done, totalJobs, 100.0 * double(done) / double(totalJobs), elapsed);
        }
      },
      config.threads);

  const double bakeSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - bakeStart).count();
  LOGI("baked %zu jobs in %.2fs (%u images decoded, %u peak live)\n", jobList.jobs.size(), bakeSeconds,
       imageCache.decodedImages(), imageCache.peakLiveImages());

  // assemble extension data into a separate .omm.bin next to the output
  std::filesystem::path ommBinPath = config.outputFile;
  ommBinPath.replace_extension("");
  ommBinPath += ".omm.bin";

  AssemblyStats astats;
  if(!assembleMicromaps(jobList, results, writer, ommBinPath, astats))
  {
    return -1;
  }

  LOGI("micromaps: %u written (%u primitives patched), skipped %u uniform / %u failed\n", astats.micromaps,
       astats.patchedPrimitives, astats.skippedUniform, astats.skippedFailed);
  LOGI("omm bin: %.2f MB data, %.2f MB triangle records, %.2f MB indices -> %s\n", double(astats.dataBytes) / 1e6,
       double(astats.triangleBytes) / 1e6, double(astats.indexBytes) / 1e6, nvutils::utf8FromPath(ommBinPath).c_str());

  if(config.stats)
  {
    for(size_t i = 0; i < jobList.jobs.size(); i++)
    {
      const BakeResult& result = results[i];
      if(!result.success)
        continue;
      uint32_t specials = 0;
      for(int32_t v : result.indices)
        specials += v < 0 ? 1 : 0;
      LOGI("  job %3zu: %6zu records, %8zu data bytes, %6zu tris (%5u special)\n", i, result.triangles.size(),
           result.arrayData.size(), result.indices.size(), specials);
    }
  }

  if(!writer.save(config.outputFile))
  {
    return -1;
  }
  LOGI("written: %s\n", nvutils::utf8FromPath(config.outputFile).c_str());

  return 0;
}
