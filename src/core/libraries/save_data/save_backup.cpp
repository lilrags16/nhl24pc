// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <vector>

#include <magic_enum/magic_enum.hpp>

#include "save_backup.h"
#include "save_instance.h"

#include "common/io_file.h"
#include "common/logging/formatter.h"
#include "common/logging/log.h"
#include "common/polyfill_thread.h"
#include "common/scope_exit.h"
#include "common/thread.h"

namespace fs = std::filesystem;

namespace Libraries::SaveData::Backup {

constexpr std::string_view backup_dir = "sce_backup";
constexpr std::string_view backup_dir_tmp = "sce_backup_tmp";
constexpr std::string_view backup_dir_old = "sce_backup_old";
constexpr std::string_view restore_dir = "sce_shadps4_restore";

static std::mutex g_backup_running_mutex;
static std::mutex g_memory_update_mutex;
static std::mutex g_backup_queue_mutex;
static std::condition_variable g_backup_cv;
static std::deque<BackupRequest> g_backup_queue;
static std::deque<BackupRequest> g_result_queue;
static std::atomic_int g_backup_progress = 0;
static WorkerStatus g_backup_status = WorkerStatus::NotStarted;
static std::mutex g_thread_mutex;
static std::jthread g_backup_thread;

static void CopyFileChecked(const fs::path& from, const fs::path& to) {
    const auto size = fs::file_size(from);
    const auto modified = fs::last_write_time(from);
    Common::FS::IOFile src{from, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile,
                           Common::FS::FileShareFlag::ShareReadWrite};
    Common::FS::IOFile dst{to, Common::FS::FileAccessMode::Create, Common::FS::FileType::BinaryFile,
                           Common::FS::FileShareFlag::ShareReadWrite};
    if (!src.IsOpen() || !dst.IsOpen()) {
        throw fs::filesystem_error("Failed to open save file", from, to,
                                   std::make_error_code(std::errc::io_error));
    }
    // IOFile::ReadRaw and WriteRaw assert on I/O errors that must leave the old backup usable.
    std::array<char, 64 * 1024> buffer;
    for (auto remaining = size; remaining > 0;) {
        const auto count = std::min<std::uintmax_t>(remaining, buffer.size());
        if (std::fread(buffer.data(), 1, count, src.file) != count ||
            std::fwrite(buffer.data(), 1, count, dst.file) != count) {
            throw fs::filesystem_error("Incomplete save file copy", from, to,
                                       std::make_error_code(std::errc::io_error));
        }
        remaining -= count;
    }
    if (!dst.Commit() || fs::file_size(to) != size || fs::file_size(from) != size ||
        fs::last_write_time(from) != modified) {
        throw fs::filesystem_error("Save file copy verification failed", from, to,
                                   std::make_error_code(std::errc::io_error));
    }
}

static bool IsValidMetadata(const fs::path& path) {
    PSF sfo;
    return sfo.Open(path) && !sfo.GetEntries().empty();
}

static void CopySave(const fs::path& from, const fs::path& to, bool backing_up) {
    if (!fs::is_directory(fs::symlink_status(from)) || !fs::create_directory(to)) {
        throw fs::filesystem_error("Invalid save directory", from, to,
                                   std::make_error_code(std::errc::invalid_argument));
    }
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(from), end; it != end; ++it) {
        const auto path = it->path().lexically_relative(from);
        if (it.depth() == 0 &&
            (path == backup_dir || path == backup_dir_tmp || path == backup_dir_old)) {
            if (!backing_up) {
                throw fs::filesystem_error("Nested backup", it->path(),
                                           std::make_error_code(std::errc::invalid_argument));
            }
            it.disable_recursion_pending();
            continue;
        }
        const auto status = it->symlink_status();
        if (fs::is_directory(status)) {
            fs::create_directory(to / path);
        } else if (fs::is_regular_file(status)) {
            files.push_back(path);
        } else {
            throw fs::filesystem_error("Unsupported save entry", it->path(),
                                       std::make_error_code(std::errc::invalid_argument));
        }
    }
    for (size_t i = 0; i < files.size(); ++i) {
        CopyFileChecked(from / files[i], to / files[i]);
        if (backing_up) {
            g_backup_progress = (i + 1) * 99 / files.size();
        }
    }

    const auto sfo_path = SaveInstance::GetParamSFOPath(to);
    if (!IsValidMetadata(sfo_path) || fs::exists(to / "sce_sys" / "corrupted")) {
        throw fs::filesystem_error("Invalid save metadata", sfo_path,
                                   std::make_error_code(std::errc::invalid_argument));
    }
}

static void RemoveTemporary(const fs::path& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
    if (ec) {
        LOG_WARNING(Lib_SaveData, "Failed to remove {}: {}", fmt::UTF(path.u8string()),
                    ec.message());
    }
}

