// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include "common/hash.h"
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = 11u;
static constexpr u32 ShaderMetaVersion = 6u;
static constexpr u32 PipelineKeyVersion = 3u;

template <typename T>
static bool ReadVector(Reader& reader, T& values) {
    using Value = typename T::value_type;
    static_assert(std::is_trivially_copyable_v<Value>);
    size_t count{};
    if (reader.ar.Remaining() < sizeof(count)) {
        return false;
    }
    reader.Read(count);
    if (count > reader.ar.Remaining() / sizeof(Value)) {
        return false;
    }
    values.resize(count);
    if (count) {
        reader.Read(values.data(), count * sizeof(Value));
    }
    return true;
}
} // namespace Serialization

namespace Vulkan {

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
}

void RegisterShaderMeta(const Shader::Info& info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(Serialization::ShaderBinaryVersion);

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", perm_hash), ar.TakeOff());
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", pgm_hash, perm_idx),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info, u64 hash,
                    Shader::StageSpecialization& spec, size_t& perm_idx) {
    if (ar.Remaining() < 2 * sizeof(u32) + sizeof(hash) + sizeof(perm_idx)) {
        return false;
    }
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return false;
    }

    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != Serialization::ShaderBinaryVersion) {
        return false;
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);
    if (perm_hash_ar != hash || perm_idx >= 4096) {
        return false;
    }

    if (!spec.Deserialize(ar) || !info.Deserialize(ar) ||
        HashCombine(info.pgm_hash, perm_idx) != hash) {
        return false;
    }
    // Older fetch shader records can have up to one size_t of zero padding.
    return ar.IsEoS() || (!spec.fetch_shader_data.Empty() && ar.Remaining() <= sizeof(size_t) &&
                          std::all_of(ar.CurrPtr(), ar.CurrPtr() + ar.Remaining(),
                                      [](u8 byte) { return byte == 0; }));
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

struct PipelineCache::WarmupBatch {
    struct Compute {
        ComputePipelineKey key;
        ComputePipeline::SerializationSupport data;
        const Shader::Info* info;
        vk::ShaderModule module;
        std::unique_ptr<ComputePipeline> result;
    };
    struct Graphics {
        GraphicsPipelineKey key;
        GraphicsPipeline::SerializationSupport data;
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        Shader::Gcn::FetchShaderData fetch;
        std::unique_ptr<GraphicsPipeline> result;
    };

    size_t Size() const {
        return compute.size() + graphics.size();
    }

    std::vector<Compute> compute;
    std::vector<Graphics> graphics;
};

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar, WarmupBatch& batch) {
    WarmupBatch::Compute job{};
    if (ar.Remaining() != sizeof(job.key.value) || !job.key.Deserialize(ar) ||
        !job.data.Deserialize(ar) || compute_pipelines.contains(job.key) ||
        !LoadPipelineStage(job.key.value, Shader::SwStage::Compute, job.info, job.module,
                           nullptr)) {
        return false;
    }
    compute_pipelines.try_emplace(job.key);
    batch.compute.emplace_back(std::move(job));
    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};
    if (ar.Remaining() < sizeof(vertex_attributes) + sizeof(vertex_bindings) + sizeof(divisors) +
                             sizeof(multisampling)) {
        return false;
    }

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    if (vertex_attributes.size() > vertex_attributes.capacity() ||
        vertex_bindings.size() > vertex_bindings.capacity() ||
        divisors.size() > divisors.capacity() || multisampling.pNext || multisampling.pSampleMask) {
        return false;
    }
    return ReadVector(sdata, tcs) && ReadVector(sdata, tes) && ar.IsEoS();
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar, WarmupBatch& batch) {
    WarmupBatch::Graphics job{};
    if (ar.Remaining() < sizeof(job.key) || !job.key.Deserialize(ar) ||
        !job.key.stage_hashes[u32(Shader::SwStage::Vertex)] ||
        job.key.num_color_attachments > AmdGpu::NUM_COLOR_BUFFERS ||
        graphics_pipelines.contains(job.key) || !job.data.Deserialize(ar)) {
        return false;
    }
    for (u32 i = 0; i < MaxShaderStages; ++i) {
        const auto hash = job.key.stage_hashes[i];
        if (hash && !LoadPipelineStage(hash, Shader::SwStage(i), job.infos[i], job.modules[i],
                                       &job.fetch)) {
            return false;
        }
    }
    graphics_pipelines.try_emplace(job.key);
    batch.graphics.emplace_back(std::move(job));
    return true;
}

