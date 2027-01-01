// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "save_memory.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <fmt/format.h>

#include "boost/icl/concept/interval.hpp"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scope_exit.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/file_sys/fs.h"
#include "core/libraries/system/msgdialog_ui.h"
#include "save_instance.h"

using Common::FS::IOFile;
namespace fs = std::filesystem;

constexpr std::string_view sce_sys = "sce_sys"; // system folder inside save
constexpr std::string_view StandardDirnameSaveDataMemory = "sce_sdmemory";
constexpr std::string_view FilenameSaveDataMemory = "memory.dat";
constexpr std::string_view IconName = "icon0.png";
constexpr std::string_view CorruptFileName = "corrupted";

namespace Libraries::SaveData::SaveMemory {

static Core::FileSys::MntPoints* g_mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();

struct SlotData {
    OrbisUserServiceUserId user_id{};
    std::string game_serial;
    std::filesystem::path folder_path;
    PSF sfo;
    std::vector<u8> memory_cache;
    size_t memory_cache_size{};
};

static std::mutex g_slot_mtx;
static std::unordered_map<u32, SlotData> g_attached_slots;

static bool LoadMemory(SlotData& data) {
    if (!data.memory_cache.empty()) {
        return true;
    }
    const auto lock = Backup::LockForWrite();
    const auto memory_path = data.folder_path / FilenameSaveDataMemory;
    std::error_code ec;
    const auto size = fs::file_size(memory_path, ec);
    if (ec == std::errc::no_such_file_or_directory) {
        data.memory_cache.resize(data.memory_cache_size);
        return true;
    }
    if (ec || size > data.memory_cache.max_size()) {
        return false;
    }
    IOFile f{memory_path, Common::FS::FileAccessMode::Read};
    if (!f.IsOpen()) {
        return false;
    }
    data.memory_cache.resize(std::max<size_t>(data.memory_cache_size, size));
    if (size && std::fread(data.memory_cache.data(), 1, size, f.file) != size) {
        data.memory_cache.clear();
        return false;
    }
    return true;
}

static void ReplaceFile(const fs::path& path, std::span<const u8> bytes) {
    auto temp_path = path;
    temp_path += ".tmp";
    fs::create_directories(path.parent_path());
    fs::remove(temp_path);
    SCOPE_EXIT {
        std::error_code ec;
        fs::remove(temp_path, ec);
    };
    IOFile f{temp_path, Common::FS::FileAccessMode::Create};
    if (!f.IsOpen() ||
        (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), f.file) != bytes.size()) ||
        !f.Commit() || fs::file_size(temp_path) != bytes.size()) {
        throw fs::filesystem_error("Failed to write save file", temp_path,
                                   std::error_code{errno ? errno : EIO, std::generic_category()});
    }
    f.Close();
    fs::rename(temp_path, path);
}