static void Promote(const fs::path& staged, const fs::path& current, const fs::path& previous) {
    if (!fs::exists(current)) {
        fs::rename(staged, current);
        return;
    }

    fs::rename(current, previous);
    try {
        fs::rename(staged, current);
    } catch (...) {
        fs::rename(previous, current);
        throw;
    }
    RemoveTemporary(previous);
}

static void BackupSave(const fs::path& save_path) {
    const std::scoped_lock lock{g_memory_update_mutex, g_backup_running_mutex};
    const auto current = save_path / backup_dir;
    const auto staged = save_path / backup_dir_tmp;
    const auto previous = save_path / backup_dir_old;

    if (!fs::is_directory(fs::symlink_status(save_path))) {
        throw fs::filesystem_error("Missing save directory", save_path,
                                   std::make_error_code(std::errc::no_such_file_or_directory));
    }
    if (!fs::exists(current) && fs::exists(previous)) {
        fs::rename(previous, current);
    }
    fs::remove_all(staged);
    SCOPE_EXIT {
        RemoveTemporary(staged);
    };
    CopySave(save_path, staged, true);
    fs::remove_all(previous);
    Promote(staged, current, previous);
}

static void BackupThreadBody(std::stop_token stop) {
    Common::SetCurrentThreadName("shadPS4:SaveData:BackupThread");
    const auto request_stop = [] {
        std::scoped_lock lk{g_backup_queue_mutex};
        g_backup_status = WorkerStatus::Stopping;
        g_backup_cv.notify_one();
    };
    std::stop_callback stopping{stop, request_stop};
    std::unique_lock lk{g_backup_queue_mutex};
    for (;;) {
        g_backup_cv.wait(lk, [] {
            return !g_backup_queue.empty() || g_backup_status == WorkerStatus::Stopping;
        });
        if (g_backup_queue.empty()) {
            break;
        }
        if (g_backup_status != WorkerStatus::Stopping) {
            g_backup_status = WorkerStatus::Running;
        }
        auto req = g_backup_queue.front();
        lk.unlock();

        g_backup_progress = 0;
        try {
            BackupSave(req.save_path);
            g_backup_progress = 100;
        } catch (const std::exception& err) {
            LOG_ERROR(Lib_SaveData, "Failed to back up {}: {}", fmt::UTF(req.save_path.u8string()),
                      err.what());
            req.failed = true;
            g_backup_progress = 0;
        }

        lk.lock();
        g_backup_queue.pop_front();
        if (req.origin != OrbisSaveDataEventType::__DO_NOT_SAVE) {
            g_result_queue.push_back(std::move(req));
            if (g_result_queue.size() > 20) {
                g_result_queue.pop_front();
            }
        }
        if (g_backup_status != WorkerStatus::Stopping) {
            g_backup_status = WorkerStatus::Waiting;
            g_backup_cv.wait_for(lk, std::chrono::seconds(5),
                                 [] { return g_backup_status == WorkerStatus::Stopping; });
        }
    }
    g_backup_status = WorkerStatus::NotStarted;
}

void StartThread() {
    std::scoped_lock thread_lock{g_thread_mutex};
    if (g_backup_thread.joinable()) {
        return;
    }
    std::scoped_lock lk{g_backup_queue_mutex};
    g_result_queue.clear();
    g_backup_progress = 0;
    g_backup_thread = std::jthread{BackupThreadBody};
    g_backup_status = WorkerStatus::Waiting;
}

void StopThread() {
    std::scoped_lock thread_lock{g_thread_mutex};
    if (g_backup_thread.joinable()) {
        g_backup_thread.request_stop();
        g_backup_thread.join();
    }
}

bool NewRequest(Libraries::UserService::OrbisUserServiceUserId user_id, std::string_view title_id,
                std::string_view dir_name, OrbisSaveDataEventType origin) {
    if (dir_name.empty() || dir_name == "." || dir_name == ".." || dir_name == restore_dir ||
        fs::path(dir_name).has_parent_path()) {
        return false;
    }
    auto save_path = SaveInstance::MakeDirSavePath(user_id, title_id, dir_name);
    std::scoped_lock lk{g_backup_queue_mutex};
    if (g_backup_status != WorkerStatus::Waiting && g_backup_status != WorkerStatus::Running) {
        LOG_ERROR(Lib_SaveData, "Called backup while status is {}. Backup request to {} ignored",
                  magic_enum::enum_name(g_backup_status), fmt::UTF(save_path.u8string()));
        return false;
    }
    for (auto& pending : g_backup_queue) {
        if (pending.save_path != save_path) {
            continue;
        }
        // A write that completed after the active copy needs another snapshot.
        if (g_backup_status == WorkerStatus::Running && &pending == &g_backup_queue.front()) {
            if (origin == OrbisSaveDataEventType::BACKUP) {
                return false;
            }
            continue;
        }
        if (pending.origin == OrbisSaveDataEventType::__DO_NOT_SAVE) {
            pending.origin = origin;
            return true;
        }
        return origin == OrbisSaveDataEventType::__DO_NOT_SAVE;
    }
    g_backup_queue.push_back(BackupRequest{
        .user_id = user_id,
        .title_id = std::string{title_id},
        .dir_name = std::string{dir_name},
        .origin = origin,
        .save_path = std::move(save_path),
    });
    g_backup_cv.notify_one();
    return true;
}

