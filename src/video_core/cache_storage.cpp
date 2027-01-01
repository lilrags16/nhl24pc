// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <thread>
#include <unordered_set>
#include <fmt/format.h>
#include <miniz.h>
#include <queue>
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "video_core/cache_storage.h"

namespace Storage {

namespace fs = std::filesystem;

fs::path TitleCachePath() {
    constexpr std::string_view Allowed =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    const auto serial = Common::ElfInfo::Instance().GameSerial();
    if (serial.empty() || serial.find_first_not_of(Allowed) != std::string_view::npos) {
        return {};
    }
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / serial;
}

static constexpr const char* GetBlobFileExtension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta:
        return ".meta";
    case BlobType::ShaderBinary:
        return ".spv";
    case BlobType::PipelineKey:
        return ".key";
    case BlobType::ShaderProfile:
        return ".bin";
    default:
        UNREACHABLE();
    }
}

static fs::path TemporaryPath(fs::path path) {
    path += fmt::format(".{}.tmp", std::chrono::steady_clock::now().time_since_epoch().count());
    return path;
}

static void CommitFile(const fs::path& temp, const fs::path& path, bool success) {
    std::error_code ec;
    if (success) {
        fs::rename(temp, path, ec);
        if (!ec) {
            return;
        }
    }
    LOG_WARNING(Render, "Could not save shader cache file {}", path.string());
    fs::remove(temp, ec);
}

static constexpr u64 MaxBlobSize = 32_MB;

template <typename T>
static bool ResizeBlob(std::vector<T>& data, u64 size) {
    if (!size || size > MaxBlobSize || size % sizeof(T)) {
        return false;
    }
    data.resize(size / sizeof(T));
    return true;
}

template <typename T>
static void ReadFile(const fs::path& path, std::vector<T>& data) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec))) {
        return;
    }
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || !ResizeBlob(data, file.tellg())) {
        return;
    }
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()), data.size() * sizeof(T))) {
        data.clear();
    }
}

template <typename T>
static void ReadEntry(mz_zip_archive& reader, const mz_zip_archive_file_stat& stat,
                      std::vector<T>& data) {
    if (ResizeBlob(data, stat.m_uncomp_size) &&
        !mz_zip_reader_extract_to_mem(&reader, stat.m_file_index, data.data(), stat.m_uncomp_size,
                                      0)) {
        data.clear();
    }
}

struct DataBase::Session {
    fs::path path;
    bool archived{};
    mz_zip_archive reader{};
    mz_zip_archive writer{};
    fs::path temp;
    bool failed{};
    std::unordered_set<std::string> replaced;
    std::mutex queue_mutex;
    std::condition_variable_any cv;
    std::queue<std::function<void()>> pending;
    std::jthread worker;

    ~Session() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }

        // Keep the last good archive intact until the updated one is complete.
        if (writer.m_pState) {
            for (mz_uint i = 0; !failed && i < reader.m_total_files; ++i) {
                mz_zip_archive_file_stat stat{};
                if (!mz_zip_reader_file_stat(&reader, i, &stat) ||
                    (!replaced.contains(stat.m_filename) &&
                     !mz_zip_writer_add_from_zip_reader(&writer, &reader, i))) {
                    failed = true;
                }
            }
            if (!failed && !mz_zip_writer_finalize_archive(&writer)) {
                failed = true;
            }
            if (!mz_zip_writer_end(&writer)) {
                failed = true;
            }
        }
        if (reader.m_pState) {
            mz_zip_reader_end(&reader);
        }
        if (!temp.empty()) {
            CommitFile(temp, path, !failed);
        }
    }

    void ProcessIO(std::stop_token stop) {
        Common::SetCurrentThreadName("shadPS4:PipelineCacheIO");
        for (;;) {
            std::unique_lock lock{queue_mutex};
            Common::CondvarWait(cv, lock, stop, [&] { return !pending.empty(); });
            if (pending.empty()) {
                return;
            }
            auto request = std::move(pending.front());
            pending.pop();
            lock.unlock();
            request();
        }
    }

    void Write(const std::string& name, const void* data, size_t size) {
        if (!archived) {
            const auto target = path / name;
            const auto staged = TemporaryPath(target);
            std::ofstream file(staged, std::ios::binary);
            file.write(static_cast<const char*>(data), size);
            file.close();
            CommitFile(staged, target, file.good());
            return;
        }
        if (failed) {
            return;
        }
        if (temp.empty()) {
            temp = TemporaryPath(path);
            if (!mz_zip_writer_init_file_v2(&writer, temp.string().c_str(), 0,
                                            MZ_ZIP_FLAG_WRITE_ZIP64)) {
                failed = true;
                return;
            }
        }
        if (replaced.insert(name).second &&
            !mz_zip_writer_add_mem(&writer, name.c_str(), data, size, MZ_BEST_COMPRESSION)) {
            failed = true;
        }
    }

    template <typename T>
    bool Queue(BlobType type, const std::string& name, std::vector<T>&& data) {
        if (!worker.joinable() || data.empty() || data.size() > MaxBlobSize / sizeof(T)) {
            return false;
        }
        {
            std::scoped_lock lock{queue_mutex};
            pending.emplace(
                [this, file = name + GetBlobFileExtension(type), data = std::move(data)] {
                    Write(file, data.data(), data.size() * sizeof(T));
                });
        }
        cv.notify_one();
        return true;
    }

    template <typename T>
    void Read(BlobType type, const std::string& name, std::vector<T>& data) {
        const auto file = name + GetBlobFileExtension(type);
        if (!archived) {
            ReadFile(path / file, data);
        } else if (reader.m_pState) {
            mz_uint32 index{};
            mz_zip_archive_file_stat stat{};
            if (mz_zip_reader_locate_file_v2(&reader, file.c_str(), nullptr, 0, &index) &&
                mz_zip_reader_file_stat(&reader, index, &stat)) {
                ReadEntry(reader, stat, data);
            }
        }
    }
};

