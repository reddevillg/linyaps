/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/client_factory.h"
#include "linglong/repo/config.h"
#include "linglong/repo/remote_packages.h"
#include "linglong/repo/repo_cache.h"
#include "linglong/repo/repository_write_lock.h"
#include "linglong/utils/error/error.h"

#include <nlohmann/json_fwd.hpp>
#include <ostree.h>

#include <QDir>

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace linglong::repo {

class RefMetaData
{
public:
    RefMetaData(const std::string_view &rev)
        : rev(rev)
    {
    }

    RefMetaData(const std::string_view &rev, const std::string_view &packageInfo)
        : rev(rev)
        , packageInfoContent(packageInfo)
    {
    }

    utils::error::Result<api::types::v1::PackageInfoV2> getPackageInfo() const noexcept;

    std::string getRev() const noexcept { return rev; }

private:
    std::string rev;
    std::string packageInfoContent;
};

struct RefStatistics
{
    uint64_t archived;
    uint64_t unpacked;
    uint64_t objects;
    uint64_t needed_archived;
    uint64_t needed_unpacked;
    uint64_t needed_objects;
};

enum class RemoveMode {
    Immediate,
    Deferred,
};

class OSTreeRepo : public QObject

{
    Q_OBJECT
public:
    OSTreeRepo(const OSTreeRepo &) = delete;
    OSTreeRepo(OSTreeRepo &&) = delete;
    OSTreeRepo &operator=(const OSTreeRepo &) = delete;
    OSTreeRepo &operator=(OSTreeRepo &&) = delete;

    // Load an existing repository. Returns an error if any component is missing or invalid.
    static utils::error::Result<std::unique_ptr<OSTreeRepo>>
    loadFromPath(std::filesystem::path repoRoot) noexcept;

    // Load a complete repository, or create one when both the ostree repository and cache are
    // absent. An existing local config is used as the initial config for a new repository.
    static utils::error::Result<std::unique_ptr<OSTreeRepo>> loadOrCreate(
      std::filesystem::path repoRoot, api::types::v1::RepoConfigV2 initialConfig) noexcept;

    ~OSTreeRepo() override;

    // Callers serialize all local data access to this instance. Reload at task boundaries
    // to discard uncommitted changes and refresh modifications made by other writers.
    virtual utils::error::Result<void> reloadCache() noexcept;

    [[nodiscard]] const api::types::v1::RepoConfigV2 &getConfig() const noexcept;
    [[nodiscard]] api::types::v1::RepoConfigV2 getOrderedConfig() const noexcept;
    [[nodiscard]] utils::error::Result<api::types::v1::Repo>
    getRepoByAlias(const std::string &alias) const noexcept;
    [[nodiscard]] virtual std::vector<std::vector<api::types::v1::Repo>>
    getPriorityGroupedRepos() const noexcept;
    utils::error::Result<void> setConfig(const api::types::v1::RepoConfigV2 &cfg) noexcept;

    utils::error::Result<void> importLayerDir(const package::LayerDir &dir,
                                              std::vector<std::filesystem::path> overlays = {},
                                              LayerView *view = nullptr) noexcept;

    struct LayerImport
    {
        package::LayerDir directory;
        std::vector<std::filesystem::path> overlays;
    };

    // Prepare a complete Ready view. Old Ready/Active generations remain until activation.
    utils::error::Result<void> importLayerDirs(const std::vector<LayerImport> &layers,
                                               LayerView *view = nullptr) noexcept;

    virtual utils::error::Result<package::LayerDir>
    getLayerDir(const package::Reference &ref, const std::string &module = "binary") const noexcept;
    [[nodiscard]] utils::error::Result<void>
    push(const package::Reference &reference, const std::string &module = "binary") const noexcept;

    [[nodiscard]] utils::error::Result<void>
    pushToRemote(const std::string &remoteRepo,
                 const std::string &url,
                 const package::Reference &reference,
                 const std::string &module = "binary") const noexcept;
    [[nodiscard]] virtual utils::error::Result<void>
    prepareModules(service::Task &taskContext,
                   const package::Reference &ref,
                   const std::vector<std::string> &modules,
                   const ModuleSources &sources,
                   LayerView *view = nullptr) noexcept;

    [[nodiscard]] virtual utils::error::Result<package::Reference> clearReferenceLocal(
      const package::FuzzyReference &fuzzyRef, bool semanticMatching = false) const noexcept;

    virtual utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
    listLocal() const noexcept;
    utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> virtual searchRemote(
      std::string searching, const api::types::v1::Repo &repo) const noexcept;
    utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> virtual searchRemote(
      const package::FuzzyReference &fuzzyRef,
      const api::types::v1::Repo &repo,
      bool semanticMatching = false) const noexcept;
    utils::error::Result<repo::RemotePackages> virtual matchRemoteByPriority(
      const package::FuzzyReference &fuzzyRef,
      const std::optional<api::types::v1::Repo> &repo = std::nullopt) const noexcept;
    // Keep an already selected Reference exact when choosing a group for missing modules.
    virtual utils::error::Result<repo::RemotePackages> matchRemoteReferenceByPriority(
      const package::Reference &ref,
      const std::optional<api::types::v1::Repo> &repo = std::nullopt) const noexcept;

    utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>
    listLayerItem() const noexcept;
    [[nodiscard]] virtual utils::error::Result<
      std::vector<api::types::v1::RepositoryCacheLayersItem>>
    listLocalBy(const linglong::repo::repoCacheQuery &query,
                bool preferActive = false) const noexcept;
    utils::error::Result<int64_t>
    getLayerCreateTime(const api::types::v1::RepositoryCacheLayersItem &item) const noexcept;
    [[nodiscard]] utils::error::Result<package::LayerDir>
    getLayerDir(const api::types::v1::RepositoryCacheLayersItem &layer) const noexcept;
    // Return completed removals; Deferred only marks layers and returns an empty list.
    utils::error::Result<std::vector<LayerItem>> remove(const package::Reference &ref,
                                                        const std::vector<std::string> &modules,
                                                        RemoveMode mode) noexcept;
    utils::error::Result<std::vector<LayerItem>>
    remove(const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    // Process each reference separately; earlier references remain removed if a later one fails.
    utils::error::Result<std::vector<LayerItem>>
    remove(const std::vector<LayerItem> &items) noexcept;
    utils::error::Result<void> clean(const LayerView &reserved) noexcept;
    // Keep every recorded layer and merge, including pending and deferred removals.
    utils::error::Result<void> cleanOrphans() noexcept;

    bool migratedOnOpen() const noexcept { return migrated; }

    // The caller must hold the running-container lock through collection.
    utils::error::Result<void>
    collectMerged(const std::vector<std::string> &busyReferences) noexcept;

    virtual utils::error::Result<void> prune();

    virtual utils::error::Result<RefMetaData>
    fetchRefMetaData(const package::ReferenceWithRepo &refRepo,
                     const std::string &module = "binary",
                     bool fetchPackageInfo = false) noexcept;
    virtual utils::error::Result<api::types::v1::PackageInfoV2> fetchRemotePackageInfo(
      const package::ReferenceWithRepo &refRepo, const std::string &module = "binary") noexcept;
    virtual utils::error::Result<RefStatistics>
    getRefStatistics(const RefMetaData &meta) const noexcept;

    // Activate an explicit prepared view; infer it only when Ready commits are unambiguous.
    // Builder passes publish=false to select content without publishing desktop entries.
    virtual utils::error::Result<void>
    activateReference(const package::Reference &ref,
                      const std::optional<package::Reference> &oldRef = std::nullopt,
                      const LayerView &view = {},
                      bool publish = true) noexcept;
    // A recorded Active view is sufficient even if more Ready modules await activation.
    virtual bool hasActiveView(const package::Reference &ref) const noexcept;
    // Whether these exact Ready commits form the Active view.
    virtual bool hasActiveView(const package::Reference &ref, const LayerView &view) const noexcept;
    // Whether the Active view contains all undeleted Ready commits.
    virtual bool isReferenceActive(const package::Reference &ref) const noexcept;
    void updateSharedInfo() noexcept;
    std::vector<LayerItem> getRefItems(const package::Reference &ref) const noexcept;

    // Select the best available view and optionally output the modules it contains.
    [[nodiscard]] virtual utils::error::Result<package::LayerDir>
    getMergedModuleDir(const package::Reference &ref,
                       std::vector<std::string> *selectedModules = nullptr,
                       LayerView *selectedLayers = nullptr) const noexcept;
    // 将指定的modules合并到临时目录，返回值析构时自动删除该目录
    [[nodiscard]] virtual utils::error::Result<package::TempLayerDir>
    createTempMergedModuleDir(const package::Reference &ref,
                              const std::vector<std::string> &modules,
                              LayerView *selectedLayers = nullptr) const noexcept;
    // Resolve a recorded view exactly, including retired Ready commits still retained on disk.
    utils::error::Result<LayerItem> getLayerItemByCommit(const package::Reference &ref,
                                                         const std::string &module,
                                                         const std::string &commit) const noexcept;
    virtual utils::error::Result<package::LayerDir>
    getMergedModuleDirForView(const package::Reference &ref,
                              const std::map<std::string, std::string> &modules) const noexcept;
    virtual utils::error::Result<package::TempLayerDir> createTempMergedModuleDirForView(
      const package::Reference &ref,
      const std::map<std::string, std::string> &modules) const noexcept;
    // Unique module names among Ready, undeleted commits for this reference.
    virtual std::vector<std::string> getModuleList(const package::Reference &ref) const noexcept;
    // Select the default Ready commits from cache, independently of merged directories.
    virtual LayerView getDefaultView(const package::Reference &ref) const noexcept;
    // Return the recorded Active commits, even when their merged directory is missing.
    virtual LayerView getActiveView(const package::Reference &ref) const noexcept;
    // Select the commits of a view whose directory can be used directly by a reader.
    virtual LayerView getUsableView(const package::Reference &ref) const noexcept;
    virtual bool hasViewDirectory(const package::Reference &ref,
                                  const LayerView &view) const noexcept;
    [[nodiscard]] virtual utils::error::Result<std::vector<std::string>> getRemoteModuleList(
      const package::Reference &ref, const api::types::v1::Repo &repo) const noexcept;
    virtual utils::error::Result<package::ReferenceWithRepo> latestRemoteReference(
      const package::FuzzyReference &fuzzyRef, const std::string &module = "binary") const noexcept;
    virtual utils::error::Result<package::Reference>
    latestLocalReference(const package::FuzzyReference &fuzzyRef) const noexcept;

    [[nodiscard]] virtual utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
    getLayerItem(const package::Reference &ref, std::string module = "binary") const noexcept;
    utils::error::Result<void> fixExportAllEntries() noexcept;
    [[nodiscard]] std::filesystem::path resolveEntryExportPath(
      const std::filesystem::path &relativePath, bool preferLibSystemdUser = false) const noexcept;
    [[nodiscard]] std::filesystem::path
    resolveDesktopFileExportPath(const std::filesystem::path &relativePath) const noexcept;

    virtual std::unique_ptr<ClientAPIWrapper> createClientV2(const std::string &url) const
    {
        return ClientFactory(url).createClientV2();
    }

    const api::types::v1::Repo &getDefaultRepo() const
    {
        return linglong::repo::getDefaultRepo(cfg);
    }

    [[nodiscard]] const std::filesystem::path &getRepoDir() const noexcept { return repoDir; }

    virtual utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
    listLocalApps() const noexcept;
    utils::error::Result<std::vector<std::pair<package::Reference, package::ReferenceWithRepo>>>
    upgradableApps() const noexcept;

private:
    // Dispatch current-format loading or legacy-state migration under the write lock.
    utils::error::Result<void> loadOrMigrate(const RepositoryWriteLock &writeLock) noexcept;
    utils::error::Result<void> loadCurrentState();
    utils::error::Result<void> migrateState(const nlohmann::json &source);
    utils::error::Result<void>
    publishRepositoryViews(const RepositoryWriteLock &writeLock) noexcept;
    utils::error::Result<repo::RemotePackages>
    matchRemoteGroup(const package::FuzzyReference &fuzzyRef,
                     const std::optional<api::types::v1::Repo> &repo,
                     const package::Reference *exactRef) const noexcept;
    utils::error::Result<package::TempLayerDir>
    createTempMergedModuleDir(const LayerView &layers) const noexcept;
    utils::error::Result<LayerView>
    getLayerView(const package::Reference &ref,
                 const std::map<std::string, std::string> &modules) const noexcept;
    utils::error::Result<LayerItem>
    importLayer(const RepositoryWriteLock &writeLock,
                const package::LayerDir &dir,
                std::vector<std::filesystem::path> overlays) noexcept;
    utils::error::Result<LayerItem>
    prepareModule(const RepositoryWriteLock &writeLock,
                  service::Task &taskContext,
                  const package::Reference &ref,
                  const std::string &module,
                  const std::optional<api::types::v1::Repo> &remoteRepo) noexcept;
    utils::error::Result<void> prune(const RepositoryWriteLock &writeLock);
    utils::error::Result<void> cleanOrphansLocked(const RepositoryWriteLock &writeLock);
    utils::error::Result<LayerItem> downloadLayer(const RepositoryWriteLock &writeLock,
                                                  service::Task &taskContext,
                                                  const package::ReferenceWithRepo &refRepo,
                                                  const std::string &module) noexcept;
    utils::error::Result<LayerItem> checkoutLayer(const RepositoryWriteLock &writeLock,
                                                  LayerItem item) noexcept;
    // Reuse or check out module content without changing or committing repository state.
    utils::error::Result<package::LayerDir> prepareLayerDirectory(const LayerItem &item) noexcept;
    utils::error::Result<void> commitLayers(const RepositoryWriteLock &writeLock,
                                            std::vector<LayerItem> items,
                                            LayerView *view = nullptr) noexcept;
    // Complete module exports and stage Ready records without persisting the snapshot.
    utils::error::Result<void> finishLayerView(const RepositoryWriteLock &writeLock,
                                               LayerView &view) noexcept;
    utils::error::Result<void>
    activateReference(const RepositoryWriteLock &writeLock,
                      const package::Reference &ref,
                      const std::optional<package::Reference> &oldRef = std::nullopt,
                      const LayerView &view = {},
                      bool publish = true) noexcept;
    utils::error::Result<void>
    publishReference(const RepositoryWriteLock &writeLock,
                     const package::Reference &ref,
                     const std::optional<api::types::v1::RepositoryCacheMergedItem> &merged,
                     const std::optional<package::Reference> &oldRef = std::nullopt,
                     const LayerView &view = {},
                     bool publish = true) noexcept;
    // Only update this reference. A missing target clears activation; a selected target also
    // retires superseded merges.
    utils::error::Result<void> updateActive(const RepositoryWriteLock &writeLock,
                                            const package::Reference &ref,
                                            const std::optional<std::string> &target,
                                            const LayerView &view = {},
                                            bool retire = true) noexcept;
    utils::error::Result<LayerItem> stageLayer(const RepositoryWriteLock &writeLock,
                                               LayerItem item) noexcept;
    utils::error::Result<void> retireMerged(const RepositoryWriteLock &writeLock,
                                            const package::Reference &ref) const noexcept;
    utils::error::Result<std::optional<LayerItem>>
    handleLocalLayerState(const RepositoryWriteLock &writeLock,
                          const package::Reference &ref,
                          const std::string &module) noexcept;
    LayerView getReadyView(const package::Reference &ref) const noexcept;
    std::optional<LayerItem> getRefModuleItem(const package::Reference &ref,
                                              const std::string &module) const noexcept;
    utils::error::Result<void> removeLayer(const RepositoryWriteLock &writeLock,
                                           const LayerItem &item) noexcept;
    // Items must be unique layers belonging to the same reference.
    utils::error::Result<std::vector<LayerItem>> removeLayers(const RepositoryWriteLock &writeLock,
                                                              std::vector<LayerItem> items,
                                                              RemoveMode mode) noexcept;
    utils::error::Result<void> finishRemovingLayer(const RepositoryWriteLock &writeLock,
                                                   const LayerItem &item) noexcept;
    // Empty and single-module views need no merged record. The caller commits any new record.
    utils::error::Result<std::optional<api::types::v1::RepositoryCacheMergedItem>>
    ensureMerged(const RepositoryWriteLock &writeLock, std::vector<LayerItem> items) const noexcept;
    api::types::v1::RepoConfigV2 cfg{};

    struct OstreeRepoDeleter
    {
        void operator()(OstreeRepo *repo) { g_clear_object(&repo); }
    };

    std::unique_ptr<OstreeRepo, OstreeRepoDeleter> ostreeRepo = nullptr;
    std::filesystem::path repoDir;
    std::unique_ptr<linglong::repo::RepoCache> cache{ nullptr };
    bool migrated{ false };

    std::vector<LayerItem> queryLocalLayers(const repoCacheQuery &query,
                                            bool preferActive = false) const noexcept;
    bool referenceActive(const package::Reference &ref, bool complete) const noexcept;
    LayerView
    selectView(const package::Reference &ref,
               std::optional<api::types::v1::RepositoryCacheMergedItem> *selectedMerge = nullptr,
               bool activeOnly = false,
               bool requireDirectory = false) const noexcept;

    std::filesystem::path ostreeRepoDir() const noexcept;
    std::filesystem::path cacheFilePath() const noexcept;
    std::filesystem::path configFilePath() const noexcept;
    utils::error::Result<package::LayerDir> handleRepositoryUpdate(const LayerItem &layer) noexcept;
    utils::error::Result<void> removeOstreeRef(const std::string &remote,
                                               const std::string &ref,
                                               const std::string &commit) noexcept;
    utils::error::Result<void>
    removeOstreeRef(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept;
    utils::error::Result<void> undeployedLayer(const std::string &commit) noexcept;
    utils::error::Result<void>
    undeployedLayer(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept;
    [[nodiscard]] std::filesystem::path layerPath(const std::string &commit) const noexcept;
    [[nodiscard]] utils::error::Result<package::LayerDir>
    getLayerDir(const std::string &commit) const noexcept;
    static utils::error::Result<void> IniLikeFileRewrite(const QFileInfo &info,
                                                         const QString &id) noexcept;

    // Rebuild entries exported by all locally installed layers.
    utils::error::Result<std::vector<LayerView>> selectDefaultViews() const noexcept;
    utils::error::Result<void> exportAllEntries(const RepositoryWriteLock &writeLock,
                                                const std::vector<LayerView> &views) noexcept;
    utils::error::Result<std::vector<guint64>> getCommitSize(const std::string &remote,
                                                             const std::string &refString) noexcept;
    GVariantBuilder initOStreePullOptions(const std::string &ref) noexcept;

protected:
    explicit OSTreeRepo(std::filesystem::path path) noexcept;
    static std::vector<std::string> buildPullRefCandidates(const package::Reference &ref,
                                                           const std::string &module) noexcept;
    static bool shouldFallbackToRuntimeBranch(const std::string &module,
                                              const GError *gErr) noexcept;

    utils::error::Result<void> openExisting(api::types::v1::RepoConfigV2 persistedConfig) noexcept;
    utils::error::Result<void> createNew(api::types::v1::RepoConfigV2 initialConfig) noexcept;
    utils::error::Result<void> openOstree() noexcept;
    utils::error::Result<void> loadCache() noexcept;
    utils::error::Result<void>
    createCache(const api::types::v1::RepoConfigV2 &initialConfig) noexcept;
    utils::error::Result<void>
    recoverCache(const RepositoryWriteLock &writeLock,
                 const api::types::v1::RepoConfigV2 &recoveredConfig) noexcept;
    utils::error::Result<std::vector<LayerItem>> scanOstreeLayers() noexcept;

    // entries目录，/var/lib/linglong/entries
    std::filesystem::path getEntriesDir() const noexcept;
    // 默认的shared目录，/var/lib/linglong/entries/share
    std::filesystem::path getDefaultSharedDir() const noexcept;
    // 能覆盖系统目录的shared目录，/var/lib/linglong/entries/apps/share
    virtual std::filesystem::path getOverlayShareDir() const noexcept;
    utils::error::Result<void> exportDir(const std::string &appID,
                                         const std::filesystem::path &source,
                                         const std::filesystem::path &rootEntriesDir,
                                         const std::filesystem::path &relativeDestination,
                                         const int &max_depth);
    utils::error::Result<void> exportLayerSignData(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    virtual utils::error::Result<bool> shouldExportSignData() const noexcept;
    utils::error::Result<void> exportAppEntries(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    // Export a single wrapper script named after the appid to entries/bin
    utils::error::Result<void>
    exportAppBinaries(const std::filesystem::path &rootEntriesDir,
                      const api::types::v1::RepositoryCacheLayersItem &item) noexcept;
    utils::error::Result<void> unexportLayerSignData(
      const std::filesystem::path &, const api::types::v1::RepositoryCacheLayersItem &) noexcept;
    utils::error::Result<void> unexportAppEntries(const std::filesystem::path &,
                                                  const std::vector<LayerItem> &) noexcept;
};

} // namespace linglong::repo