bool RecoverRestores(const fs::path& title_path) {
    const auto workspace = title_path / restore_dir;
    try {
        if (!fs::exists(workspace)) {
            return true;
        }
        const auto lock = LockForWrite();
        if (!fs::exists(workspace)) {
            return true;
        }
        if (!fs::is_directory(fs::symlink_status(workspace))) {
            return false;
        }
        for (const auto& slot : fs::directory_iterator(workspace)) {
            if (!fs::is_directory(slot.symlink_status())) {
                continue;
            }
            const auto current = title_path / slot.path().filename();
            const auto previous = slot.path() / "previous";
            const auto staged = slot.path() / "staged";
            if (fs::is_directory(fs::symlink_status(previous))) {
                if (!fs::exists(current)) {
                    fs::rename(previous, current);
                } else if (fs::is_directory(fs::symlink_status(current)) &&
                           fs::is_directory(fs::symlink_status(current / backup_dir)) &&
                           IsValidMetadata(SaveInstance::GetParamSFOPath(current))) {
                    RemoveTemporary(previous);
                } else {
                    return false;
                }
            }
            RemoveTemporary(staged);
            std::error_code ec;
            fs::remove(slot.path(), ec);
        }
        std::error_code ec;
        fs::remove(workspace, ec);
        return true;
    } catch (const fs::filesystem_error& err) {
        LOG_ERROR(Lib_SaveData, "Failed to recover interrupted restore: {}", err.what());
        return false;
    }
}

bool Restore(const fs::path& save_path) {
    LOG_INFO(Lib_SaveData, "Restoring backup for {}", fmt::UTF(save_path.u8string()));
    const auto name = save_path.filename();
    if (name.empty() || name == "." || name == ".." || name == restore_dir ||
        !RecoverRestores(save_path.parent_path())) {
        return false;
    }
    const auto lock = LockForWrite();
    try {
        const auto backup = MakeBackupPath(save_path);
        if (!fs::is_directory(fs::symlink_status(save_path)) || !fs::exists(backup)) {
            return false;
        }
        const auto workspace = save_path.parent_path() / restore_dir;
        const auto slot = workspace / name;
        const auto staged = slot / "staged";
        const auto previous = slot / "previous";
        fs::create_directory(workspace);
        if (!fs::is_directory(fs::symlink_status(workspace)) || !fs::create_directory(slot)) {
            return false;
        }
        SCOPE_EXIT {
            RemoveTemporary(staged);
            std::error_code ec;
            fs::remove(slot, ec);
            fs::remove(workspace, ec);
        };
        CopySave(backup, staged, false);
        CopySave(backup, staged / backup_dir, false);
        Promote(staged, save_path, previous);
        return true;
    } catch (const std::exception& err) {
        LOG_ERROR(Lib_SaveData, "Failed to restore {}: {}", fmt::UTF(save_path.u8string()),
                  err.what());
        return false;
    }
}

std::unique_lock<std::mutex> LockForWrite() {
    return std::unique_lock{g_backup_running_mutex};
}

std::unique_lock<std::mutex> LockForMemoryUpdate() {
    return std::unique_lock{g_memory_update_mutex};
}

WorkerStatus GetWorkerStatus() {
    std::scoped_lock lk{g_backup_queue_mutex};
    return g_backup_status;
}

bool IsBackupExecutingFor(const fs::path& save_path) {
    std::scoped_lock lk{g_backup_queue_mutex};
    return std::ranges::find(g_backup_queue, save_path, &BackupRequest::save_path) !=
           g_backup_queue.end();
}

fs::path MakeBackupPath(const fs::path& save_path) {
    const auto current = save_path / backup_dir;
    const auto previous = save_path / backup_dir_old;
    std::error_code ec;
    if (!fs::exists(current, ec) && !ec && fs::is_directory(fs::symlink_status(previous, ec))) {
        return previous;
    }
    return current;
}

std::optional<BackupRequest> PopLastEvent() {
    std::scoped_lock lk{g_backup_queue_mutex};
    if (g_result_queue.empty()) {
        return std::nullopt;
    }
    auto req = std::move(g_result_queue.front());
    g_result_queue.pop_front();
    return req;
}

float GetProgress() {
    return static_cast<float>(g_backup_progress) / 100.0f;
}

void ClearProgress() {
    g_backup_progress = 0;
}

} // namespace Libraries::SaveData::Backup