bool PipelineCache::LoadPipelineStage(u64 hash, Shader::SwStage stage, const Shader::Info*& info,
                                      vk::ShaderModule& module,
                                      Shader::Gcn::FetchShaderData* fetch) {
    std::vector<u8> meta;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", hash),
                                       meta);
    Serialization::Archive ar{std::move(meta)};
    auto program = std::make_unique<Program>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t perm_idx{};
    if (!LoadShaderMeta(ar, program->info, hash, spec, perm_idx) ||
        program->info.sw_stage != stage) {
        return false;
    }

    std::vector<u32> spv{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}_{}", program->info.pgm_hash, perm_idx),
                                       spv);
    if (spv.size() < 5 || spv.front() != 0x07230203) {
        return false;
    }

    // Permutation hash depends on shader variation index. To prevent collisions, we need insert it
    // at the exact position rather than append

    auto [it_pgm, new_program] = program_cache.try_emplace(program->info.pgm_hash);
    if (new_program) {
        module = CompileSPV(spv, instance.GetDevice());
        it_pgm.value() = std::move(program);
    } else {
        const auto& it = std::ranges::find(it_pgm.value()->modules, spec, &Program::Module::spec);
        if (it != it_pgm.value()->modules.end()) {
            // A matching permutation is valid only at its original index. A different index means
            // the store holds entries from more than one cache generation, so this pipeline is
            // left to compile at runtime.
            const auto idx = std::distance(it_pgm.value()->modules.begin(), it);
            if (perm_idx != idx) {
                LOG_WARNING(Render_Vulkan,
                            "Cached permutation {} of {}_{:x} conflicts with index {}, skipping "
                            "preload",
                            perm_idx, program->info.hw_stage, program->info.pgm_hash, idx);
                return false;
            }
            module = it->module;
        } else {
            module = CompileSPV(spv, instance.GetDevice());
        }
    }
    info = &it_pgm.value()->info;
    spec.info = info;
    if (fetch && !spec.fetch_shader_data.Empty()) {
        *fetch = spec.fetch_shader_data;
    }
    it_pgm.value()->InsertPermut(module, std::move(spec), perm_idx);

    return true;
}

static unsigned WarmupThreads() {
    const unsigned available = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
    if (const char* env = std::getenv("NHLPORT_PIPELINE_THREADS");
        env && *env >= '1' && *env <= '4' && !env[1]) {
        return std::min(available, unsigned(*env - '0'));
    }
    return available;
}

static void RunWarmupWorkers(size_t count, unsigned threads, const auto& compile) {
    std::atomic<size_t> next{};
    const auto worker = [&] {
        while (true) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) {
                return;
            }
            compile(i);
        }
    };
    std::vector<std::jthread> workers;
    for (unsigned i = 1; i < threads && i < count; ++i) {
        try {
            workers.emplace_back(worker);
        } catch (const std::system_error& error) {
            LOG_WARNING(Render_Vulkan, "Could not start pipeline worker: {}", error.what());
            break;
        }
    }
    worker();
}

void PipelineCache::CompileBatch(WarmupBatch& batch, unsigned threads) {
    // Vulkan synchronizes access to a default pipeline cache. Keep archive and map access serial.
    const auto cache = *pipeline_cache;
    RunWarmupWorkers(batch.Size(), threads, [&](size_t i) {
        if (i < batch.graphics.size()) {
            auto& job = batch.graphics[i];
            job.result = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, job.key, cache, job.infos, runtime_infos,
                &job.fetch, job.modules, job.data, true);
        } else {
            auto& job = batch.compute[i - batch.graphics.size()];
            job.result =
                std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile, cache,
                                                  job.key, *job.info, job.module, job.data, true);
        }
    });
    for (auto& job : batch.graphics) {
        graphics_pipelines.at(job.key) = std::move(job.result);
    }
    for (auto& job : batch.compute) {
        compute_pipelines.at(job.key) = std::move(job.result);
    }
    batch.graphics.clear();
    batch.compute.clear();
}

