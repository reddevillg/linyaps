/*
 * SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include "repo_cache.h"

#include "configure.h"
#include "linglong/package/version.h"
#include "linglong/repo/config.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"
#include "linglong/utils/unique_fd.h"

#include <cerrno>
#include <fstream>

#include <fcntl.h>
#include <unistd.h>

namespace linglong::repo {

bool isReady(const LayerItem &item) noexcept
{
    return item.state == LayerState::Ready && !item.deleted.value_or(false);
}

bool needsCheckout(const LayerItem &item) noexcept
{
    return item.state == LayerState::CheckingOut;
}

bool needsMerge(const LayerItem &item) noexcept
{
    return item.state == LayerState::Merging && !item.deleted.value_or(false);
}

static bool sameRef(const LayerItem &a, const LayerItem &b) noexcept
{
    return a.info.id == b.info.id && a.info.channel == b.info.channel
      && a.info.version == b.info.version && a.info.arch == b.info.arch;
}

bool sameLayer(const LayerItem &a, const LayerItem &b) noexcept
{
    return sameRef(a, b) && a.repo == b.repo && a.commit == b.commit
      && a.info.packageInfoV2Module == b.info.packageInfoV2Module;
}

static bool valid(const LayerItem &item) noexcept
{
    const auto state = item.state;
    if (state != LayerState::Ready && state != LayerState::CheckingOut
        && state != LayerState::Merging && state != LayerState::Removing) {
        return false;
    }
    return !item.info.arch.empty()
      && (state != LayerState::Removing || item.deleted.value_or(false));
}

static const char *validationError(const std::vector<LayerItem> &layers) noexcept
{
    for (const auto &item : layers) {
        if (!valid(item)) {
            return "invalid layer state";
        }
    }
    for (auto it = layers.begin(); it != layers.end(); ++it) {
        for (auto other = it + 1; other != layers.end(); ++other) {
            if (it->commit == other->commit) {
                return "commit must identify exactly one layer";
            }
        }
    }
    return nullptr;
}

static utils::error::Result<api::types::v1::RepoConfigV2>
parseRepositoryConfig(const nlohmann::json &config)
{
    LINGLONG_TRACE("parse repository cache config");

    if (!config.at("repos").is_object()) {
        return config.get<api::types::v1::RepoConfigV2>();
    }

    auto legacyConfig = config.get<api::types::v1::RepoConfig>();
    if (legacyConfig.repos.find(legacyConfig.defaultRepo) == legacyConfig.repos.end()) {
        return LINGLONG_ERR("default repo not found in legacy repository config");
    }

    return convertToV2(legacyConfig);
}

RepoCache::RepoCache(std::filesystem::path cacheFile)
    : cacheFile(std::move(cacheFile))
{
    cache.llVersion = LINGLONG_VERSION;
    cache.version = cacheFileVersion;
}

utils::error::Result<api::types::v1::RepoConfigV2>
RepoCache::loadConfig(const std::filesystem::path &cacheFile)
{
    LINGLONG_TRACE("load config from repository cache");
    try {
        auto ifs = std::ifstream(cacheFile);
        if (!ifs.is_open()) {
            return LINGLONG_ERR("failed to open repository cache");
        }
        auto data = nlohmann::json::parse(ifs);
        return parseRepositoryConfig(data.at("config"));
    } catch (const std::exception &e) {
        return LINGLONG_ERR(e);
    }
}

utils::error::Result<void> RepoCache::load()
{
    LINGLONG_TRACE("load repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto document = utils::serialize::LoadJSONFile<nlohmann::json>(cacheFile);
    if (!document) {
        return LINGLONG_ERR(document);
    }
    if (!document->contains("version") || document->at("version") != cacheFileVersion) {
        return LINGLONG_ERR("unsupported cache version; migration or a newer reader is required");
    }
    try {
        auto loaded = document->get<api::types::v1::RepositoryCache>();
        if (const auto *error = validationError(loaded.layers); error != nullptr) {
            return LINGLONG_ERR(error);
        }
        cache = std::move(loaded);
        dirty = false;
        return LINGLONG_OK;
    } catch (const std::exception &e) {
        return LINGLONG_ERR(e);
    }
}

utils::error::Result<bool> RepoCache::migrate()
{
    LINGLONG_TRACE("migrate repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto document = utils::serialize::LoadJSONFile<nlohmann::json>(cacheFile);
    if (!document) {
        return LINGLONG_ERR(document);
    }
    try {
        const auto version = document->at("version").get<std::string>();
        if (version != cacheFileVersion && version != "1" && version != "2") {
            return LINGLONG_ERR("unsupported cache version: " + version);
        }

        const bool converted = version != cacheFileVersion;
        if (converted) {
            auto config = parseRepositoryConfig(document->at("config"));
            if (!config) {
                return LINGLONG_ERR(config);
            }
            (*document)["config"] = std::move(*config);

            // Old formats cannot identify the currently published application view.
            for (auto &layer : document->at("layers")) {
                layer["state"] = "ready";
                layer["active"] = false;
            }
            if (document->contains("merged") && document->at("merged").is_array()) {
                for (auto &merged : document->at("merged")) {
                    merged["active"] = false;
                }
            }
            (*document)["version"] = cacheFileVersion;
            (*document)["ll-version"] = LINGLONG_VERSION;
        }
        auto next = document->get<api::types::v1::RepositoryCache>();
        if (const auto *error = validationError(next.layers); error != nullptr) {
            return LINGLONG_ERR(error);
        }
        cache = std::move(next);
        dirty = converted;
        return converted;
    } catch (const std::exception &e) {
        return LINGLONG_ERR(e);
    }
}

utils::error::Result<void> RepoCache::commit()
{
    LINGLONG_TRACE("save repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (!dirty) {
        return LINGLONG_OK;
    }

    auto saved = writeToDisk(cache);
    if (!saved) {
        return LINGLONG_ERR(saved);
    }
    dirty = false;
    return LINGLONG_OK;
}

utils::error::Result<void>
RepoCache::initialize(const api::types::v1::RepoConfigV2 &config,
                      std::vector<api::types::v1::RepositoryCacheLayersItem> layers)
{
    LINGLONG_TRACE("initialize repository cache");
    std::unique_lock<std::shared_mutex> guard(mutex);
    std::error_code ec;
    if (std::filesystem::exists(cacheFile, ec) || ec) {
        return LINGLONG_ERR("cache already exists or cannot be inspected");
    }
    auto next = cache;
    next.config = config;
    next.layers = std::move(layers);
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::replace(api::types::v1::RepositoryCache next)
{
    LINGLONG_TRACE("replace in-memory repository cache");
    if (const auto *error = validationError(next.layers); error != nullptr) {
        return LINGLONG_ERR(error);
    }
    cache = std::move(next);
    dirty = true;
    return LINGLONG_OK;
}

utils::error::Result<void> RepoCache::updateConfig(const api::types::v1::RepoConfigV2 &config)
{
    LINGLONG_TRACE("cache write");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (cache.config == config) {
        return LINGLONG_OK;
    }
    auto next = cache;
    next.config = config;
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::addLayerItem(const LayerItem &item)
{
    LINGLONG_TRACE("add layer item");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &existing : cache.layers) {
        if (sameLayer(existing, item)) {
            return LINGLONG_ERR("item already exists");
        }
    }
    next.layers.push_back(item);
    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::updateLayerItems(const std::vector<LayerItem> &items)
{
    return updateItems(items, {});
}

utils::error::Result<void>
RepoCache::updateItems(const std::vector<LayerItem> &layers,
                       const std::vector<api::types::v1::RepositoryCacheMergedItem> &merged)
{
    LINGLONG_TRACE("update cache records");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &item : layers) {
        auto it = std::find_if(next.layers.begin(), next.layers.end(), [&](const auto &v) {
            return sameLayer(v, item);
        });
        if (it == next.layers.end()) {
            return LINGLONG_ERR("layer no longer exists");
        }
        if (it->state == LayerState::Removing
            && (item.state != LayerState::Removing || !item.deleted.value_or(false))) {
            return LINGLONG_ERR("cannot revive a removing layer");
        }
        *it = item;
    }

    for (const auto &item : merged) {
        if (!next.merged) {
            return LINGLONG_ERR("merged record no longer exists");
        }
        auto it = std::find_if(next.merged->begin(), next.merged->end(), [&](const auto &v) {
            return v.id == item.id;
        });
        if (it == next.merged->end()) {
            return LINGLONG_ERR("merged record no longer exists");
        }
        *it = item;
    }

    return replace(std::move(next));
}

utils::error::Result<void> RepoCache::deleteLayerItem(const LayerItem &item) noexcept
{
    return deleteLayerItems({ item });
}

utils::error::Result<void> RepoCache::deleteLayerItems(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("delete layer records");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    for (const auto &item : items) {
        auto it = std::find_if(next.layers.begin(), next.layers.end(), [&](const auto &v) {
            return sameLayer(v, item);
        });
        if (it == next.layers.end()) {
            continue;
        }
        if (it->state != LayerState::Removing) {
            return LINGLONG_ERR("layer has not entered removal");
        }
        next.layers.erase(it);
    }
    if (next.layers.size() == cache.layers.size()) {
        return LINGLONG_OK;
    }
    return replace(std::move(next));
}

std::vector<LayerItem> RepoCache::queryExistingLayerItem() const noexcept
{
    auto items = queryLayerItem({});
    items.erase(std::remove_if(items.begin(),
                               items.end(),
                               [](const auto &item) {
                                   return !isReady(item);
                               }),
                items.end());
    return items;
}

std::vector<api::types::v1::RepositoryCacheLayersItem>
RepoCache::queryLayerItem(const repoCacheQuery &query) const noexcept
{
    std::shared_lock<std::shared_mutex> guard(mutex);
    return queryLayerItemLocked(query);
}

std::vector<LayerItem> RepoCache::queryLayerItemLocked(const repoCacheQuery &query) const noexcept
{
    using itemRef = std::reference_wrapper<const api::types::v1::RepositoryCacheLayersItem>;
    std::vector<itemRef> layers_view;
    for (const auto &layer : cache.layers) {
        if (query.id && query.id.value() != layer.info.id) {
            continue;
        }

        if (query.repo && query.repo.value() != layer.repo) {
            continue;
        }

        if (query.channel && query.channel.value() != layer.info.channel) {
            continue;
        }

        if (query.version && query.version.value() != layer.info.version) {
            continue;
        }

        if (query.module && query.module.value() != layer.info.packageInfoV2Module) {
            continue;
        }

        if (query.architecture && query.architecture.value() != layer.info.arch.front()) {
            continue;
        }

        if (query.deleted && *query.deleted != layer.deleted.value_or(false)) {
            continue;
        }
        if (query.state && query.state != layer.state) {
            continue;
        }
        layers_view.emplace_back(layer);
    }

    std::stable_sort(layers_view.begin(), layers_view.end(), [&](itemRef lhs, itemRef rhs) {
        auto lhsVersion = linglong::package::Version::parse(lhs.get().info.version.c_str());
        if (!lhsVersion) {
            LogE("Failed to parse lhs version: {}", lhs.get().info.version);
            return false;
        }
        auto rhsVersion = linglong::package::Version::parse(rhs.get().info.version.c_str());
        if (!rhsVersion) {
            LogE("Failed to parse rhs version: {}", rhs.get().info.version);
            return false;
        }
        return *lhsVersion > *rhsVersion;
    });

    return { layers_view.cbegin(), layers_view.cend() };
}

utils::error::Result<void> RepoCache::updateMergedItems(
  const std::vector<api::types::v1::RepositoryCacheMergedItem> &items) noexcept
{
    LINGLONG_TRACE("cache write");
    std::unique_lock<std::shared_mutex> guard(mutex);
    auto next = cache;
    next.merged = items;
    return replace(std::move(next));
}

utils::error::Result<void>
RepoCache::markMergedDeleted(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("mark merged records deleted");
    std::unique_lock<std::shared_mutex> guard(mutex);
    if (items.empty() || !cache.merged) {
        return LINGLONG_OK;
    }

    auto next = cache;
    bool changed = false;
    for (auto &merged : *next.merged) {
        if (merged.deleted.value_or(false) && !merged.active.value_or(false)) {
            continue;
        }
        if (std::any_of(items.begin(), items.end(), [&](const auto &item) {
                return std::find(merged.commits.begin(), merged.commits.end(), item.commit)
                  != merged.commits.end();
            })) {
            merged.deleted = true;
            merged.active = false;
            changed = true;
        }
    }
    if (!changed) {
        return LINGLONG_OK;
    }
    return replace(std::move(next));
}

std::optional<api::types::v1::RepositoryCacheMergedItem>
RepoCache::findActiveMerged(const std::string &group) const noexcept
{
    std::shared_lock<std::shared_mutex> guard(mutex);
    if (!cache.merged) {
        return std::nullopt;
    }

    auto item =
      std::find_if(cache.merged->begin(), cache.merged->end(), [&](const auto &candidate) {
          return candidate.name == group && candidate.active.value_or(false)
            && !candidate.deleted.value_or(false);
      });
    if (item == cache.merged->end()) {
        return std::nullopt;
    }
    return *item;
}

utils::error::Result<void> RepoCache::writeToDisk(const api::types::v1::RepositoryCache &next)
{
    LINGLONG_TRACE("save repository cache");

    std::error_code ec;
    auto parent_path = this->cacheFile.parent_path();
    if (!std::filesystem::exists(parent_path, ec)) {
        return LINGLONG_ERR("The parent directory of state.json doesn't exist", ec);
    }

    utils::fd::UniqueFd directoryFd{ ::open(parent_path.c_str(),
                                            O_RDONLY | O_DIRECTORY | O_CLOEXEC) };
    if (!directoryFd) {
        return LINGLONG_ERR(fmt::format("failed to open cache directory {}", parent_path),
                            std::error_code(errno, std::generic_category()));
    }

    auto tmpFile = parent_path / ("temp-" + this->cacheFile.filename().string());
    auto ofs = std::ofstream(tmpFile);
    if (!ofs.is_open()) {
        return LINGLONG_ERR(fmt::format("failed to open temporary cache file {}", tmpFile),
                            std::error_code(errno, std::generic_category()));
    }

    auto cleanup = utils::finally::finally([&tmpFile] {
        std::error_code cleanupError;
        std::filesystem::remove(tmpFile, cleanupError);
        if (cleanupError) {
            LogE("failed to remove file {}: {}", tmpFile.string(), cleanupError.message());
        }
    });

    auto data = nlohmann::json(next).dump();
    ofs << data;
    ofs.close();
    if (!ofs) {
        return LINGLONG_ERR("failed to write repository cache");
    }

    // Persist the complete snapshot before making it visible to readers.
    utils::fd::UniqueFd temporaryFd{ ::open(tmpFile.c_str(), O_RDONLY | O_CLOEXEC) };
    if (!temporaryFd) {
        return LINGLONG_ERR(
          fmt::format("failed to open temporary cache file {} for syncing", tmpFile),
          std::error_code(errno, std::generic_category()));
    }
    int synced;
    do {
        synced = ::fsync(temporaryFd.get());
    } while (synced < 0 && errno == EINTR);
    if (synced < 0) {
        return LINGLONG_ERR(fmt::format("failed to sync temporary cache file {}", tmpFile),
                            std::error_code(errno, std::generic_category()));
    }

    std::filesystem::rename(tmpFile, this->cacheFile, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to replace cache file {}", cacheFile), ec);
    }

    // The new file is already visible. Report a failed directory sync without rolling it back;
    // commit() retains the pending changes so the caller can retry the durable replacement.
    do {
        synced = ::fsync(directoryFd.get());
    } while (synced < 0 && errno == EINTR);
    if (synced < 0) {
        return LINGLONG_ERR(fmt::format("failed to sync cache directory {}", parent_path),
                            std::error_code(errno, std::generic_category()));
    }

    auto versionTag = parent_path / ".version";
    auto versionWritten = utils::writeFile(versionTag, LINGLONG_VERSION);
    if (!versionWritten) {
        LogE("failed to write file {}: {}", versionTag.string(), versionWritten.error());
        return LINGLONG_OK;
    }

    return LINGLONG_OK;
}

} // namespace linglong::repo
