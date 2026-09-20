// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>

namespace linglong::repo {

// Thread-bound, non-recursive write lock for one repository.
// Internal operations must reuse the caller's lock instead of acquiring another one.
class RepositoryWriteLock
{
public:
    explicit RepositoryWriteLock(const std::filesystem::path &root);
    ~RepositoryWriteLock();
    RepositoryWriteLock(const RepositoryWriteLock &) = delete;
    RepositoryWriteLock &operator=(const RepositoryWriteLock &) = delete;

    explicit operator bool() const noexcept;
    [[nodiscard]] bool owns(const std::filesystem::path &root) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace linglong::repo
