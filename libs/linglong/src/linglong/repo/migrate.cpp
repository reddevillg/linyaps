// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "migrate.h"

#include "configure.h"
#include "linglong/repo/config.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/file.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace linglong::repo::detail {

std::optional<Version> parseVersion(std::string_view version)
{
    auto p1 = version.find('.');
    if (p1 == std::string::npos) {
        return std::nullopt;
    }
    auto p2 = version.find('.', p1 + 1);
    if (p2 == std::string::npos) {
        return std::nullopt;
    }
    if (version.find('.', p2 + 1) != std::string::npos) {
        return std::nullopt;
    }
    Version v;
    try {
        v.major = std::stoi(std::string{ version.substr(0, p1) });
        v.minor = std::stoi(std::string{ version.substr(p1 + 1, p2 - p1 - 1) });
        v.patch = std::stoi(std::string{ version.substr(p2 + 1) });
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return v;
}

} // namespace linglong::repo::detail

namespace linglong::repo {
namespace {
using detail::Version;

struct MigrateRefData
{
    std::filesystem::path root;
    std::string repoName;
};

int migrateRef(OstreeRepo *repo, const MigrateRefData &data)
{
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refsTable{ nullptr };
    if (ostree_repo_list_refs(repo, nullptr, &refsTable, nullptr, &gErr) == FALSE) {
        std::cerr << "couldn't list refs in repo: " << gErr->message << std::endl;
        return -1;
    }

    std::unordered_map<std::string_view, std::string_view> allRefs;
    g_hash_table_foreach(
      refsTable,
      [](gpointer key, gpointer value, gpointer data) { // NOLINT
          auto &refs = *static_cast<std::unordered_map<std::string_view, std::string_view> *>(data);
          refs.emplace(static_cast<const char *>(key), static_cast<const char *>(value));
      },
      &allRefs);

    if (allRefs.empty()) {
        return 0;
    }

    std::unordered_map<std::string_view, std::string_view> needMigrate;
    auto refPrefix = data.repoName + ":";
    for (auto it = allRefs.begin(); it != allRefs.end();) {
        if (it->first.find(':') != std::string_view::npos) {
            ++it;
        } else {
            needMigrate.emplace(it->first, it->second);
            it = allRefs.erase(it);
        }
    }

    for (auto it = needMigrate.begin(); it != needMigrate.end();) {
        auto tmpRef = refPrefix + std::string(it->first);
        if (allRefs.find(tmpRef) != allRefs.end()) {
            it = needMigrate.erase(it);
        } else {
            ++it;
        }
    }

    if (needMigrate.empty()) {
        return 0;
    }

    if (ostree_repo_prepare_transaction(repo, nullptr, nullptr, &gErr) == FALSE) {
        std::cerr << "failed to prepare transaction:" << gErr->message << std::endl;
        return -1;
    }

    for (auto [ref, checksum] : needMigrate) {
        ostree_repo_transaction_set_ref(repo, data.repoName.c_str(), ref.data(), checksum.data());
    }

    if (ostree_repo_commit_transaction(repo, nullptr, nullptr, &gErr) == 0) {
        std::cerr << "failed to commit transaction:" << gErr->message << std::endl;
        return -1;
    }

    std::error_code ec;
    auto layers = data.root / "layers";
    if (!std::filesystem::exists(layers, ec)) {
        if (ec) {
            std::cerr << "couldn't get status of " << layers << std::endl;
        }

        std::cerr << "layers not found: " << layers << std::endl;
        return -1;
    }

    for (auto [ref, checksum] : needMigrate) {
        std::string realRef{ ref };
        auto lastSlash = ref.find_last_of('/');
        if (lastSlash == std::string::npos) {
            std::cerr << "failed to get last slash in " << ref << std::endl;
            continue;
        }

        auto module = ref.substr(lastSlash + 1);
        auto oldLayerPath = layers / ref;
        if (!std::filesystem::exists(oldLayerPath, ec)) {
            if (ec) {
                std::cerr << "couldn't get status of layer directory " << oldLayerPath << std::endl;
                continue;
            }

            if (module == "runtime") {
                auto fallback = std::string{ ref.substr(0, lastSlash) } + "/binary";
                auto fallbackPath = layers / fallback;
                if (!std::filesystem::exists(fallbackPath, ec)) {
                    if (ec) {
                        std::cerr << "couldn't get status of layer directory " << fallbackPath
                                  << std::endl;
                    }

                    continue;
                }

                realRef = std::move(fallback);
            } else {
                continue;
            }
        }

        auto newLayerPath = layers / checksum;
        std::filesystem::create_symlink(realRef, newLayerPath, ec);
        if (ec && ec != std::errc::file_exists) {
            std::cerr << "couldn't create symlink from " << oldLayerPath << " to " << newLayerPath
                      << std::endl;
            return -1;
        }
    }

    return 1;
}

using MergedItem = api::types::v1::RepositoryCacheMergedItem;

struct LegacyLayer
{
    std::string reference;
    const LayerItem *item;
};

std::vector<MergedItem> migrateMergedItems(
  const nlohmann::json &records, const std::unordered_map<std::string, LegacyLayer> &layers)
{
    std::vector<MergedItem> result;
    for (const auto &record : records) {
        auto merged = utils::serialize::LoadJSON<MergedItem>(record);
        if (!merged || merged->commits.empty()
            || !ostree_validate_checksum_string(merged->id.c_str(), nullptr)) {
            LogW("Skipping invalid legacy merge record");
            continue;
        }

        // Old records may omit the reference or identify an extra runtime as the main
        // module. Keep the directory ID and commit order, deriving metadata from layers.
        merged->active = false;
        merged->deleted = false;
        merged->name.reset();
        merged->binaryCommit.reset();
        merged->modules.clear();
        for (const auto &commit : merged->commits) {
            auto it = layers.find(commit);
            if (it == layers.end() || (merged->name && merged->name != it->second.reference)) {
                break;
            }
            const auto &layer = *it->second.item;
            const auto &module = layer.info.packageInfoV2Module;
            merged->name = it->second.reference;
            merged->modules.push_back(module);
            if (module == "binary" || (module == "runtime" && !merged->binaryCommit)) {
                merged->binaryCommit = commit;
            }
            if (layer.deleted.value_or(false)) {
                merged->deleted = true;
            }
        }
        if (!merged->binaryCommit || merged->modules.size() != merged->commits.size()) {
            LogW("Skipping incomplete legacy merge {}", merged->id);
            continue;
        }
        result.push_back(std::move(*merged));
    }
    return result;
}
} // namespace

utils::error::Result<void> detail::migrateLegacyLayout(::OstreeRepo *repo,
                                                       const std::filesystem::path &root,
                                                       const api::types::v1::RepoConfigV2 &config)
{
    LINGLONG_TRACE("migrate refs and directories from before 1.7");

    std::error_code ec;
    const auto marker = root / ".version";
    std::string programVersion = "1.5.0";
    if (std::filesystem::exists(marker, ec)) {
        auto contents = utils::readFile(marker);
        if (!contents) {
            return LINGLONG_ERR(contents);
        }
        programVersion = std::move(*contents);
    } else if (ec) {
        return LINGLONG_ERR("cannot inspect repository version", ec);
    }

    if (programVersion == LINGLONG_VERSION) {
        return LINGLONG_OK;
    }

    auto parsed = detail::parseVersion(programVersion);
    if (!parsed) {
        return LINGLONG_ERR("invalid repository program version: " + programVersion);
    }

    if (!(*parsed < Version{ 1, 7, 0 })) {
        return LINGLONG_OK;
    }

    const auto &remote = getDefaultRepo(config);
    if (migrateRef(repo, { root, remote.name }) < 0) {
        return LINGLONG_ERR("cannot migrate legacy repository layout");
    }
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::loadOrMigrate(const RepositoryWriteLock &writeLock) noexcept
{
    LINGLONG_TRACE("load or migrate repository state");

    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto source = utils::serialize::LoadJSONFile<nlohmann::json>(cacheFilePath());
    if (!source) {
        return LINGLONG_ERR(source);
    }
    if (!source->is_object()) {
        return LINGLONG_ERR("repository state must be an object");
    }
    auto field = source->find("version");
    const auto *version = field != source->end() ? field->get_ptr<const std::string *>() : nullptr;
    if (version == nullptr) {
        return LINGLONG_ERR("repository state version must be a string");
    }

    if (*version == RepoCache::currentVersion) {
        return loadCurrentState();
    }

    if (*version == "1" || *version == "2") {
        return migrateState(*source);
    }
    return LINGLONG_ERR("unsupported cache version: " + *version);
}

utils::error::Result<void> OSTreeRepo::loadCurrentState()
{
    LINGLONG_TRACE("load current repository state");
    auto loaded = loadCache();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }
    auto configured = cache->updateConfig(cfg);
    if (!configured) {
        return LINGLONG_ERR(configured);
    }
    return cache->commit();
}

utils::error::Result<void> OSTreeRepo::migrateState(const nlohmann::json &source)
{
    LINGLONG_TRACE("migrate legacy repository state");
    auto records = source.find("layers");
    if (records == source.end()) {
        return LINGLONG_ERR("repository layers are missing");
    }
    auto layers = utils::serialize::LoadJSON<LayerView>(*records);
    if (!layers) {
        return LINGLONG_ERR(layers);
    }

    api::types::v1::RepositoryCache snapshot{
        .config = cfg,
        .llVersion = LINGLONG_VERSION,
        .version = RepoCache::currentVersion,
    };
    // The old installation list is authoritative even when local files are missing.
    // Keep the first alias of each commit and the fallback order between channels.
    snapshot.layers.reserve(layers->size());
    std::unordered_map<std::string, LegacyLayer> byCommit;
    std::unordered_map<std::string, const LayerItem *> primary;
    for (auto &item : *layers) {
        if (byCommit.count(item.commit)) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref || !ostree_validate_checksum_string(item.commit.c_str(), nullptr)) {
            LogW("Skipping invalid legacy layer {}", item.commit);
            continue;
        }
        item.active = false;
        item.state = LayerState::Ready;
        auto &layer = snapshot.layers.emplace_back(std::move(item));
        const auto name = ref->toString();
        byCommit.emplace(layer.commit, LegacyLayer{ name, &layer });
        const auto &module = layer.info.packageInfoV2Module;
        if (module == "binary" || (module == "runtime" && !primary.count(name))) {
            primary[name] = &layer;
        }
    }
    // A deleted binary must not turn its accompanying runtime into a standalone main.
    for (auto &layer : snapshot.layers) {
        const auto main = primary.find(byCommit.at(layer.commit).reference);
        if (!layer.deleted.value_or(false)
            && (main == primary.end() || main->second->deleted.value_or(false))) {
            layer.state = LayerState::Merging;
        }
    }
    auto merged = source.find("merged");
    if (merged != source.end() && merged->is_array()) {
        snapshot.merged = migrateMergedItems(*merged, byCommit);
    }