void PipelineCache::WarmUp() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }

    Storage::DataBase::Instance().Open();

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (!profile_data.empty()) {
        Shader::Profile cached_profile{};
        if (profile_data.size() == sizeof(cached_profile)) {
            std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
        }
        if (profile_data.size() != sizeof(cached_profile) || cached_profile != profile) {
            LOG_WARNING(
                Render,
                "Pipeline cache isn't compatible with current system. Rebuilding the cache");
            Storage::DataBase::Instance().Reset();
            profile_data.clear();
        }
    }
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return;
    }
    u32 num_pipelines{};
    u32 num_total_pipelines{};
    const auto start = std::chrono::steady_clock::now();
    const unsigned threads = WarmupThreads();
    WarmupBatch batch;

    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            if (data.size() < 2 * sizeof(u32)) {
                return;
            }

            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            if ((is_compute == 1 && LoadComputePipeline(ar, batch)) ||
                (is_compute == 0 && LoadGraphicsPipeline(ar, batch))) {
                ++num_pipelines;
                if (batch.Size() == 128) {
                    CompileBatch(batch, threads);
                }
            }
        });
    CompileBatch(batch, threads);

    const auto elapsed = std::chrono::steady_clock::now() - start;
    LOG_INFO(Render, "Preloaded {} pipelines in {} ms (up to {} threads)", num_pipelines,
             std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), threads);
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::Sync() {
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer info{ar};

    info.Write(this, sizeof(InfoPersistent));
    info.Write(flattened_ud_buf);
    srt_info.Serialize(ar);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};
    if (ar.Remaining() < sizeof(InfoPersistent)) {
        return false;
    }
    info.Read(this, sizeof(Shader::InfoPersistent));
    return buffers.size() <= buffers.capacity() && images.size() <= images.capacity() &&
           samplers.size() <= samplers.capacity() && fmasks.size() <= fmasks.capacity() &&
           ReadVector(info, flattened_ud_buf) && srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};
    if (ar.Remaining() < sizeof(size) + sizeof(vertex_offset_sgpr) + sizeof(instance_offset_sgpr)) {
        return false;
    }
    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    return ReadVector(fetch, attributes);
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer srt{ar};

    srt.Write(this, sizeof(*this));
    if (walker_func_size) {
        srt.Write(reinterpret_cast<void*>(walker_func), walker_func_size);
    }
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};
    if (ar.Remaining() < sizeof(*this)) {
        return false;
    }
    srt.Read(this, sizeof(*this));
    walker_func = nullptr;
    if (walker_func_size > ar.Remaining()) {
        return false;
    }
    if (walker_func_size) {
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer spec{ar};

    spec.Write(start);
    spec.Write(runtime_info);

    spec.Write(bitset.to_string());

    if (!fetch_shader_data.Empty()) {
        spec.Write(sizeof(fetch_shader_data));
        fetch_shader_data.Serialize(ar);
    } else {
        spec.Write(size_t{0});
    }

    spec.Write(vs_attribs);
    spec.Write(buffers);
    spec.Write(images);
    spec.Write(fmasks);
    spec.Write(samplers);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader spec{ar};
    if (ar.Remaining() < sizeof(start) + sizeof(runtime_info)) {
        return false;
    }
    spec.Read(start);
    spec.Read(runtime_info);

    std::string bits{};
    if (!ReadVector(spec, bits) || bits.size() != MaxStageResources ||
        bits.find_first_not_of("01") != std::string::npos || ar.Remaining() < sizeof(size_t)) {
        return false;
    }
    bitset = std::bitset<MaxStageResources>(bits);

    size_t fetch_data_size{};
    spec.Read(fetch_data_size);

    if (fetch_data_size &&
        (fetch_data_size != sizeof(fetch_shader_data) || !fetch_shader_data.Deserialize(ar))) {
        return false;
    }

    return ReadVector(spec, vs_attribs) && ReadVector(spec, buffers) && ReadVector(spec, images) &&
           ReadVector(spec, fmasks) && ReadVector(spec, samplers);
}

} // namespace Shader