static bool PersistMemory(SlotData& data) {
    const auto memory_path = data.folder_path / FilenameSaveDataMemory;
    std::string err_msg;
    for (int attempt = 0; attempt < 10; ++attempt) {
        try {
            const auto backup_lck = Backup::LockForWrite();
            ReplaceFile(memory_path, data.memory_cache);
            return true;
        } catch (const fs::filesystem_error& e) {
            err_msg = e.what();
            if (e.code() != std::errc::permission_denied || attempt == 9) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    const MsgDialog::MsgDialogState dialog{MsgDialog::MsgDialogState::UserState{
        .type = MsgDialog::ButtonType::OK,
        .msg = "Failed to persist save memory:\n" + err_msg + "\nat " +
               Common::FS::PathToUTF8String(memory_path),
    }};
    MsgDialog::ShowMsgDialog(dialog);
    return false;
}

bool PersistMemory(u32 slot_id) {
    std::lock_guard lk{g_slot_mtx};
    auto& data = g_attached_slots.at(slot_id);
    return LoadMemory(data) && PersistMemory(data);
}

std::string GetSaveDir(u32 slot_id) {
    std::string dir(StandardDirnameSaveDataMemory);
    if (slot_id > 0) {
        dir += std::to_string(slot_id);
    }
    return dir;
}

std::filesystem::path GetSavePath(Libraries::UserService::OrbisUserServiceUserId user_id,
                                  u32 slot_id, std::string_view game_serial) {
    std::string dir(StandardDirnameSaveDataMemory);
    if (slot_id > 0) {
        dir += std::to_string(slot_id);
    }
    return SaveInstance::MakeDirSavePath(user_id, game_serial, dir);
}

static bool NeedsMemoryRestore(const fs::path& memory, const fs::path& backup, size_t size,
                               size_t requested) {
    if ((size && size >= requested) || !fs::is_regular_file(fs::symlink_status(backup))) {
        return false;
    }
    const auto backup_size = fs::file_size(backup);
    if (!size) {
        return backup_size > 0;
    }
    // Older versions wrote short files on partial updates. Preserve any differing live data.
    if (backup_size != requested) {
        return false;
    }
    IOFile live{memory, Common::FS::FileAccessMode::Read};
    IOFile saved{backup, Common::FS::FileAccessMode::Read};
    if (!live.IsOpen() || !saved.IsOpen()) {
        return false;
    }
    std::array<u8, 4096> a, b;
    while (size) {
        const auto count = std::min(size, a.size());
        if (std::fread(a.data(), 1, count, live.file) != count ||
            std::fread(b.data(), 1, count, saved.file) != count ||
            std::memcmp(a.data(), b.data(), count) != 0) {
            return false;
        }
        size -= count;
    }
    return true;
}

size_t SetupSaveMemory(Libraries::UserService::OrbisUserServiceUserId user_id, u32 slot_id,
                       std::string_view game_serial, size_t memory_size) {
    std::lock_guard lck{g_slot_mtx};

    const auto save_dir = GetSavePath(user_id, slot_id, game_serial);

    g_attached_slots.erase(slot_id);
    SlotData data{
        .user_id = user_id,
        .game_serial = std::string{game_serial},
        .folder_path = save_dir,
        .sfo = {},
        .memory_cache = {},
        .memory_cache_size = memory_size,
    };

    SaveInstance::SetupDefaultParamSFO(data.sfo, GetSaveDir(slot_id), std::string{game_serial});

    const auto param_sfo_path = SaveInstance::GetParamSFOPath(save_dir);
    const auto backup = Backup::MakeBackupPath(save_dir);
    const auto memory = save_dir / FilenameSaveDataMemory;
    size_t size = fs::exists(memory) ? fs::file_size(memory) : 0;
    if (!fs::exists(param_sfo_path) && !fs::is_directory(backup)) {
        if (size) {
            const auto lock = Backup::LockForWrite();
            fs::create_directories(param_sfo_path.parent_path());
            if (!data.sfo.Encode(param_sfo_path)) {
                throw fs::filesystem_error("Could not rebuild save memory metadata", save_dir,
                                           std::make_error_code(std::errc::io_error));
            }
        }
    } else {
        const auto saved = backup / FilenameSaveDataMemory;
        if (!data.sfo.Open(param_sfo_path) || data.sfo.GetEntries().empty() ||
            fs::exists(save_dir / CorruptFileName) ||
            NeedsMemoryRestore(memory, saved, size, memory_size)) {
            if ((size && (!fs::is_regular_file(saved) || !fs::file_size(saved))) ||
                !Backup::Restore(save_dir) || !data.sfo.Open(param_sfo_path)) {
                throw fs::filesystem_error("Could not restore save memory", save_dir,
                                           std::make_error_code(std::errc::io_error));
            }
            size = fs::exists(memory) ? fs::file_size(memory) : 0;
        }
    }
    g_attached_slots.emplace(slot_id, std::move(data));
    return size;
}

void SetIcon(u32 slot_id, void* buf, size_t buf_size) {
    std::lock_guard lck{g_slot_mtx};
    const auto backup_lck = Backup::LockForWrite();
    const auto& data = g_attached_slots[slot_id];
    const auto icon_path = data.folder_path / sce_sys / IconName;
    if (buf) {
        ReplaceFile(icon_path, {static_cast<const u8*>(buf), buf_size});
    } else if (auto bytes = g_mnt->ReadFile("/app0/sce_sys/save_data.png")) {
        ReplaceFile(icon_path, *bytes);
    } else {
        fs::remove(icon_path);
    }
}

bool IsSaveMemoryInitialized(u32 slot_id) {
    std::lock_guard lck{g_slot_mtx};
    return g_attached_slots.contains(slot_id);
}

PSF& GetParamSFO(u32 slot_id) {
    std::lock_guard lck{g_slot_mtx};
    auto& data = g_attached_slots[slot_id];
    return data.sfo;
}

std::vector<u8> GetIcon(u32 slot_id) {
    std::lock_guard lck{g_slot_mtx};
    auto& data = g_attached_slots[slot_id];
    const auto icon_path = data.folder_path / sce_sys / "icon0.png";
    IOFile f{icon_path, Common::FS::FileAccessMode::Read};
    if (!f.IsOpen()) {
        return {};
    }
    const u64 size = f.GetSize();
    std::vector<u8> ret;
    ret.resize(size);
    f.ReadSpan(std::span{ret});
    return ret;
}

void SaveSFO(u32 slot_id) {
    std::lock_guard lck{g_slot_mtx};
    const auto backup_lck = Backup::LockForWrite();
    const auto& data = g_attached_slots[slot_id];
    const auto sfo_path = SaveInstance::GetParamSFOPath(data.folder_path);
    fs::create_directories(sfo_path.parent_path());
    const bool ok = data.sfo.Encode(sfo_path);
    if (!ok) {
        LOG_ERROR(Lib_SaveData, "Failed to encode param.sfo");
        throw std::filesystem::filesystem_error("Failed to write param.sfo", sfo_path,
                                                std::make_error_code(std::errc::permission_denied));
    }
}

bool ReadMemory(u32 slot_id, void* buf, size_t buf_size, int64_t offset) {
    std::lock_guard lk{g_slot_mtx};
    auto& data = g_attached_slots.at(slot_id);
    if (offset < 0 || (!buf && buf_size) || !LoadMemory(data)) {
        return false;
    }
    const auto& memory = data.memory_cache;
    if (static_cast<size_t>(offset) > memory.size()) {
        return false;
    }
    const auto count = std::min(buf_size, memory.size() - offset);
    if (count) {
        std::memcpy(buf, memory.data() + offset, count);
    }
    return true;
}

bool WriteMemory(u32 slot_id, void* buf, size_t buf_size, int64_t offset) {
    std::lock_guard lk{g_slot_mtx};
    auto& data = g_attached_slots.at(slot_id);
    auto& memory = data.memory_cache;
    if (offset < 0 || (!buf && buf_size) || static_cast<size_t>(offset) > memory.max_size() ||
        buf_size > memory.max_size() - offset || !LoadMemory(data)) {
        return false;
    }
    if (offset + buf_size > memory.size()) {
        memory.resize(offset + buf_size);
    }
    if (buf_size) {
        std::memcpy(memory.data() + offset, buf, buf_size);
    }
    if (!PersistMemory(data)) {
        memory.clear();
        return false;
    }
    return true;
}

void QueueBackup(u32 slot_id) {
    std::lock_guard lk{g_slot_mtx};
    const auto& data = g_attached_slots.at(slot_id);
    Backup::NewRequest(data.user_id, data.game_serial, GetSaveDir(slot_id),
                       Backup::OrbisSaveDataEventType::__DO_NOT_SAVE);
}

} // namespace Libraries::SaveData::SaveMemory