    cache = std::make_unique<RepoCache>(cacheFilePath());
    auto staged = cache->replaceSnapshot(std::move(snapshot));
    if (!staged) {
        return LINGLONG_ERR(staged);
    }
    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR("cannot save migrated repository", committed);
    }
    migrated = true;
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::recoverCache(const RepositoryWriteLock &writeLock,
                         const api::types::v1::RepoConfigV2 &recoveredConfig) noexcept
{
    LINGLONG_TRACE("recover missing repository state");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto layers = scanOstreeLayers();
    if (!layers) {
        return LINGLONG_ERR(layers);
    }
    std::unordered_set<std::string> withMain;
    for (const auto &item : *layers) {
        if (isPrimaryModule(item.info.packageInfoV2Module)) {
            auto ref = package::Reference::fromPackageInfo(item.info);
            if (ref) {
                withMain.insert(ref->toString());
            }
        }
    }

    LayerView recovered;
    std::map<std::string, LayerView> groups;
    for (auto &item : *layers) {
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref || !withMain.count(ref->toString())) {
            LogW("Skipping layer {} without a valid reference and main module", item.commit);
            continue;
        }
        auto directory = prepareLayerDirectory(item);
        if (!directory) {
            return LINGLONG_ERR("cannot restore layer " + item.commit, directory);
        }
        item.active = false;
        item.state = LayerState::Merging;
        groups[ref->toString()].push_back(item);
        recovered.push_back(std::move(item));
    }

    cache = std::make_unique<RepoCache>(cacheFilePath());
    auto initialized = cache->initialize(recoveredConfig, std::move(recovered));
    if (!initialized) {
        return LINGLONG_ERR(initialized);
    }
    for (auto &[name, view] : groups) {
        auto merged = ensureMerged(writeLock, view);
        if (!merged) {
            return LINGLONG_ERR(merged);
        }
        auto finished = finishLayerView(writeLock, view);
        if (!finished) {
            return LINGLONG_ERR(finished);
        }
    }
    auto published = publishRepositoryViews(writeLock);
    if (!published) {
        return LINGLONG_ERR(published);
    }
    // Publish only a fully prepared snapshot. Until this commit, retries still enter
    // recovery because no intermediate state file has been written.
    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR("cannot save recovered repository", committed);
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::publishRepositoryViews(const RepositoryWriteLock &writeLock) noexcept
{
    LINGLONG_TRACE("publish default repository views before committing state");
    auto views = selectDefaultViews();
    if (!views) {
        return LINGLONG_ERR(views);
    }
    auto exported = exportAllEntries(writeLock, *views);
    if (!exported) {
        return LINGLONG_ERR("cannot publish prepared repository views", exported);
    }
    auto marked = utils::writeFile(getEntriesDir() / ".version", LINGLONG_EXPORT_VERSION);
    if (!marked) {
        return LINGLONG_ERR(marked);
    }
    return LINGLONG_OK;
}
} // namespace linglong::repo
