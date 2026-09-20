// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "repository_write_lock.h"

#include "linglong/utils/filelock.h"

#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace linglong::repo {
namespace {
std::mutex registryMutex;
pid_t registryPid = ::getpid();
std::map<std::filesystem::path, std::weak_ptr<std::mutex>> registry;

std::shared_ptr<std::mutex> mutexFor(const std::filesystem::path &root)
{
    std::lock_guard<std::mutex> guard(registryMutex);
    if (registryPid != ::getpid()) {
        registry.clear();
        registryPid = ::getpid();
    }
    for (auto it = registry.begin(); it != registry.end();) {
        if (it->second.expired()) {
            it = registry.erase(it);
        } else {
            ++it;
        }
    }
    auto &entry = registry[root];
    auto mutex = entry.lock();
    if (!mutex) {
        mutex = std::make_shared<std::mutex>();
        entry = mutex;
    }
    return mutex;
}
} // namespace

struct RepositoryWriteLock::Impl
{
    explicit Impl(std::filesystem::path root)
        : root(std::move(root))
        , mutex(mutexFor(this->root))
        , guard(*mutex)
    {
    }

    std::filesystem::path root;
    std::shared_ptr<std::mutex> mutex;
    std::unique_lock<std::mutex> guard;
    // Release the file lock before allowing the next thread to acquire the mutex.
    std::optional<utils::filelock::FileLock> file;
    std::thread::id thread{ std::this_thread::get_id() };
    pid_t pid{ ::getpid() };
};

RepositoryWriteLock::RepositoryWriteLock(const std::filesystem::path &root)
{
    std::error_code ec;
    auto canonicalRoot = std::filesystem::canonical(root, ec);
    if (ec) {
        return;
    }
    impl = std::make_unique<Impl>(std::move(canonicalRoot));
    auto file = utils::filelock::FileLock::create(impl->root / ".database.lock",
                                                  utils::filelock::LockType::Write);
    if (!file) {
        return;
    }
    auto locked = file->lock(utils::filelock::LockType::Write);
    if (!locked) {
        return;
    }
    impl->file.emplace(std::move(*file));
}

RepositoryWriteLock::~RepositoryWriteLock() = default;

RepositoryWriteLock::operator bool() const noexcept
{
    return impl && impl->pid == ::getpid() && impl->thread == std::this_thread::get_id()
      && impl->file && impl->file->isLocked();
}

bool RepositoryWriteLock::owns(const std::filesystem::path &root) const noexcept
{
    if (!*this) {
        return false;
    }
    std::error_code ec;
    const auto canonicalRoot = std::filesystem::canonical(root, ec);
    return !ec && canonicalRoot == impl->root;
}

} // namespace linglong::repo
