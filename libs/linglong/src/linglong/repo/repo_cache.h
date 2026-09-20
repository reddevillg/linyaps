/*
 * SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/api/types/v1/RepositoryCache.hpp"
#include "linglong/api/types/v1/RepositoryCacheMergedItem.hpp"
#include "linglong/api/types/v1/RepositoryLayerState.hpp"
#include "linglong/package/architecture.h"
#include "linglong/utils/error/error.h"

#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <sstream>

namespace linglong::repo {

using LayerState = api::types::v1::RepositoryLayerState;
using LayerItem = api::types::v1::RepositoryCacheLayersItem;
using LayerView = std::vector<LayerItem>;

bool isReady(const LayerItem &item) noexcept;
bool needsCheckout(const LayerItem &item) noexcept;
bool needsMerge(const LayerItem &item) noexcept;
bool sameLayer(const LayerItem &a, const LayerItem &b) noexcept;

struct repoCacheQuery
{
    std::optional<std::string> id;
    std::optional<std::string> repo; // not used currently
    std::optional<std::string> channel;
    std::optional<std::string> version; // could be fuzzy version
    std::optional<std::string> module;
    std::optional<bool> deleted;
    std::optional<std::string> architecture;
    std::optional<LayerState> state;

    auto arch() const
    {
        return architecture.value_or(package::Architecture::currentCPUArchitecture().toString());
    }

    [[nodiscard]] std::string to_string() const noexcept
    {
        std::stringstream ss;
        ss << repo.value_or("undefined") << ":" << channel.value_or("undefined") << "/"
           << id.value_or("undefined") << "/" << version.value_or("undefined") << "/" << arch()
           << "/" << module.value_or("undefined");
        return ss.str();
    }
};

// Thread-safe within one instance. Callers must serialize writes across instances/processes
// and reload after acquiring their external lock before modifying an existing cache.
// Mutations affect memory only. Call commit() explicitly to persist pending changes.
// load() discards pending changes; a failed commit keeps them available for retry.
class RepoCache
{
public:
    RepoCache(std::filesystem::path cacheFile);
    RepoCache(const RepoCache &) = delete;
    RepoCache &operator=(const RepoCache &) = delete;
    RepoCache(RepoCache &&other) = delete;
    RepoCache &operator=(RepoCache &&other) = delete;
    ~RepoCache() = default;

    static utils::error::Result<api::types::v1::RepoConfigV2>
    loadConfig(const std::filesystem::path &cacheFile);
    utils::error::Result<void> load();
    // Load the cache, converting legacy formats in memory. Return whether it was converted.
    // Requires the repository write lock. Never rewrites an unsupported format.
    utils::error::Result<bool> migrate();
    // Persist pending changes and the replacement directory entry before returning success.
    // A failed directory sync may leave the new snapshot visible; pending changes remain retryable.
    // No disk write is needed when there are no pending changes.
    utils::error::Result<void> commit();
    utils::error::Result<void> updateConfig(const api::types::v1::RepoConfigV2 &config);
    utils::error::Result<void>
    initialize(const api::types::v1::RepoConfigV2 &config,
               std::vector<api::types::v1::RepositoryCacheLayersItem> layers = {});
    utils::error::Result<void> updateLayerItems(const std::vector<LayerItem> &items);
    // Update existing records by identity, preserving unspecified records. Change both
    // collections in one memory update.
    utils::error::Result<void>
    updateItems(const std::vector<LayerItem> &layers,
                const std::vector<api::types::v1::RepositoryCacheMergedItem> &merged);

    utils::error::Result<void> addLayerItem(const api::types::v1::RepositoryCacheLayersItem &item);
    utils::error::Result<void>
    deleteLayerItem(const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    // Validate and remove all records in one memory update.
    utils::error::Result<void> deleteLayerItems(const std::vector<LayerItem> &items) noexcept;

    [[nodiscard]] std::vector<api::types::v1::RepositoryCacheLayersItem>
    queryLayerItem(const repoCacheQuery &query) const noexcept;

    [[nodiscard]] std::vector<api::types::v1::RepositoryCacheLayersItem>
    queryExistingLayerItem() const noexcept;

    utils::error::Result<void>
    updateMergedItems(const std::vector<api::types::v1::RepositoryCacheMergedItem> &items) noexcept;
    // Retire every merged record containing a removed layer's commit in one memory update.
    utils::error::Result<void> markMergedDeleted(const std::vector<LayerItem> &items) noexcept;
    // Find the undeleted Active record, including while its layers are entering removal.
    [[nodiscard]] std::optional<api::types::v1::RepositoryCacheMergedItem>
    findActiveMerged(const std::string &group) const noexcept;

    [[nodiscard]] std::optional<std::vector<api::types::v1::RepositoryCacheMergedItem>>
    queryMergedItems() const noexcept
    {
        std::shared_lock<std::shared_mutex> guard(mutex);
        return this->cache.merged;
    }

private:
    // Helpers require the caller to hold mutex.
    utils::error::Result<void> replace(api::types::v1::RepositoryCache next);
    utils::error::Result<void> writeToDisk(const api::types::v1::RepositoryCache &next);
    std::vector<LayerItem> queryLayerItemLocked(const repoCacheQuery &query) const noexcept;
    mutable std::shared_mutex mutex;
    static constexpr auto cacheFileVersion = "3";
    api::types::v1::RepositoryCache cache;
    std::filesystem::path cacheFile;
    bool dirty{ false };
};
} // namespace linglong::repo