DataBase& DataBase::Instance() {
    static DataBase database;
    return database;
}

void DataBase::Open() {
    std::scoped_lock lock{mutex};
    const auto path = TitleCachePath();
    if (session || path.empty()) {
        return;
    }
    auto next = std::make_unique<Session>();
    next->path = path;
    next->archived = EmulatorSettings.IsPipelineCacheArchived();
    std::error_code ec;
    if (next->archived) {
        next->path += ".zip";
        if (fs::is_regular_file(fs::symlink_status(next->path, ec)) &&
            !mz_zip_reader_init_file(&next->reader, next->path.string().c_str(), 0)) {
            LOG_WARNING(Render, "Cannot open pipeline archive, creating a new cache");
        }
    } else {
        fs::create_directories(path, ec);
        if (ec || !fs::is_directory(fs::symlink_status(path, ec))) {
            LOG_WARNING(Render, "Cannot open pipeline cache directory {}", path.string());
            return;
        }
    }
    session = std::move(next);
}

bool DataBase::IsOpened() const {
    std::scoped_lock lock{mutex};
    return session != nullptr;
}

void DataBase::Close() {
    std::scoped_lock lock{mutex};
    session.reset();
}

void DataBase::Reset() {
    std::scoped_lock lock{mutex};
    if (!session) {
        return;
    }
    const auto path = session->path;
    const bool archived = session->archived;
    Close();
    std::error_code ec;
    if (archived) {
        fs::remove(path, ec);
    } else {
        fs::directory_iterator it(path, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
            const auto ext = it->path().extension();
            if ((ext == ".meta" || ext == ".spv" || ext == ".key" ||
                 it->path().filename() == "profile.bin") &&
                it->is_regular_file(ec)) {
                fs::remove(it->path(), ec);
                if (ec) {
                    break;
                }
            }
        }
    }
    if (ec) {
        LOG_WARNING(Render, "Failed to reset cache {}: {}", path.string(), ec.message());
        return;
    }
    Open();
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    std::scoped_lock lock{mutex};
    return session && session->Queue(type, name, std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    std::scoped_lock lock{mutex};
    return session && session->Queue(type, name, std::move(data));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    std::scoped_lock lock{mutex};
    data.clear();
    if (session) {
        session->Read(type, name, data);
    }
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    std::scoped_lock lock{mutex};
    data.clear();
    if (session) {
        session->Read(type, name, data);
    }
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func) {
    std::scoped_lock lock{mutex};
    if (!session) {
        return;
    }
    const auto ext = GetBlobFileExtension(type);
    if (session->archived) {
        auto& reader = session->reader;
        for (mz_uint i = 0; i < reader.m_total_files; ++i) {
            mz_zip_archive_file_stat stat{};
            if (mz_zip_reader_file_stat(&reader, i, &stat) &&
                std::string_view{stat.m_filename}.ends_with(ext)) {
                std::vector<u8> data;
                ReadEntry(reader, stat, data);
                if (!data.empty()) {
                    func(std::move(data));
                }
            }
        }
    } else {
        std::error_code ec;
        fs::directory_iterator it(session->path, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
            if (it->path().extension() == ext) {
                std::vector<u8> data;
                ReadFile(it->path(), data);
                if (!data.empty()) {
                    func(std::move(data));
                }
            }
        }
    }
}

void DataBase::FinishPreload() {
    std::scoped_lock lock{mutex};
    if (session && !session->worker.joinable()) {
        session->worker =
            std::jthread{[s = session.get()](std::stop_token stop) { s->ProcessIO(stop); }};
    }
}

} // namespace Storage
