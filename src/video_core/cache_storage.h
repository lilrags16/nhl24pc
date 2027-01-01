// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "common/types.h"

namespace Storage {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

std::filesystem::path TitleCachePath();

class DataBase {
public:
    static DataBase& Instance();

    void Open();
    void Close();
    void Reset();
    [[nodiscard]] bool IsOpened() const;
    void FinishPreload();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);

private:
    struct Session;
    DataBase() = default;

    // During preload each pipeline key can trigger nested shader reads.
    mutable std::recursive_mutex mutex;
    std::unique_ptr<Session> session;
};

} // namespace Storage
