/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "ostree_repo.h"

#include "api/ClientAPI.h"
#include "configure.h"
#include "linglong/api/types/v1/ExportDirs.hpp"
#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepositoryCacheLayersItem.hpp"
#include "linglong/api/types/v1/RepositoryCacheMergedItem.hpp"
#include "linglong/common/error.h"
#include "linglong/common/formatter.h"
#include "linglong/common/gkeyfile_wrapper.h"
#include "linglong/common/strings.h"
#include "linglong/common/version.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/config.h"
#include "linglong/repo/http2.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/migrate.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"
#include "linglong/utils/serialize/packageinfo_handler.h"
#include "linglong/utils/temporary_directory.h"
#include "linglong/utils/transaction.h"

#include <gio/gio.h>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <ostree-repo.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <QtGlobal>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace linglong::repo {

namespace {

constexpr std::string_view elfVerifyPath = "share/deepin-elf-verify";

struct ostreeUserData
{
    guint last_bytes_transferred{ 0 };
    char *ostree_status{ nullptr };
    service::Task *taskContext{ nullptr };

    ~ostreeUserData() { g_clear_pointer(&ostree_status, g_free); }
};

void progress_changed(OstreeAsyncProgress *progress, gpointer user_data)
{
    auto *data = static_cast<ostreeUserData *>(user_data);
    g_clear_pointer(&data->ostree_status, g_free);

    gboolean caught_error{ false };
    guint fetched{ 0 };
    guint requested{ 0 };
    guint64 bytes_transferred{ 0 };

    ostree_async_progress_get(progress,
                              "fetched",
                              "u",
                              &fetched,
                              "requested",
                              "u",
                              &requested,
                              "caught-error",
                              "b",
                              &caught_error,
                              "bytes-transferred",
                              "t",
                              &bytes_transferred,
                              "status",
                              "s",
                              &data->ostree_status,
                              nullptr);

    if (requested == 0) {
        return;
    }

    // report bytes transferred
    data->taskContext->reportDataArrived(bytes_transferred - data->last_bytes_transferred);
    data->last_bytes_transferred = bytes_transferred;

    // report actual fetched and requested data
    data->taskContext->reportDataHandled(fetched, requested);
}

std::string ostreeRefFromLayerItem(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string refspec = layer.info.channel + "/" + layer.info.id + "/" + layer.info.version + "/"
      + layer.info.arch.front() + "/" + layer.info.packageInfoV2Module;

    return refspec;
}

std::string ostreeRefSpecFromLayerItem(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string refspec = layer.repo + ":" + ostreeRefFromLayerItem(layer);
    return refspec;
}

std::string mergeGroupKey(const api::types::v1::RepositoryCacheLayersItem &layer)
{
    std::string arch;
    if (!layer.info.arch.empty()) {
        arch = layer.info.arch.front();
    }
    // Group modules by channel, ID, version, and architecture.
    return fmt::format("{}:{}/{}/{}", layer.info.channel, layer.info.id, layer.info.version, arch);
}

// Ready layers must belong to the same reference.
bool activeViewMatches(
  const std::vector<LayerItem> &layers,
  const std::optional<std::vector<api::types::v1::RepositoryCacheMergedItem>> &mergedItems,
  bool complete)
{
    if (layers.empty()) {
        return false;
    }
    std::vector<std::string> ready;
    for (const auto &layer : layers) {
        ready.push_back(layer.commit);
    }
    std::sort(ready.begin(), ready.end());
    if (mergedItems) {
        for (const auto &merged : *mergedItems) {
            if (merged.name != mergeGroupKey(layers.front()) || !merged.active.value_or(false)
                || merged.deleted.value_or(false)) {
                continue;
            }
            auto commits = merged.commits;
            std::sort(commits.begin(), commits.end());
            if (std::includes(ready.begin(), ready.end(), commits.begin(), commits.end())
                && (!complete || commits == ready)) {
                return true;
            }
        }
    }
    return std::any_of(layers.begin(), layers.end(), [&](const auto &layer) {
        return layer.active.value_or(false)
          && (layer.info.packageInfoV2Module == "binary"
              || layer.info.packageInfoV2Module == "runtime")
          && (!complete || layers.size() == 1);
    });
}

bool markSupersededMerged(const std::string &primaryCommit,
                          std::vector<api::types::v1::RepositoryCacheMergedItem> &merged)
{
    bool changed = false;
    for (auto &generation : merged) {
        if (generation.binaryCommit != primaryCommit || generation.active.value_or(false)
            || generation.deleted.value_or(false)) {
            continue;
        }
        generation.deleted = true;
        changed = true;
    }
    return changed;
}

std::string ostreeSpecFromReference(const package::Reference &ref,
                                    const std::optional<std::string> &repo = std::nullopt,
                                    std::string module = "binary") noexcept
{
    if (module == "binary") {
        module = "runtime";
    }

    auto spec = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/"
      + ref.arch.toString() + "/" + module;

    if (repo) {
        spec = repo.value() + ":" + spec;
    }
    return spec;
}

std::string ostreeSpecFromReferenceV2(const package::Reference &ref,
                                      const std::optional<std::string> &repo = std::nullopt,
                                      std::string module = "binary") noexcept
{
    auto ret = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/" + ref.arch.toString()
      + "/" + module;

    if (repo) {
        ret = repo.value() + ":" + ret;
    }
    return ret;
}

utils::error::Result<QString> commitDirToRepo(std::vector<GFile *> dirs, OstreeRepo *repo) noexcept
{
    Q_ASSERT(dirs.size() >= 1);
    Q_ASSERT(repo != nullptr);

    LINGLONG_TRACE("commit to ostree linglong repo");

    g_autoptr(GError) gErr = nullptr;
    utils::Transaction transaction;
    if (ostree_repo_prepare_transaction(repo, NULL, NULL, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_prepare_transaction {}", ptr_view(gErr)));
    }

    transaction.addRollBack([repo]() noexcept {
        g_autoptr(GError) gErr = nullptr;
        if (ostree_repo_abort_transaction(repo, nullptr, &gErr) == FALSE) {
            LogE("ostree_repo_abort_transaction {}", ptr_view(gErr));
        }
    });

    g_autoptr(OstreeMutableTree) mtree = ostree_mutable_tree_new();
    g_autoptr(OstreeRepoCommitModifier) modifier = nullptr;
    modifier =
      ostree_repo_commit_modifier_new(OSTREE_REPO_COMMIT_MODIFIER_FLAGS_CANONICAL_PERMISSIONS,
                                      nullptr,
                                      nullptr,
                                      nullptr);
    Q_ASSERT(modifier != nullptr);
    if (modifier == nullptr) {
        return LINGLONG_ERR("ostree_repo_commit_modifier_new return a nullptr");
    }

    for (auto *dir : dirs) {
        if (ostree_repo_write_directory_to_mtree(repo, dir, mtree, modifier, nullptr, &gErr)
            == FALSE) {
            return LINGLONG_ERR(
              fmt::format("ostree_repo_write_directory_to_mtree {}", ptr_view(gErr)));
        }
    }

    g_autoptr(GFile) file = nullptr;
    if (ostree_repo_write_mtree(repo, mtree, &file, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_mtree {}", ptr_view(gErr)));
    }

    g_autofree char *commit = nullptr;
    if (ostree_repo_write_commit(repo,
                                 nullptr,
                                 nullptr,
                                 nullptr,
                                 nullptr,
                                 OSTREE_REPO_FILE(file),
                                 &commit,
                                 NULL,
                                 &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_commit {}", ptr_view(gErr)));
    }

    if (ostree_repo_commit_transaction(repo, NULL, NULL, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_commit_transaction {}", ptr_view(gErr)));
    }
    transaction.commit();

    return commit;
}

utils::error::Result<void>
updateOstreeRepoConfig(OstreeRepo *repo,
                       const linglong::api::types::v1::RepoConfigV2 &config,
                       const QString &parent = "") noexcept
{
    LINGLONG_TRACE("update configuration");

    g_autoptr(GError) gErr = nullptr;

    g_auto(GStrv) remoteNames = ostree_repo_remote_list(repo, nullptr);

    // 删除全部仓库
    if (remoteNames != nullptr) {
        for (auto remoteName = remoteNames; *remoteName != nullptr; remoteName++) {
            if (ostree_repo_remote_change(repo,
                                          nullptr,
                                          OSTREE_REPO_REMOTE_CHANGE_DELETE,
                                          *remoteName,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          &gErr)
                == FALSE) {
                return LINGLONG_ERR(fmt::format("ostree_repo_remote_change {}", ptr_view(gErr)));
            }
        }
    }

    for (const auto &repoCfg : config.repos) {
        const std::string &remoteUrl = repoCfg.url + "/repos/" + repoCfg.name;
        g_autoptr(GVariant) options = NULL;
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&builder, "{sv}", "gpg-verify", g_variant_new_boolean(FALSE));
        // Decide http2 by the runtime libcurl version so the GOAWAY retry fix
        // (https://github.com/curl/curl/issues/11859) is taken into account.
        g_variant_builder_add(&builder,
                              "{sv}",
                              "http2",
                              g_variant_new_boolean(curlRuntimeSupportsHttp2()));
        // add contenturl to use mirrorlist
        if (repoCfg.mirrorEnabled.value_or(false)) {
            auto mirrorlist = std::string("mirrorlist=") + repoCfg.url + "/api/v2/mirrors/stable";
            if (repoCfg.region.has_value() && !repoCfg.region->empty()) {
                mirrorlist += "?region=" + *repoCfg.region;
            }
            g_variant_builder_add(&builder,
                                  "{sv}",
                                  "contenturl",
                                  g_variant_new_string(mirrorlist.c_str()));
        }
        options = g_variant_ref_sink(g_variant_builder_end(&builder));

        if (ostree_repo_remote_change(repo,
                                      nullptr,
                                      OSTREE_REPO_REMOTE_CHANGE_ADD,
                                      repoCfg.alias.value_or(repoCfg.name).c_str(),
                                      remoteUrl.c_str(),
                                      options,
                                      nullptr,
                                      &gErr)
            == FALSE) {
            return LINGLONG_ERR(fmt::format("ostree_repo_remote_change {}", ptr_view(gErr)));
        }
    }

    GKeyFile *configKeyFile = ostree_repo_get_config(repo);
    Q_ASSERT(configKeyFile != nullptr);

    g_key_file_set_string(configKeyFile, "core", "min-free-space-size", "600MB");
    if (!parent.isEmpty()) {
        QDir parentDir = parent;
        Q_ASSERT(parentDir.exists());
        g_key_file_set_string(configKeyFile, "core", "parent", parentDir.absolutePath().toUtf8());
    }

    if (ostree_repo_write_config(repo, configKeyFile, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_write_config {}", ptr_view(gErr)));
    }

    return LINGLONG_OK;
}

// Brings the persisted http2 option of every remote in line with the runtime
// libcurl version. Only writes when a remote differs, so existing installs
// regain HTTP/2 after upgrading to a fixed libcurl without extra I/O on every
// startup. Failures are logged and never block the repository open.
void reconcileHttp2Config(OstreeRepo *repo) noexcept
{
    g_autoptr(GError) gErr = nullptr;

    g_auto(GStrv) remoteNames = ostree_repo_remote_list(repo, nullptr);
    if (remoteNames == nullptr) {
        return;
    }

    const gboolean desired = curlRuntimeSupportsHttp2() ? TRUE : FALSE;

    GKeyFile *configKeyFile = ostree_repo_get_config(repo);
    if (configKeyFile == nullptr) {
        LogW("failed to get config for http2 reconcile");
        return;
    }

    bool changed = false;
    for (auto remoteName = remoteNames; *remoteName != nullptr; remoteName++) {
        gboolean http2 = FALSE;
        g_autoptr(GError) optionErr = nullptr;
        if (ostree_repo_get_remote_boolean_option(repo,
                                                  *remoteName,
                                                  "http2",
                                                  TRUE,
                                                  &http2,
                                                  &optionErr)
            == FALSE) {
            LogW("failed to read http2 option of remote {}: {}", *remoteName, ptr_view(optionErr));
            continue;
        }

        if (http2 == desired) {
            continue;
        }

        g_autofree char *group = g_strdup_printf("remote \"%s\"", *remoteName);
        g_key_file_set_boolean(configKeyFile, group, "http2", desired);
        changed = true;
    }

    if (!changed) {
        return;
    }

    if (ostree_repo_write_config(repo, configKeyFile, &gErr) == FALSE) {
        LogW("failed to write http2 reconcile config: {}", ptr_view(gErr));
    }
}

utils::error::Result<OstreeRepo *>
createOstreeRepo(const std::filesystem::path &location,
                 const linglong::api::types::v1::RepoConfigV2 &config,
                 const QString &parent = "") noexcept
{
    LINGLONG_TRACE(fmt::format("create ostree repo at {}", location));

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = nullptr;
    g_autoptr(OstreeRepo) ostreeRepo = nullptr;

    auto result = utils::ensureDirectory(location);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    repoPath = g_file_new_for_path(location.c_str());
    ostreeRepo = ostree_repo_new(repoPath);
    assert(ostreeRepo != nullptr);

    if (ostree_repo_create(ostreeRepo, OSTREE_REPO_MODE_BARE_USER_ONLY, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_create {}", ptr_view(gErr)));
    }

    result = updateOstreeRepoConfig(ostreeRepo, config, parent);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    return static_cast<OstreeRepo *>(g_steal_pointer(&ostreeRepo));
}

utils::error::Result<bool> semanticMatch(const package::FuzzyReference &fuzzy,
                                         const api::types::v1::PackageInfoV2 &record) noexcept
{
    LINGLONG_TRACE("semanticMatch");

    auto version = package::Version::parse(record.version);
    if (!version) {
        return LINGLONG_ERR(version);
    }

    auto arch = package::Architecture::parse(record.arch[0]);
    if (!arch) {
        return LINGLONG_ERR(arch);
    }

    auto reference = package::Reference::create(record.channel, record.id, *version, *arch);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }

    return reference->semanticMatch(fuzzy);
}

} // namespace

utils::error::Result<package::Reference> OSTreeRepo::clearReferenceLocal(
  const package::FuzzyReference &fuzzy, bool semanticMatching) const noexcept
{
    LINGLONG_TRACE("clear fuzzy reference locally");

    // NOTE: ignore channel, two packages with the same version but different channels are not
    // allowed to be installed
    repoCacheQuery query;
    query.id = fuzzy.id;
    query.deleted = false;
    query.state = LayerState::Ready;
    if (fuzzy.arch) {
        query.architecture = fuzzy.arch->toString();
    }
    const auto availablePackage = queryLocalLayers(query, true);
    if (availablePackage.empty()) {
        return LINGLONG_ERR("package not found:" + fuzzy.toString(),
                            utils::error::ErrorCode::AppNotFoundFromLocal);
    }

    utils::error::Result<linglong::api::types::v1::RepositoryCacheLayersItem> foundRef =
      LINGLONG_ERR("compatible layer not found", utils::error::ErrorCode::LayerCompatibilityError);
    for (const auto &ref : availablePackage) {
        if (fuzzy.version && !fuzzy.version->empty()) {
            if (!semanticMatching && ref.info.version == *fuzzy.version) {
                foundRef = ref;
                break;
            }

            if (semanticMatching) {
                auto pkgVer = linglong::package::Version::parse(ref.info.version);
                if (!pkgVer) {
                    LogE("internal error: broken data of repo cache: {}", ref.info.version);
                    return LINGLONG_ERR(pkgVer);
                }
                if (pkgVer->semanticMatch(*fuzzy.version)) {
                    foundRef = ref;
                    break;
                }
            }
            continue;
        }

        foundRef = ref;
        break;
    }

    if (!foundRef) {
        return LINGLONG_ERR(foundRef);
    }

    auto ref = package::Reference::fromPackageInfo(foundRef->info);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    LogD("clear fuzzy ref {} to {}", fuzzy.toString(), ref->toString());
    return ref;
}

utils::error::Result<api::types::v1::PackageInfoV2> RefMetaData::getPackageInfo() const noexcept
{
    LINGLONG_TRACE(fmt::format("getPackageInfo from rev {}", rev));

    if (packageInfoContent.empty()) {
        return LINGLONG_ERR("package info is not provided");
    }

    return utils::serialize::parsePackageInfo(packageInfoContent);
}

utils::error::Result<void> OSTreeRepo::removeOstreeRef(const std::string &remote,
                                                       const std::string &ref,
                                                       const std::string &commit) noexcept
{
    LINGLONG_TRACE("remove ostree refspec from repository");

    auto refspec = remote.empty() ? ref : remote + ":" + ref;

    g_autoptr(GError) gErr = nullptr;
    g_autofree char *rev{ nullptr };

    if (ostree_repo_resolve_rev_ext(this->ostreeRepo.get(),
                                    refspec.c_str(),
                                    FALSE,
                                    OstreeRepoResolveRevExtFlags::OSTREE_REPO_RESOLVE_REV_EXT_NONE,
                                    &rev,
                                    &gErr)) {
        if (commit != rev) {
            LogD("skip unset ref on mismatched commit");
            return LINGLONG_OK;
        }

        if (ostree_repo_set_ref_immediate(this->ostreeRepo.get(),
                                          remote.c_str(),
                                          ref.c_str(),
                                          nullptr,
                                          nullptr,
                                          &gErr)
            == FALSE) {
            return LINGLONG_ERR(fmt::format("ostree_repo_set_ref_immediate {}", ptr_view(gErr)));
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::removeOstreeRef(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    return this->removeOstreeRef(layer.repo, ostreeRefFromLayerItem(layer), layer.commit);
}

static utils::error::Result<bool> hasDeployment(const std::filesystem::path &directory)
{
    LINGLONG_TRACE("check deployment directory");
    std::error_code ec;
    const bool present = std::filesystem::is_directory(directory, ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory) {
        return LINGLONG_ERR("inspect deployment " + directory.string(), ec);
    }
    return present;
}

utils::error::Result<package::LayerDir>
OSTreeRepo::prepareLayerDirectory(const LayerItem &item) noexcept
{
    LINGLONG_TRACE("prepare module directory from an acquired commit");
    const auto directory = layerPath(item.commit);
    auto present = hasDeployment(directory);
    if (!present) {
        return LINGLONG_ERR(present);
    }
    if (*present) {
        return package::LayerDir{ directory };
    }
    return handleRepositoryUpdate(item);
}

utils::error::Result<package::LayerDir>
OSTreeRepo::handleRepositoryUpdate(const LayerItem &layer) noexcept
{
    std::string refspec = ostreeRefSpecFromLayerItem(layer);
    LINGLONG_TRACE(fmt::format("checkout {} from ostree repository to layers dir", refspec));

    const auto layerDir = layerPath(layer.commit);
    if (!layerDir.is_absolute()) {
        return LINGLONG_ERR(fmt::format("layer directory must be absolute: {}", layerDir));
    }

    std::error_code ec;
    std::filesystem::create_directories(layerDir.parent_path(), ec);
    if (ec) {
        return LINGLONG_ERR(
          fmt::format("failed to create layers directory {}", layerDir.parent_path()),
          ec);
    }

    // Directory presence signals a finished checkout, so publish only after checkout succeeds.
    // The repository write lock serializes checkouts, including retries after interruption.
    const auto staging = layerDir.parent_path() / ".checkout";
    std::filesystem::remove_all(staging, ec);
    if (ec) {
        return LINGLONG_ERR("clean interrupted layer checkout", ec);
    }

    int root = open("/", O_DIRECTORY);
    auto _ = utils::finally::finally([root]() {
        close(root);
    });

    const auto path = staging.relative_path();
    g_autoptr(GError) gErr = nullptr;
    if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                nullptr,
                                root,
                                path.c_str(),
                                layer.commit.c_str(),
                                nullptr,
                                &gErr)
        == FALSE) {
        return LINGLONG_ERR(
          fmt::format("ostree_repo_checkout_at {} {}", path.string(), ptr_view(gErr)));
    }

    std::filesystem::remove_all(layerDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove layer directory {}", layerDir), ec);
    }
    std::filesystem::rename(staging, layerDir, ec);
    if (ec) {
        return LINGLONG_ERR("publish layer checkout", ec);
    }
    return package::LayerDir{ layerDir };
}

std::filesystem::path OSTreeRepo::ostreeRepoDir() const noexcept
{
    return repoDir / "repo";
}

std::filesystem::path OSTreeRepo::cacheFilePath() const noexcept
{
    return repoDir / "states.json";
}

std::filesystem::path OSTreeRepo::configFilePath() const noexcept
{
    return repoDir / "config.yaml";
}

OSTreeRepo::OSTreeRepo(std::filesystem::path path) noexcept
    : repoDir(std::move(path))
{
}

utils::error::Result<void>
OSTreeRepo::openExisting(api::types::v1::RepoConfigV2 persistedConfig) noexcept
{
    LINGLONG_TRACE("open existing repo");

    auto opened = openOstree();
    if (!opened) {
        return LINGLONG_ERR(opened);
    }

    auto result = loadCache();
    if (!result) {
        return LINGLONG_ERR(result);
    }

    this->cfg = std::move(persistedConfig);
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::openOstree() noexcept
{
    LINGLONG_TRACE("open ostree repository");

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = nullptr;
    g_autoptr(OstreeRepo) ostreeRepo = nullptr;

    repoPath = g_file_new_for_path(ostreeRepoDir().c_str());
    ostreeRepo = ostree_repo_new(repoPath);

    if (ostree_repo_open(ostreeRepo, nullptr, &gErr) == FALSE) {
        return LINGLONG_ERR(fmt::format("open ostree repo failed: {}", ptr_view(gErr)));
    }
    this->ostreeRepo.reset(static_cast<OstreeRepo *>(g_steal_pointer(&ostreeRepo)));
    reconcileHttp2Config(this->ostreeRepo.get());
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::createNew(api::types::v1::RepoConfigV2 initialConfig) noexcept
{
    LINGLONG_TRACE("create new repo");

    std::error_code ec;
    const auto ostreeExists = std::filesystem::exists(ostreeRepoDir(), ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect ostree repository", ec);
    }
    if (ostreeExists) {
        return LINGLONG_ERR("ostree repository already exists");
    }

    const auto cacheExists = std::filesystem::exists(cacheFilePath(), ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect repository cache", ec);
    }
    if (cacheExists) {
        return LINGLONG_ERR("repository cache already exists");
    }

    auto result = createOstreeRepo(ostreeRepoDir(), initialConfig);
    if (!result) {
        return LINGLONG_ERR(fmt::format("create ostree repo failed: {}", result.error()));
    }
    this->ostreeRepo.reset(*result);
    reconcileHttp2Config(this->ostreeRepo.get());

    auto cacheCreated = createCache(initialConfig);
    if (!cacheCreated) {
        return LINGLONG_ERR(cacheCreated);
    }

    this->cfg = std::move(initialConfig);
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::loadCache() noexcept
{
    LINGLONG_TRACE("load repository cache");
    this->cache = std::make_unique<RepoCache>(cacheFilePath());
    auto result = this->cache->load();
    if (!result) {
        return LINGLONG_ERR(result);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::reloadCache() noexcept
{
    LINGLONG_TRACE("reload repository cache at a task boundary");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    return cache->load();
}

utils::error::Result<void>
OSTreeRepo::createCache(const api::types::v1::RepoConfigV2 &initialConfig) noexcept
{
    LINGLONG_TRACE("create repository cache");
    this->cache = std::make_unique<RepoCache>(cacheFilePath());
    auto initialized = this->cache->initialize(initialConfig);
    if (!initialized) {
        return LINGLONG_ERR(initialized);
    }
    return cache->commit();
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::scanOstreeLayers() noexcept
{
    LINGLONG_TRACE("scan layers from ostree repository");
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refs = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("list refs: {}", ptr_view(gErr)));
    }

    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    std::vector<std::pair<std::string, std::string>> sortedRefs;
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        sortedRefs.emplace_back(static_cast<const char *>(key), static_cast<const char *>(value));
    }

    // Keep the first module refspec as the source of each commit, independent of hash order.
    std::sort(sortedRefs.begin(), sortedRefs.end());

    std::set<std::string> seenCommits;
    std::vector<LayerItem> layers;
    for (const auto &[refspec, commitID] : sortedRefs) {
        auto branch = std::string_view(refspec);
        auto repo = std::string("local");
        const auto separator = branch.find(':');
        if (separator != std::string_view::npos) {
            repo = branch.substr(0, separator);
            branch.remove_prefix(separator + 1);
        }
        if (common::strings::split(branch, '/').size() != 5) {
            continue;
        }
        if (!seenCommits.insert(commitID).second) {
            continue;
        }

        g_autoptr(GFile) layerRoot = nullptr;
        g_autofree char *commit = nullptr;
        g_clear_error(&gErr);
        if (!ostree_repo_read_commit(ostreeRepo.get(),
                                     commitID.c_str(),
                                     &layerRoot,
                                     &commit,
                                     nullptr,
                                     &gErr)) {
            return LINGLONG_ERR(fmt::format("read commit {}: {}", commitID, ptr_view(gErr)));
        }
        g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRoot, "info.json");
        g_autofree gchar *content = nullptr;
        g_clear_error(&gErr);
        if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &gErr)) {
            return LINGLONG_ERR(
              fmt::format("read info.json from {}: {}", commitID, ptr_view(gErr)));
        }
        auto info = utils::serialize::parsePackageInfo(content);
        if (!info) {
            return LINGLONG_ERR(fmt::format("parse info.json from {}", commitID), info);
        }

        LayerItem item{ .commit = commitID,
                        .deleted = false,
                        .info = std::move(*info),
                        .repo = std::move(repo) };
        layers.push_back(std::move(item));
    }
    return layers;
}

utils::error::Result<std::unique_ptr<OSTreeRepo>>
OSTreeRepo::loadFromPath(std::filesystem::path repoRoot) noexcept
{
    LINGLONG_TRACE(fmt::format("load repo from {}", repoRoot));

    // To avoid glib start thread
    // set GIO_USE_VFS to local and GVFS_REMOTE_VOLUME_MONITOR_IGNORE to 1
    utils::EnvironmentVariableGuard gioGuard{ "GIO_USE_VFS", "local" };
    utils::EnvironmentVariableGuard gvfsGuard{ "GVFS_REMOTE_VOLUME_MONITOR_IGNORE", "1" };

    std::error_code ec;
    if (!std::filesystem::exists(repoRoot, ec)) {
        if (ec) {
            return LINGLONG_ERR("cannot inspect repo path", ec);
        }
        return LINGLONG_ERR("repo path doesn't exist");
    }

    auto persistedConfig = linglong::repo::loadConfig(repoRoot / "config.yaml");
    if (!persistedConfig) {
        return LINGLONG_ERR("failed to load config", persistedConfig);
    }

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(std::move(repoRoot)));
    auto err = repo->openExisting(std::move(*persistedConfig));
    if (!err) {
        return LINGLONG_ERR(err);
    }

    return repo;
}

utils::error::Result<std::unique_ptr<OSTreeRepo>> OSTreeRepo::loadOrCreate(
  std::filesystem::path repoRoot, api::types::v1::RepoConfigV2 initialConfig) noexcept
{
    LINGLONG_TRACE(fmt::format("load or create repo at {}", repoRoot));
    RepositoryWriteLock writeLock(repoRoot);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    utils::EnvironmentVariableGuard gioGuard{ "GIO_USE_VFS", "local" };
    utils::EnvironmentVariableGuard gvfsGuard{ "GVFS_REMOTE_VOLUME_MONITOR_IGNORE", "1" };

    std::error_code ec;
    if (!std::filesystem::exists(repoRoot, ec)) {
        if (ec) {
            return LINGLONG_ERR("cannot inspect repo path", ec);
        }
        return LINGLONG_ERR("repo path doesn't exist");
    }
    const auto ostreeExists = std::filesystem::exists(repoRoot / "repo", ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect ostree repository", ec);
    }
    const auto cacheExists = std::filesystem::exists(repoRoot / "states.json", ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect repository cache", ec);
    }

    if (!ostreeExists && cacheExists) {
        return LINGLONG_ERR("repository cache exists but its OSTree repository is missing");
    }

    auto repoConfig = linglong::repo::loadConfig(repoRoot / "config.yaml");
    if (!repoConfig) {
        LogW("failed to load repository config, trying cache config: {}", repoConfig.error());
    }

    std::optional<api::types::v1::RepoConfigV2> cacheConfig;
    if (cacheExists && !repoConfig) {
        auto result = RepoCache::loadConfig(repoRoot / "states.json");
        if (result) {
            cacheConfig = std::move(*result);
        } else {
            LogW("failed to load config from repository cache: {}", result.error());
        }
    }

    if (ostreeExists && !repoConfig && !cacheConfig) {
        return LINGLONG_ERR("existing repository has no recoverable configuration");
    }

    auto repo = std::unique_ptr<OSTreeRepo>(new OSTreeRepo(std::move(repoRoot)));
    repo->cfg = repoConfig.value_or(cacheConfig.value_or(initialConfig));
    auto validated = validateConfig(repo->cfg);
    if (!validated) {
        return LINGLONG_ERR("invalid repo config", validated);
    }

    if (!ostreeExists) {
        auto created = repo->createNew(repo->cfg);
        if (!created) {
            return LINGLONG_ERR(created);
        }
    } else {
        auto opened = repo->openOstree();
        if (!opened) {
            return LINGLONG_ERR(opened);
        }

        auto layout = detail::migrateLegacyLayout(repo->ostreeRepo.get(), repo->repoDir, repo->cfg);
        if (!layout) {
            return LINGLONG_ERR(layout);
        }

        auto initialized =
          cacheExists ? repo->loadOrMigrate(writeLock) : repo->recoverCache(writeLock, repo->cfg);
        if (!initialized) {
            return LINGLONG_ERR(initialized);
        }
    }

    if (!repoConfig) {
        auto result = saveConfig(repo->cfg, repo->configFilePath());
        if (!result) {
            return LINGLONG_ERR(fmt::format("save config failed: {}", result.error()));
        }
    }

    // Record the Linyaps version after successfully opening or creating the repository.
    // The state schema version is tracked independently in states.json.
    auto marked = utils::writeFile(repo->repoDir / ".version", LINGLONG_VERSION);
    if (!marked) {
        LogW("cannot update repository layout marker: {}", marked.error());
    }

    return repo;
}

const api::types::v1::RepoConfigV2 &OSTreeRepo::getConfig() const noexcept
{
    return cfg;
}

api::types::v1::RepoConfigV2 OSTreeRepo::getOrderedConfig() const noexcept
{
    auto orderCfg = this->cfg;
    orderCfg.repos = repo::getPrioritySortedRepos(this->cfg);
    return orderCfg;
}

std::vector<std::vector<api::types::v1::Repo>> OSTreeRepo::getPriorityGroupedRepos() const noexcept
{
    return repo::getPriorityGroupedRepos(this->cfg);
}

/*
 * @brief Get the repo by repo alias.
 * @param alias the alias of the repo
 * @return repo
 */
utils::error::Result<api::types::v1::Repo>
OSTreeRepo::getRepoByAlias(const std::string &alias) const noexcept
{
    LINGLONG_TRACE("get repo by alias")
    auto repo = this->cfg.repos;
    if (repo.empty()) {
        return LINGLONG_ERR("no repo found");
    }
    auto it = std::find_if(repo.begin(), repo.end(), [&alias](const api::types::v1::Repo &repo) {
        return repo.alias.value_or(repo.name) == alias;
    });
    if (it == repo.end()) {
        return LINGLONG_ERR("no repo found");
    }
    return *it;
}

utils::error::Result<void> OSTreeRepo::setConfig(const api::types::v1::RepoConfigV2 &cfg) noexcept
{
    LINGLONG_TRACE("set config");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }
    LogD("set config: {}", nlohmann::json(cfg).dump());

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    LogI("save config to disk");
    auto result = saveConfig(cfg, configFilePath());
    if (!result) {
        return LINGLONG_ERR(result);
    }
    transaction.addRollBack([this]() noexcept {
        auto result = saveConfig(this->cfg, configFilePath());
        if (!result) {
            LogE("{}", result.error());
        }
    });
    LogI("update ostree repo config");
    result = updateOstreeRepoConfig(this->ostreeRepo.get(), cfg);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    transaction.addRollBack([this]() noexcept {
        auto result = updateOstreeRepoConfig(this->ostreeRepo.get(), this->cfg);
        if (!result) {
            LogE("{}", result.error());
        }
    });
    LogI("update repository cache config");
    if (auto ret = this->cache->updateConfig(cfg); !ret) {
        return LINGLONG_ERR(ret);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }
    this->cfg = cfg;

    transaction.commit();

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::importLayerDir(const package::LayerDir &dir,
                                                      std::vector<std::filesystem::path> overlays,
                                                      LayerView *view) noexcept
{
    LINGLONG_TRACE("import layer dir");
    return importLayerDirs({ { dir, std::move(overlays) } }, view);
}

utils::error::Result<void> OSTreeRepo::importLayerDirs(const std::vector<LayerImport> &layers,
                                                       LayerView *view) noexcept
{
    LINGLONG_TRACE("import modules of one reference");
    if (layers.empty()) {
        return LINGLONG_ERR("no modules to import");
    }
    // Validate the complete request before replacing or staging any layer.
    std::optional<package::Reference> reference;
    std::vector<std::string> modules;
    for (const auto &source : layers) {
        auto info = source.directory.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        auto ref = package::Reference::fromPackageInfo(*info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        if (reference && *reference != *ref) {
            return LINGLONG_ERR("module batch must belong to one reference");
        }
        reference = *ref;
        if (std::find(modules.begin(), modules.end(), info->packageInfoV2Module) != modules.end()) {
            return LINGLONG_ERR("duplicate module in import request");
        }
        modules.push_back(info->packageInfoV2Module);
    }
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    std::vector<LayerItem> items;
    for (const auto &source : layers) {
        auto item = importLayer(writeLock, source.directory, source.overlays);
        if (!item) {
            return LINGLONG_ERR(item);
        }

        items.push_back(std::move(*item));
    }

    g_autoptr(GError) error = nullptr;
    if (!ostree_repo_prepare_transaction(ostreeRepo.get(), nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("prepare imported module refs: {}", ptr_view(error)));
    }
    transaction.addRollBack([this]() noexcept {
        g_autoptr(GError) error = nullptr;
        if (!ostree_repo_abort_transaction(ostreeRepo.get(), nullptr, &error)) {
            LogE("abort imported module refs: {}", ptr_view(error));
        }
    });

    // Publish recoverable module refs only after the entire batch is Ready.
    for (const auto &item : items) {
        const auto branch = ostreeRefFromLayerItem(item);
        ostree_repo_transaction_set_ref(ostreeRepo.get(),
                                        item.repo.c_str(),
                                        branch.c_str(),
                                        item.commit.c_str());
    }

    auto completed = commitLayers(writeLock, std::move(items), view);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }

    if (!ostree_repo_commit_transaction(ostreeRepo.get(), nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("commit imported module refs: {}", ptr_view(error)));
    }

    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<LayerItem>
OSTreeRepo::importLayer(const RepositoryWriteLock &writeLock,
                        const package::LayerDir &dir,
                        std::vector<std::filesystem::path> overlays) noexcept
{
    LINGLONG_TRACE("acquire imported module");
    if (!dir.valid()) {
        return LINGLONG_ERR(fmt::format("invalid layer directory {}", dir.path()));
    }

    auto info = dir.info();
    if (!info) {
        return LINGLONG_ERR(info);
    }

    auto reference = package::Reference::fromPackageInfo(*info);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }

    overlays.insert(overlays.begin(), dir.path());

    std::vector<GFile *> dirs;
    auto cleanRes = utils::finally::finally([&dirs] {
        std::for_each(dirs.begin(), dirs.end(), [](GFile *file) {
            g_object_unref(file);
        });
    });

    for (const auto &overlay : overlays) {
        auto *gFile = g_file_new_for_path(overlay.c_str());
        if (gFile == nullptr) {
            return LINGLONG_ERR(fmt::format("g_file_new_for_path {} failed", overlay));
        }
        dirs.push_back(gFile);
    }

    // NOTE: we save repo info in cache, if import a local layer dir, set repo to 'local'
    auto commitID = commitDirToRepo(dirs, this->ostreeRepo.get());
    if (!commitID) {
        return LINGLONG_ERR(commitID);
    }

    const auto commit = commitID->toStdString();
    g_autoptr(GError) error = nullptr;
    g_autoptr(GFile) layerRoot = nullptr;
    g_autofree char *resolvedCommit = nullptr;
    if (!ostree_repo_read_commit(ostreeRepo.get(),
                                 commit.c_str(),
                                 &layerRoot,
                                 &resolvedCommit,
                                 nullptr,
                                 &error)) {
        return LINGLONG_ERR(
          fmt::format("cannot read imported commit {}: {}", commit, ptr_view(error)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRoot, "info.json");
    g_autofree char *content = nullptr;
    if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("cannot read imported metadata: {}", ptr_view(error)));
    }
    auto committedInfo = utils::serialize::parsePackageInfo(content);
    if (!committedInfo) {
        return LINGLONG_ERR(committedInfo);
    }
    if (committedInfo->id != info->id || committedInfo->version != info->version
        || committedInfo->channel != info->channel || committedInfo->arch != info->arch
        || committedInfo->packageInfoV2Module != info->packageInfoV2Module) {
        return LINGLONG_ERR("imported metadata does not match the source module");
    }

    api::types::v1::RepositoryCacheLayersItem item;

    item.commit = resolvedCommit;
    item.info = std::move(*committedInfo);
    item.repo = "local";

    // Reuse identical content without checking out over a directory a container may use.
    auto known = cache->queryLayerItem({});
    auto identical = std::find_if(known.begin(), known.end(), [&](const auto &candidate) {
        return candidate.commit == item.commit;
    });
    if (identical != known.end() && identical->state == LayerState::Removing) {
        return LINGLONG_ERR("identical commit is being removed; finish cleanup before importing");
    }

    std::vector<LayerItem> superseded;
    for (auto old : getRefItems(*reference)) {
        if (old.info.packageInfoV2Module == info->packageInfoV2Module && old.commit != item.commit
            && !isReady(old) && !old.deleted.value_or(false)) {
            old.deleted = true;
            old.active = false;
            old.state = LayerState::Removing;
            superseded.push_back(std::move(old));
        }
    }
    if (!superseded.empty()) {
        auto retired = cache->updateLayerItems(superseded);
        if (!retired) {
            return LINGLONG_ERR(retired);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
    }

    if (identical != known.end()) {
        item = *identical;
        auto deployed = hasDeployment(layerPath(item.commit));
        if (!deployed) {
            return LINGLONG_ERR(deployed);
        }
        if (isReady(item)) {
            if (!*deployed) {
                auto restored = handleRepositoryUpdate(item);
                if (!restored) {
                    return LINGLONG_ERR(restored);
                }
            }
            return item;
        }

        item.active = false;
        item.deleted = false;
        item.state = identical->state == LayerState::Ready && *deployed ? LayerState::Merging
                                                                        : LayerState::CheckingOut;
        auto updated = cache->updateLayerItems({ item });
        if (!updated) {
            return LINGLONG_ERR(updated);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
        return checkoutLayer(writeLock, std::move(item));
    }

    auto staged = this->stageLayer(writeLock, item);
    if (!staged) {
        return LINGLONG_ERR(staged);
    }

    return checkoutLayer(writeLock, std::move(*staged));
}

[[nodiscard]] utils::error::Result<void> OSTreeRepo::push(const package::Reference &reference,
                                                          const std::string &module) const noexcept
{
    const auto &defaultRepo = getDefaultRepo();
    return pushToRemote(defaultRepo.name, defaultRepo.url, reference, module);
}

utils::error::Result<void> OSTreeRepo::pushToRemote(const std::string &remoteRepo,
                                                    const std::string &url,
                                                    const package::Reference &reference,
                                                    const std::string &module) const noexcept
{
    LINGLONG_TRACE(fmt::format("push {}", reference.toString()));
    auto layerDir = this->getLayerDir(reference, module);
    if (!layerDir) {
        return LINGLONG_ERR("layer not found", layerDir);
    }
    auto env = QProcessEnvironment::systemEnvironment();
    auto client = this->createClientV2(url);

    // 登录认证
    auto envUsername = env.value("LINGLONG_USERNAME").toUtf8();
    auto envPassword = env.value("LINGLONG_PASSWORD").toUtf8();
    request_auth_t auth;
    auth.username = envUsername.data();
    auth.password = envPassword.data();
    auto signRes = client->signIn(&auth);
    if (!signRes) {
        return LINGLONG_ERR("sign error");
    }
    if (signRes->code != 200) {
        const auto *msg = signRes->msg ? signRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("sign error({}): {}", auth.username, msg));
    }
    auto *token = signRes->data->token;
    // 创建上传任务
    schema_new_upload_task_req_t newTaskReq;
    auto refStr = ostreeSpecFromReferenceV2(reference, std::nullopt, module);
    newTaskReq.ref = const_cast<char *>(refStr.c_str());
    newTaskReq.repo_name = const_cast<char *>(remoteRepo.c_str());
    auto newTaskRes = client->newUploadTaskID(token, &newTaskReq);
    if (!newTaskRes) {
        return LINGLONG_ERR("create task error");
    }
    if (newTaskRes->code != 200) {
        auto msg = newTaskRes->msg ? newTaskRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("create task error: {}", msg));
    }
    auto *taskID = newTaskRes->data->id;

    // 上传tar文件
    const QTemporaryDir tmpDir;
    if (!tmpDir.isValid()) {
        return LINGLONG_ERR(tmpDir.errorString().toStdString());
    }

    const auto tarFileName = fmt::format("{}.tgz", reference.id);
    const QString tarFilePath =
      QDir::cleanPath(tmpDir.filePath(QString::fromStdString(tarFileName)));
    auto tarStdout =
      utils::Cmd("tar").exec({ "-zcf", tarFilePath.toStdString(), "-C", layerDir->path(), "." });
    if (!tarStdout) {
        return LINGLONG_ERR(tarStdout);
    }

    // 上传文件, 原来的binary_t需要将文件存储到内存，对大文件上传不友好，改为存储文件名
    // 底层改用 curl_mime_filedata 替换 curl_mime_data
    auto filepath = tarFilePath.toUtf8();
    binary_t binary;
    binary.filepath = filepath.data();
    binary.filename = const_cast<char *>(tarFileName.data());
    auto uploadTaskRes = client->uploadTaskFile(token, taskID, &binary);
    if (!uploadTaskRes) {
        return LINGLONG_ERR(fmt::format("upload file error({})", taskID));
    }
    if (uploadTaskRes->code != 200) {
        const auto *msg =
          uploadTaskRes->msg ? uploadTaskRes->msg : "cannot send request to remote server";
        return LINGLONG_ERR(fmt::format("upload file error({}): {}", taskID, msg));
    }
    // 查询任务状态
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        auto uploadInfo = client->uploadTaskInfo(token, taskID);
        if (!uploadInfo) {
            return LINGLONG_ERR(fmt::format("get upload info error({})", taskID));
        }
        if (uploadInfo->code != 200) {
            auto msg = uploadInfo->msg ? uploadInfo->msg : "cannot send request to remote server";
            return LINGLONG_ERR(fmt::format("get upload info error({}): {}", taskID, msg));
        }

        LogI("pushing {}/{} status: {}", reference.toString(), module, uploadInfo->data->status);
        if (std::string(uploadInfo->data->status) == "complete") {
            return LINGLONG_OK;
        }
        if (std::string(uploadInfo->data->status) == "failed") {
            return LINGLONG_ERR(fmt::format("An error occurred on the remote server({})", taskID));
        }
    }
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::remove(
  const package::Reference &ref, const std::vector<std::string> &modules, RemoveMode mode) noexcept
{
    LINGLONG_TRACE(fmt::format("remove {}", ref.toString()));
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    if (std::all_of(modules.begin(), modules.end(), [](const auto &module) {
            return module.empty();
        })) {
        return std::vector<LayerItem>{};
    }

    auto refItems = getRefItems(ref);
    std::vector<LayerItem> items;
    for (auto item : refItems) {
        const auto &module = item.info.packageInfoV2Module;
        bool selected = std::find(modules.begin(), modules.end(), module) != modules.end();
        if (!selected && module == "runtime"
            && std::find(modules.begin(), modules.end(), "binary") != modules.end()) {
            selected = std::none_of(refItems.begin(), refItems.end(), [](const auto &candidate) {
                return candidate.info.packageInfoV2Module == "binary";
            });
        }
        if (selected) {
            items.push_back(std::move(item));
        }
    }
    if (items.empty()) {
        return LINGLONG_ERR("layer not found");
    }

    auto removed = removeLayers(writeLock, std::move(items), mode);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    transaction.commit();
    return std::move(*removed);
}

utils::error::Result<std::vector<LayerItem>>
OSTreeRepo::remove(const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    return remove(std::vector<LayerItem>{ item });
}

utils::error::Result<std::vector<LayerItem>>
OSTreeRepo::remove(const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("remove retained layers");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    std::map<std::string, std::vector<LayerItem>> groups;
    for (const auto &item : items) {
        groups[mergeGroupKey(item)].push_back(item);
    }

    std::vector<LayerItem> removedItems;
    for (auto &[name, group] : groups) {
        auto removed = removeLayers(writeLock, std::move(group), RemoveMode::Immediate);
        if (!removed) {
            return LINGLONG_ERR(removed);
        }
        for (auto &item : *removed) {
            removedItems.push_back(std::move(item));
        }
    }
    transaction.commit();
    return removedItems;
}

utils::error::Result<void> OSTreeRepo::removeLayer(const RepositoryWriteLock &writeLock,
                                                   const LayerItem &item) noexcept
{
    LINGLONG_TRACE("remove layer under repository lock");

    auto removed = removeLayers(writeLock, { item }, RemoveMode::Immediate);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    return LINGLONG_OK;
}

utils::error::Result<std::vector<LayerItem>> OSTreeRepo::removeLayers(
  const RepositoryWriteLock &writeLock, std::vector<LayerItem> items, RemoveMode mode) noexcept
{
    LINGLONG_TRACE("remove layers under repository lock");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    if (items.empty()) {
        return std::vector<LayerItem>{};
    }

    if (std::any_of(items.begin(), items.end(), [](const auto &item) {
            return item.deleted.value_or(false);
        })) {
        const auto current = cache->queryLayerItem({});
        items.erase(std::remove_if(
                      items.begin(),
                      items.end(),
                      [&](const auto &item) {
                          if (!item.deleted.value_or(false)) {
                              return false;
                          }
                          auto found =
                            std::find_if(current.begin(), current.end(), [&](const auto &record) {
                                return sameLayer(record, item);
                            });
                          // A retained commit may have been reused since the cleanup snapshot was
                          // taken.
                          return found != current.end() && !found->deleted.value_or(false);
                      }),
                    items.end());
        if (items.empty()) {
            return LayerView{};
        }
    }

    const auto &info = items.front().info;
    auto reference = package::Reference::fromPackageInfo(info);
    const auto preferred = reference ? getDefaultView(*reference) : LayerView{};

    for (auto &item : items) {
        item.deleted = true;
        item.active = false;
        if (mode != RemoveMode::Deferred) {
            item.state = LayerState::Removing;
        }
    }

    auto marked = cache->updateLayerItems(items);
    if (!marked) {
        return LINGLONG_ERR(marked);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    auto remaining = reference ? getReadyView(*reference)
                               : cache->queryLayerItem({ .id = info.id,
                                                         .channel = info.channel,
                                                         .version = info.version,
                                                         .deleted = false,
                                                         .architecture = info.arch.front(),
                                                         .state = LayerState::Ready });
    for (const auto &item : preferred) {
        if (std::none_of(items.begin(), items.end(), [&](const auto &removed) {
                return removed.commit == item.commit;
            })) {
            remaining.erase(std::remove_if(remaining.begin(),
                                           remaining.end(),
                                           [&](const auto &candidate) {
                                               return candidate.info.packageInfoV2Module
                                                 == item.info.packageInfoV2Module;
                                           }),
                            remaining.end());
            remaining.push_back(item);
        }
    }

    // Remember whether this removal replaces an Active merge before invalidating it.
    const auto activeMerged = cache->findActiveMerged(mergeGroupKey(items.front()));
    const bool replacesActive =
      activeMerged && std::any_of(items.begin(), items.end(), [&](const auto &item) {
          return std::find(activeMerged->commits.begin(), activeMerged->commits.end(), item.commit)
            != activeMerged->commits.end();
      });

    auto merged = ensureMerged(writeLock, remaining);
    if (!merged) {
        return LINGLONG_ERR(merged);
    }

    std::optional<package::Reference> refToPublish;
    if (replacesActive && !remaining.empty()) {
        auto ref = package::Reference::fromPackageInfo(remaining.front().info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        refToPublish = std::move(*ref);
    }

    auto invalidated = cache->markMergedDeleted(items);
    if (!invalidated) {
        return LINGLONG_ERR(invalidated);
    }
    committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    if (info.kind == "app") {
        auto unexported = unexportAppEntries(getEntriesDir(), items);
        if (!unexported) {
            return LINGLONG_ERR(unexported);
        }
    }

    if (mode != RemoveMode::Deferred) {
        for (const auto &item : items) {
            auto removed = finishRemovingLayer(writeLock, item);
            if (!removed) {
                return LINGLONG_ERR(removed);
            }
        }
    }

    if (refToPublish) {
        auto published =
          publishReference(writeLock, *refToPublish, *merged, std::nullopt, remaining);
        if (!published) {
            return LINGLONG_ERR(published);
        }
    }

    if (mode != RemoveMode::Deferred) {
        // Retain the batch until physical cleanup and any republication have succeeded.
        auto deleted = cache->deleteLayerItems(items);
        if (!deleted) {
            return LINGLONG_ERR(deleted);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
    }

    if (info.kind == "app") {
        updateSharedInfo();
    }

    if (mode == RemoveMode::Deferred) {
        // Entries are withdrawn, but callers must retain runtime caches with the content.
        return std::vector<LayerItem>{};
    }
    return items;
}

utils::error::Result<void> OSTreeRepo::finishRemovingLayer(const RepositoryWriteLock &writeLock,
                                                           const LayerItem &item) noexcept
{
    LINGLONG_TRACE("finish removing layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    if (item.state != LayerState::Removing || !item.deleted.value_or(false)) {
        return LINGLONG_ERR("layer has not entered removal");
    }

    auto signs = unexportLayerSignData(getEntriesDir(), item);
    if (!signs) {
        return LINGLONG_ERR(signs);
    }

    auto removed = undeployedLayer(item);
    if (!removed) {
        return LINGLONG_ERR(removed);
    }
    auto res = removeOstreeRef(item);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    return LINGLONG_OK;
}

utils::error::Result<std::optional<LayerItem>>
OSTreeRepo::handleLocalLayerState(const RepositoryWriteLock &writeLock,
                                  const package::Reference &ref,
                                  const std::string &module) noexcept
{
    LINGLONG_TRACE("handle pulled layer state");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto existing = getRefModuleItem(ref, module);
    if (!existing && module == "binary") {
        existing = getRefModuleItem(ref, "runtime");
    }
    if (!existing) {
        return std::optional<LayerItem>{};
    }

    auto item = std::move(*existing);
    if (!item.state) {
        return LINGLONG_ERR("missing layer state");
    }
    switch (*item.state) {
    case LayerState::Removing: {
        auto result = removeLayer(writeLock, item);
        if (!result) {
            return LINGLONG_ERR(result);
        }
        return std::optional<LayerItem>{};
    }
    case LayerState::CheckingOut:
    case LayerState::Merging:
    case LayerState::Ready: {
        if (item.deleted.value_or(false)) {
            item.deleted = false;
            auto updated = cache->updateLayerItems({ item });
            if (!updated) {
                return LINGLONG_ERR(updated);
            }

            auto committed = cache->commit();
            if (!committed) {
                return LINGLONG_ERR(committed);
            }
        }

        return std::optional<LayerItem>{ std::move(item) };
    }
    }
    return LINGLONG_ERR("invalid layer state");
}

utils::error::Result<void> OSTreeRepo::undeployedLayer(const std::string &commit) noexcept
{
    LINGLONG_TRACE(fmt::format("undeployed layer {}", commit));

    const auto layerPath = this->layerPath(commit);
    std::error_code ec;
    const auto layerStatus = std::filesystem::symlink_status(layerPath, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return LINGLONG_ERR(fmt::format("failed to get status of layer dir {}", layerPath), ec);
    }
    if (!std::filesystem::exists(layerStatus)) {
        LogW("layer dir {} not found, skip remove", layerPath.string());
        return LINGLONG_OK;
    }

    // In older versions, LINGLONG_ROOT/layers/<commit> was a symlink into the pre-1.7 layer
    // layout (layers/<channel>/<id>/<version>/<arch>/<module>). The target must be resolved
    // before remove_all() deletes the link itself.
    std::filesystem::path legacyTarget;
    if (std::filesystem::is_symlink(layerStatus)) {
        legacyTarget = std::filesystem::read_symlink(layerPath, ec);
        if (ec) {
            LogW("failed to read legacy symlink {}: {}", layerPath.string(), ec.message());
            legacyTarget.clear();
        }
    }

    std::filesystem::remove_all(layerPath, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove layer dir {}", layerPath), ec);
    }

    if (legacyTarget.empty()) {
        return LINGLONG_OK;
    }

    const auto layersDir = layerPath.parent_path().lexically_normal();
    const auto legacyDir =
      (legacyTarget.is_absolute() ? legacyTarget : layersDir / legacyTarget).lexically_normal();

    // Only clean up targets inside the layers directory.
    const auto relative = legacyDir.lexically_relative(layersDir);
    if (relative.empty() || relative == "." || *relative.begin() == "..") {
        LogW("skip legacy cleanup outside of {}: {}", layersDir.string(), legacyTarget.string());
        return LINGLONG_OK;
    }

    std::error_code cleanupEc;
    std::filesystem::remove_all(legacyDir, cleanupEc);
    if (cleanupEc) {
        LogW("failed to remove legacy layer dir {}: {}", legacyDir.string(), cleanupEc.message());
        return LINGLONG_OK;
    }

    // Prune empty parent directories until one is not empty.
    for (auto dir = legacyDir.parent_path(); dir != layersDir; dir = dir.parent_path()) {
        std::error_code pruneEc;
        if (!std::filesystem::remove(dir, pruneEc)) {
            break;
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::undeployedLayer(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    return this->undeployedLayer(layer.commit);
}

// clean all checkout files and refs/objects from ostree repo but reserved items
utils::error::Result<void> OSTreeRepo::clean(const LayerView &reserved) noexcept
{
    LINGLONG_TRACE("clean repository");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    auto isReserved = [&](const std::string &commit) {
        return std::any_of(reserved.begin(), reserved.end(), [&](const auto &item) {
            return item.commit == commit;
        });
    };

    std::map<std::string, std::vector<LayerItem>> groups;
    for (const auto &item : cache->queryLayerItem({})) {
        if (!isReserved(item.commit)) {
            groups[mergeGroupKey(item)].push_back(item);
        }
    }

    for (auto &[name, group] : groups) {
        auto removed = removeLayers(writeLock, std::move(group), RemoveMode::Immediate);
        if (!removed) {
            return LINGLONG_ERR(removed);
        }
    }

    auto completed = cleanOrphansLocked(writeLock);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::cleanOrphans() noexcept
{
    LINGLONG_TRACE("clean untracked repository content");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto loaded = cache->load();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }
    return cleanOrphansLocked(writeLock);
}

utils::error::Result<void> OSTreeRepo::cleanOrphansLocked(const RepositoryWriteLock &writeLock)
{
    LINGLONG_TRACE("collect untracked module and merge deployments");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    std::set<std::string> commits;
    std::set<std::string> generations;
    std::set<std::pair<std::string, std::string>> recordedRefs;
    for (const auto &item : cache->queryLayerItem({})) {
        commits.insert(item.commit);
        recordedRefs.emplace(ostreeRefSpecFromLayerItem(item), item.commit);
    }
    if (auto merged = cache->queryMergedItems()) {
        for (const auto &item : *merged) {
            generations.insert(item.id);
        }
    }

    const auto sweep = [](const std::filesystem::path &root,
                          const std::set<std::string> &keep) -> utils::error::Result<void> {
        LINGLONG_TRACE("clean untracked deployments");
        namespace fs = std::filesystem;
        std::error_code ec;
        auto status = fs::symlink_status(root, ec);
        if (status.type() == fs::file_type::not_found) {
            return LINGLONG_OK;
        }
        if (!fs::is_directory(status)) {
            return LINGLONG_ERR("invalid deployment directory " + root.string());
        }
        fs::directory_iterator it(root, ec);
        for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
            const auto id = it->path().filename().string();
            // Only canonical deployment names belong to this sweep. Leave temporary
            // directories and legacy layouts alone.
            if (!ostree_validate_checksum_string(id.c_str(), nullptr) || keep.count(id)) {
                continue;
            }
            const auto type = it->symlink_status(ec);
            if (ec) {
                break;
            }
            if (fs::is_directory(type) || fs::is_symlink(type)) {
                fs::remove_all(it->path(), ec);
                if (ec) {
                    break;
                }
            }
        }
        if (ec) {
            return LINGLONG_ERR("clean deployments in " + root.string(), ec);
        }
        return LINGLONG_OK;
    };
    auto merged = sweep(repoDir / "merged", generations);
    if (!merged) {
        return LINGLONG_ERR(merged);
    }
    auto layers = sweep(repoDir / "layers", commits);
    if (!layers) {
        return LINGLONG_ERR(layers);
    }

    g_autoptr(GHashTable) refs = nullptr;
    g_autoptr(GError) error = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &error)) {
        return LINGLONG_ERR(fmt::format("list repository refs: {}", error->message));
    }
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const std::string spec(static_cast<const char *>(key));
        const auto *commit = static_cast<const char *>(value);
        const auto separator = spec.find(':');
        const auto branch = spec.substr(separator == std::string::npos ? 0 : separator + 1);
        const auto parts = common::strings::split(branch, '/');
        if (parts.size() != 5
            || !package::Reference::parse(
              fmt::format("{}:{}/{}/{}", parts[0], parts[1], parts[2], parts[3]))) {
            continue;
        }
        const auto remote = separator == std::string::npos ? "local" : spec.substr(0, separator);
        if (recordedRefs.count({ remote + ":" + branch, commit })) {
            continue;
        }
        if (!ostree_repo_set_ref_immediate(ostreeRepo.get(),
                                           separator == std::string::npos ? nullptr
                                                                          : remote.c_str(),
                                           branch.c_str(),
                                           nullptr,
                                           nullptr,
                                           &error)) {
            return LINGLONG_ERR(fmt::format("remove ref {}: {}", spec, error->message));
        }
    }
    return prune(writeLock);
}

utils::error::Result<void> OSTreeRepo::prune()
{
    LINGLONG_TRACE("prune ostree repo");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    return prune(writeLock);
}

utils::error::Result<void> OSTreeRepo::prune(const RepositoryWriteLock &writeLock)
{
    LINGLONG_TRACE("prune ostree repo under repository lock");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    std::set<std::string> commits;
    for (const auto &item : cache->queryLayerItem({})) {
        commits.insert(item.commit);
    }

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GHashTable) refs = nullptr;
    if (!ostree_repo_list_refs(ostreeRepo.get(), nullptr, &refs, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("cannot list repository refs: {}", ptr_view(gErr)));
    }

    constexpr std::string_view commitRefPrefix = "local:linglong/layers/";
    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const std::string_view name(static_cast<const char *>(key));
        if (name.rfind(commitRefPrefix, 0) != 0) {
            commits.emplace(static_cast<const char *>(value));
        }
    }

    g_autoptr(GHashTable) reachable = ostree_repo_traverse_new_reachable();
    for (const auto &commit : commits) {
        // Traversal tolerates missing commits. Validate each retention root before pruning.
        g_autoptr(GVariant) commitData = nullptr;
        if (!ostree_repo_load_commit(ostreeRepo.get(),
                                     commit.c_str(),
                                     &commitData,
                                     nullptr,
                                     &gErr)) {
            return LINGLONG_ERR(fmt::format("cannot load commit {}: {}", commit, ptr_view(gErr)));
        }

        if (!ostree_repo_traverse_commit_union(ostreeRepo.get(),
                                               commit.c_str(),
                                               0,
                                               reachable,
                                               nullptr,
                                               &gErr)) {
            return LINGLONG_ERR(
              fmt::format("cannot traverse commit {}: {}", commit, ptr_view(gErr)));
        }
    }

    // Per-commit refs from earlier installations no longer determine content retention.
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, nullptr)) {
        const std::string_view name(static_cast<const char *>(key));
        if (name.rfind(commitRefPrefix, 0) != 0) {
            continue;
        }
        if (!ostree_repo_set_ref_immediate(ostreeRepo.get(),
                                           "local",
                                           name.data() + std::string_view("local:").size(),
                                           nullptr,
                                           nullptr,
                                           &gErr)) {
            return LINGLONG_ERR(
              fmt::format("cannot remove obsolete commit ref {}: {}", name, ptr_view(gErr)));
        }
    }

    OstreeRepoPruneOptions options{};
    options.flags = OSTREE_REPO_PRUNE_FLAGS_NONE;
    options.reachable = reachable;

    [[maybe_unused]] gint out_objects_total = 0;
    [[maybe_unused]] gint out_objects_pruned = 0;
    [[maybe_unused]] guint64 out_pruned_object_size_total = 0;
    if (ostree_repo_prune_from_reachable(this->ostreeRepo.get(),
                                         &options,
                                         &out_objects_total,
                                         &out_objects_pruned,
                                         &out_pruned_object_size_total,
                                         nullptr,
                                         &gErr)
        == FALSE) {
        return LINGLONG_ERR(fmt::format("ostree_repo_prune_from_reachable {}", ptr_view(gErr)));
    }
    return LINGLONG_OK;
}

utils::error::Result<RefMetaData>
OSTreeRepo::fetchRefMetaData(const package::ReferenceWithRepo &refRepo,
                             const std::string &module,
                             bool fetchPackageInfo) noexcept
{
    auto repoName = refRepo.repo.alias.value_or(refRepo.repo.name);

    g_autoptr(GError) gErr = nullptr;
    const auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    LINGLONG_TRACE(fmt::format("fetch metadata for {}:{}", repoName, refCandidates.front()));

    g_autoptr(GHashTable) remoteRefs = nullptr;
    if (!ostree_repo_remote_list_refs(ostreeRepo.get(),
                                      repoName.c_str(),
                                      &remoteRefs,
                                      nullptr,
                                      &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_remote_list_refs {}", ptr_view(gErr)));
    }

    std::string checksum;
    for (const auto &candidate : refCandidates) {
        const auto *revision =
          static_cast<const char *>(g_hash_table_lookup(remoteRefs, candidate.c_str()));
        if (revision) {
            checksum = revision;
            break;
        }
    }
    if (checksum.empty()) {
        return LINGLONG_ERR(
          fmt::format("remote module not found: {}:{}", repoName, refCandidates.front()));
    }

    // A checksum pull fetches objects without updating any local branch refs.
    GVariantBuilder builder = initOStreePullOptions(checksum);
    if (fetchPackageInfo) {
        const char *subdirs[] = { "/info.json", nullptr };
        g_variant_builder_add(&builder,
                              "{s@v}",
                              "subdirs",
                              g_variant_new_variant(g_variant_new_strv(subdirs, -1)));
    } else {
        g_variant_builder_add(
          &builder,
          "{s@v}",
          "flags",
          g_variant_new_variant(g_variant_new_int32(OSTREE_REPO_PULL_FLAGS_COMMIT_ONLY)));
    }
    g_autoptr(GVariant) options = g_variant_ref_sink(g_variant_builder_end(&builder));
    if (!ostree_repo_pull_with_options(ostreeRepo.get(),
                                       repoName.c_str(),
                                       options,
                                       nullptr,
                                       nullptr,
                                       &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
    }

    if (!fetchPackageInfo) {
        return RefMetaData(checksum);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    if (!ostree_repo_read_commit(ostreeRepo.get(),
                                 checksum.c_str(),
                                 &layerRootDir,
                                 &commit,
                                 nullptr,
                                 &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_read_commit {}", ptr_view(gErr)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRootDir, "info.json");
    g_autofree gchar *content = nullptr;
    gsize length = 0;
    if (!g_file_load_contents(infoFile, nullptr, &content, &length, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("g_file_load_contents: {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    return RefMetaData(checksum, std::string_view(content, length));
}

utils::error::Result<api::types::v1::PackageInfoV2> OSTreeRepo::fetchRemotePackageInfo(
  const package::ReferenceWithRepo &refRepo, const std::string &module) noexcept
{
    LINGLONG_TRACE(fmt::format("fetch remote package info for {}", refRepo.reference.toString()));

    auto temporaryDirectory = utils::TemporaryDirectory::create("linglong-remote-info-");
    if (!temporaryDirectory) {
        return LINGLONG_ERR("failed to create temporary directory", temporaryDirectory);
    }

    auto temporaryRepo = OSTreeRepo::loadOrCreate(temporaryDirectory->path(), this->cfg);
    if (!temporaryRepo) {
        return LINGLONG_ERR("failed to create temporary repository", temporaryRepo);
    }

    auto meta = (*temporaryRepo)->fetchRefMetaData(refRepo, module, true);
    if (!meta) {
        return LINGLONG_ERR("failed to fetch remote package info", meta);
    }

    return meta->getPackageInfo();
}

utils::error::Result<RefStatistics>
OSTreeRepo::getRefStatistics(const RefMetaData &meta) const noexcept
{
    LINGLONG_TRACE(fmt::format("statistics ref {}", meta.getRev()));

    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GVariant) commit = NULL;
    if (!ostree_repo_load_variant(this->ostreeRepo.get(),
                                  OSTREE_OBJECT_TYPE_COMMIT,
                                  meta.getRev().c_str(),
                                  &commit,
                                  &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_repo_load_variant {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    RefStatistics stat{};

#if OSTREE_CHECK_VERSION(2020, 1)
    g_autoptr(GPtrArray) sizes = NULL;
    if (!ostree_commit_get_object_sizes(commit, &sizes, &gErr)) {
        return LINGLONG_ERR(fmt::format("ostree_commit_get_object_sizes {}", ptr_view(gErr)));
    }
    g_clear_error(&gErr);

    for (guint i = 0; i < sizes->len; i++) {
        OstreeCommitSizesEntry *entry = (OstreeCommitSizesEntry *)sizes->pdata[i];
        stat.archived += entry->archived;
        stat.unpacked += entry->unpacked;
        ++stat.objects;

        gboolean exists;
        if (!ostree_repo_has_object(this->ostreeRepo.get(),
                                    entry->objtype,
                                    entry->checksum,
                                    &exists,
                                    NULL,
                                    &gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_has_object {}", ptr_view(gErr)));
        }
        g_clear_error(&gErr);

        // Object not in local repo, so we need to download it
        if (!exists) {
            stat.needed_archived += entry->archived;
            stat.needed_unpacked += entry->unpacked;
            stat.needed_objects++;
        }
    }
#else
    // For ostree < 2020.1, ostree_commit_get_object_sizes is not available.
    // Return empty statistics as fallback.
    (void)commit; // suppress unused variable warning
#endif

    return stat;
}

// 初始化一个GVariantBuilder
GVariantBuilder OSTreeRepo::initOStreePullOptions(const std::string &ref) noexcept
{
    std::array<const char *, 2> refs{ ref.c_str(), nullptr };
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    std::string userAgent = "linglong/" + std::string{ common::versionFull() };
    g_variant_builder_add(&builder,
                          "{s@v}",
                          "append-user-agent",
                          g_variant_new_variant(g_variant_new_string(userAgent.c_str())));
    g_variant_builder_add(&builder,
                          "{s@v}",
                          "disable-static-deltas",
                          g_variant_new_variant(g_variant_new_boolean(true)));

    g_variant_builder_add(&builder,
                          "{s@v}",
                          "refs",
                          g_variant_new_variant(g_variant_new_strv(refs.data(), -1)));
    return builder;
}

std::vector<std::string> OSTreeRepo::buildPullRefCandidates(const package::Reference &ref,
                                                            const std::string &module) noexcept
{
    std::vector<std::string> candidates;
    candidates.emplace_back(ostreeSpecFromReferenceV2(ref, std::nullopt, module));
    if (module == "binary") {
        candidates.emplace_back(ostreeSpecFromReference(ref, std::nullopt, module));
    }
    return candidates;
}

bool OSTreeRepo::shouldFallbackToRuntimeBranch(const std::string &module,
                                               const GError *gErr) noexcept
{
    return module == "binary" && gErr != nullptr && gErr->message != nullptr
      && strstr(gErr->message, "No such branch") != nullptr;
}

utils::error::Result<void> OSTreeRepo::prepareModules(service::Task &taskContext,
                                                      const package::Reference &ref,
                                                      const std::vector<std::string> &modules,
                                                      const ModuleSources &sources,
                                                      LayerView *view) noexcept
{
    LINGLONG_TRACE("prepare modules of " + ref.toString());
    if (std::all_of(modules.begin(), modules.end(), [](const auto &module) {
            return module.empty();
        })) {
        return LINGLONG_ERR("no modules to prepare");
    }

    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    std::vector<LayerItem> items;
    for (const auto &module : modules) {
        if (module.empty()) {
            continue;
        }

        if (taskContext.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled");
        }

        const auto source = sources.find(module);
        auto item =
          prepareModule(writeLock,
                        taskContext,
                        ref,
                        module,
                        source == sources.end() ? std::nullopt : std::optional{ source->second });
        if (!item) {
            return LINGLONG_ERR(item);
        }
        items.push_back(std::move(*item));
    }

    if (taskContext.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled");
    }

    auto completed = commitLayers(writeLock, std::move(items), view);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<LayerItem>
OSTreeRepo::prepareModule(const RepositoryWriteLock &writeLock,
                          service::Task &taskContext,
                          const package::Reference &ref,
                          const std::string &module,
                          const std::optional<api::types::v1::Repo> &remoteRepo) noexcept
{
    LINGLONG_TRACE(fmt::format("prepare module {} of {}", module, ref.toString()));
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto handled = handleLocalLayerState(writeLock, ref, module);
    if (!handled) {
        return LINGLONG_ERR(handled);
    }

    if (!handled->has_value()) {
        if (!remoteRepo) {
            return LINGLONG_ERR(
              "module is not available locally and no remote repository was provided: "
              + ref.toString() + "/" + module);
        }

        const package::ReferenceWithRepo source{ .repo = *remoteRepo, .reference = ref };
        auto downloaded = downloadLayer(writeLock, taskContext, source, module);
        if (!downloaded) {
            return LINGLONG_ERR(downloaded);
        }

        auto staged = stageLayer(writeLock, std::move(*downloaded));
        if (!staged) {
            return LINGLONG_ERR(staged);
        }
        handled->emplace(std::move(*staged));
    }

    return checkoutLayer(writeLock, std::move(**handled));
}

utils::error::Result<LayerItem> OSTreeRepo::downloadLayer(const RepositoryWriteLock &writeLock,
                                                          service::Task &taskContext,
                                                          const package::ReferenceWithRepo &refRepo,
                                                          const std::string &module) noexcept
{
    auto repoName = refRepo.repo.alias.value_or(refRepo.repo.name);
    auto refCandidates = buildPullRefCandidates(refRepo.reference, module);
    auto refString = refCandidates.front();
    LINGLONG_TRACE(fmt::format("download {} from {}", refString, repoName));
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    auto *cancellable = taskContext.cancellable();

    ostreeUserData data;
    data.taskContext = &taskContext;

    g_autoptr(OstreeAsyncProgress) progress =
      ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
    Q_ASSERT(progress != nullptr);

    g_autoptr(GError) gErr = nullptr;

    for (size_t idx = 0; idx < refCandidates.size(); ++idx) {
        refString = refCandidates[idx];

        auto builder = this->initOStreePullOptions(refString);
        g_autoptr(GVariant) pull_options = g_variant_ref_sink(g_variant_builder_end(&builder));
        // 这里不能使用g_main_context_push_thread_default，因为会阻塞Qt的事件循环

        auto status = ostree_repo_pull_with_options(this->ostreeRepo.get(),
                                                    repoName.c_str(),
                                                    pull_options,
                                                    progress,
                                                    cancellable,
                                                    &gErr);
        ostree_async_progress_finish(progress);
        if (status != FALSE) {
            break;
        }

        if (idx + 1 == refCandidates.size() || !shouldFallbackToRuntimeBranch(module, gErr)) {
            return LINGLONG_ERR(fmt::format("ostree_repo_pull_with_options {}", ptr_view(gErr)));
        }

        LogW("ostree_repo_pull_with_options failed with [{}]: {}", gErr->code, gErr->message);
        LogW("fallback to module runtime, pull {}", refCandidates[idx + 1]);
        g_clear_error(&gErr);

        g_clear_object(&progress);
        progress = ostree_async_progress_new_and_connect(progress_changed, (void *)&data);
        Q_ASSERT(progress != nullptr);
    }

    g_autofree char *commit = nullptr;
    g_autoptr(GFile) layerRootDir = nullptr;
    api::types::v1::RepositoryCacheLayersItem item;

    g_clear_error(&gErr);
    if (ostree_repo_read_commit(this->ostreeRepo.get(),
                                (repoName + ":" + refString).c_str(),
                                &layerRootDir,
                                &commit,
                                cancellable,
                                &gErr)
        == 0) {
        return LINGLONG_ERR(fmt::format("ostree_repo_read_commit {}", ptr_view(gErr)));
    }

    g_autoptr(GFile) infoFile = g_file_resolve_relative_path(layerRootDir, "info.json");
    g_clear_error(&gErr);
    g_autofree gchar *content = nullptr;
    if (!g_file_load_contents(infoFile, nullptr, &content, nullptr, nullptr, &gErr)) {
        return LINGLONG_ERR(fmt::format("g_file_load_contents: {}", ptr_view(gErr)));
    }

    auto info = utils::serialize::parsePackageInfo(content);
    if (!info) {
        return LINGLONG_ERR(info);
    }

    auto reference = package::Reference::fromPackageInfo(*info);
    if (!reference) {
        return LINGLONG_ERR(reference);
    }
    if (ostreeSpecFromReferenceV2(*reference, std::nullopt, info->packageInfoV2Module)
        != refString) {
        return LINGLONG_ERR(
          fmt::format("downloaded metadata does not match requested branch {}", refString));
    }

    item.commit = commit;
    item.info = *info;
    item.repo = repoName;

    return item;
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::listLocal() const noexcept
{
    std::vector<api::types::v1::PackageInfoV2> pkgInfos;
    auto items = queryLocalLayers({ .deleted = false, .state = LayerState::Ready }, true);
    for (const auto &item : items) {
        if (item.deleted && item.deleted.value()) {
            continue;
        }

        pkgInfos.emplace_back(item.info);
    }

    return pkgInfos;
}

utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>
OSTreeRepo::listLayerItem() const noexcept
{
    return this->cache->queryExistingLayerItem();
}

utils::error::Result<int64_t>
OSTreeRepo::getLayerCreateTime(const api::types::v1::RepositoryCacheLayersItem &item) const noexcept
{
    LINGLONG_TRACE("get install time");
    auto dir = this->getLayerDir(item);
    if (!dir.has_value()) {
        return LINGLONG_ERR("get layer dir", dir);
    }
    return QFileInfo(dir->path().c_str()).birthTime().toSecsSinceEpoch();
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::listLocalApps() const noexcept
{
    LINGLONG_TRACE("list default local applications");

    auto allPkgs = listLocal();
    if (!allPkgs) {
        return LINGLONG_ERR(allPkgs);
    }

    std::vector<api::types::v1::PackageInfoV2> appPkgs;
    // listLocal() orders Active views first, then newer Ready content. Channels identify
    // sources, so retain only the first default for each application and architecture.
    for (const auto &item : *allPkgs) {
        if (item.kind != "app") {
            continue;
        }
        if (std::any_of(appPkgs.begin(), appPkgs.end(), [&](const auto &pkg) {
                return pkg.id == item.id && pkg.arch == item.arch;
            })) {
            continue;
        }

        auto ref = package::Reference::fromPackageInfo(item);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }

        const auto view = getDefaultView(*ref);
        const auto primary = findPrimaryModule(view.begin(), view.end());
        if (primary != view.end()) {
            appPkgs.push_back(primary->info);
        }
    }

    std::sort(appPkgs.begin(), appPkgs.end(), [](const auto &lhs, const auto &rhs) {
        if (lhs.id != rhs.id) {
            return lhs.id < rhs.id;
        }
        return lhs.channel < rhs.channel;
    });

    return appPkgs;
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::searchRemote(std::string searching, const api::types::v1::Repo &repo) const noexcept
{
    LINGLONG_TRACE("search remote packages");

    auto fuzzyRef = package::FuzzyReference::create(std::nullopt,
                                                    std::move(searching),
                                                    std::nullopt,
                                                    std::nullopt);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    return searchRemote(*fuzzyRef, repo);
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>
OSTreeRepo::searchRemote(const package::FuzzyReference &fuzzyRef,
                         const api::types::v1::Repo &repo,
                         bool semanticMatching) const noexcept
{
    LINGLONG_TRACE("list remote packages");

    LogD("searchRemote {} [{}] from repo {}",
         fuzzyRef.toString(),
         semanticMatching,
         nlohmann::json(repo).dump());

    auto client = this->createClientV2(repo.url);

    char *app_id = strndup(fuzzyRef.id.data(), fuzzyRef.id.size());
    if (app_id == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup app_id failed: {}", fuzzyRef.id));
    }
    char *repo_name = strndup(repo.name.data(), repo.name.size());
    if (repo_name == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup repo_name failed: {}", repo.name));
    }

    char *channel = nullptr;
    if (fuzzyRef.channel) {
        channel = strndup(fuzzyRef.channel->data(), fuzzyRef.channel->size());
        if (channel == nullptr) {
            return LINGLONG_ERR(fmt::format("strndup channel failed: {}", *fuzzyRef.channel));
        }
    }

    // use prefix matching on version strings when searching the remote server
    char *version = nullptr;
    if (fuzzyRef.version) {
        version = strndup(fuzzyRef.version->data(), fuzzyRef.version->size());
        if (version == nullptr) {
            return LINGLONG_ERR(fmt::format("strndup version failed: {}", *fuzzyRef.version));
        }
    }

    // use current CPU architecture if no architecture is specified
    auto arch = fuzzyRef.arch.value_or(package::Architecture::currentCPUArchitecture()).toString();
    char *archStr = strndup(arch.data(), arch.size());
    if (archStr == nullptr) {
        return LINGLONG_ERR(fmt::format("strndup arch failed: {}", arch));
    }

    auto req = request_fuzzy_search_req_create(app_id, archStr, channel, repo_name, version);
    if (!req) {
        return LINGLONG_ERR("failed to create request");
    }
    auto freeIfNotNull = utils::finally::finally([req] {
        request_fuzzy_search_req_free(req);
    });
    auto response = client->fuzzySearch(req);
    if (!response) {
        return LINGLONG_ERR("failed to send request to remote server\nIf the network is slow, "
                            "set a longer timeout via the LINGLONG_CONNECT_TIMEOUT environment "
                            "variable (current default: 5 seconds).",
                            utils::error::ErrorCode::NetworkError);
    }

    if (response->code != 200) {
        std::string msg = (response->msg != nullptr)
          ? response->msg
          : fmt::format("cannot send request to remote server: {}\nIf the network is slow, "
                        "set a longer timeout via the LINGLONG_CONNECT_TIMEOUT environment "
                        "variable (current default: 5 seconds).",
                        response->code);

        return LINGLONG_ERR(msg,
                            (response->msg != nullptr ? utils::error::ErrorCode::Failed
                                                      : utils::error::ErrorCode::NetworkError));
    }

    if (response->data == nullptr || response->data->count == 0) {
        return {};
    }

    std::vector<api::types::v1::PackageInfoV2> pkgInfos;
    pkgInfos.reserve(response->data->count);
    for (auto *entry = response->data->firstEntry; entry != nullptr; entry = entry->nextListEntry) {
        if (entry->data == nullptr) {
            LogW("skip null package info entry from repo {}", repo.name);
            continue;
        }

        auto *item = (request_register_struct_t *)entry->data;
        nlohmann::json pkgJson = nlohmann::json::object();
        if (item->arch != nullptr) {
            pkgJson["arch"] = nlohmann::json::array({ item->arch });
        }
        if (item->base != nullptr) {
            pkgJson["base"] = item->base;
        }
        if (item->channel != nullptr) {
            pkgJson["channel"] = item->channel;
        }
        if (item->app_id != nullptr) {
            pkgJson["id"] = item->app_id;
        }
        if (item->kind != nullptr) {
            pkgJson["kind"] = item->kind;
        }
        if (item->module != nullptr) {
            pkgJson["module"] = item->module;
        }
        if (item->name != nullptr) {
            pkgJson["name"] = item->name;
        }
        if (item->version != nullptr) {
            pkgJson["version"] = item->version;
        }
        pkgJson["schema_version"] = PACKAGE_INFO_VERSION;
        pkgJson["size"] = item->size;
        if (item->description != nullptr) {
            pkgJson["description"] = item->description;
        }
        if (item->runtime != nullptr) {
            pkgJson["runtime"] = item->runtime;
        }

        auto pkgInfo = utils::serialize::LoadJSON<api::types::v1::PackageInfoV2>(pkgJson);
        if (!pkgInfo) {
            LogW("skip invalid package info from repo {}: {}", repo.name, pkgInfo.error());
            continue;
        }

        // apply semantic matching to search results to correctly filter:
        // versions like app/1.10 when match for app/1.1
        // id like app.1 when match for app
        if (semanticMatching) {
            auto matched = semanticMatch(fuzzyRef, *pkgInfo);
            if (!matched) {
                LogE("invalid packageInfo", matched.error());
                continue;
            }

            if (!*matched) {
                continue;
            }
        }

        pkgInfos.emplace_back(std::move(*pkgInfo));
    }

    return pkgInfos;
}

utils::error::Result<repo::RemotePackages>
OSTreeRepo::matchRemoteByPriority(const package::FuzzyReference &fuzzyRef,
                                  const std::optional<api::types::v1::Repo> &repo) const noexcept
{
    return matchRemoteGroup(fuzzyRef, repo, nullptr);
}

utils::error::Result<repo::RemotePackages> OSTreeRepo::matchRemoteReferenceByPriority(
  const package::Reference &ref, const std::optional<api::types::v1::Repo> &repo) const noexcept
{
    LINGLONG_TRACE("match an exact remote reference by priority");
    auto fuzzy = package::FuzzyReference::parse(ref.toString());
    if (!fuzzy) {
        return LINGLONG_ERR(fuzzy);
    }
    return matchRemoteGroup(*fuzzy, repo, &ref);
}

utils::error::Result<repo::RemotePackages>
OSTreeRepo::matchRemoteGroup(const package::FuzzyReference &fuzzyRef,
                             const std::optional<api::types::v1::Repo> &repo,
                             const package::Reference *exactRef) const noexcept
{
    LINGLONG_TRACE("match remote packages by priority");

    auto search = [&](const api::types::v1::Repo &remote) {
        auto result = searchRemote(fuzzyRef, remote, true);
        if (result && exactRef) {
            auto &packages = *result;
            packages.erase(std::remove_if(packages.begin(),
                                          packages.end(),
                                          [&](const auto &info) {
                                              return info.id != exactRef->id
                                                || info.channel != exactRef->channel
                                                || info.version != exactRef->version.toString()
                                                || info.arch.empty()
                                                || info.arch.front() != exactRef->arch.toString();
                                          }),
                           packages.end());
        }
        return result;
    };

    repo::RemotePackages remotePackages;
    if (repo) {
        auto list = search(*repo);
        if (!list) {
            return LINGLONG_ERR(fmt::format("failed to search remote packages from {}", repo->name),
                                utils::error::ErrorCode::NetworkError);
        }

        if (!list->empty()) {
            remotePackages.addPackages(*repo, std::move(list).value());
        }
    } else {
        bool allError = true;
        auto repos = this->getPriorityGroupedRepos();
        for (const auto &repoGroup : repos) {
            for (const auto &repo : repoGroup) {
                auto list = search(repo);
                if (!list) {
                    LogW("failed to search remote packages from {}: {}", repo.name, list.error());
                    continue;
                }
                allError = false;

                if (list->empty()) {
                    continue;
                }

                remotePackages.addPackages(repo, std::move(list).value());
            }

            // try a lower-priority repo when no matched result
            if (!remotePackages.empty()) {
                break;
            }
        }

        if (allError) {
            return LINGLONG_ERR("failed to search remote packages",
                                utils::error::ErrorCode::NetworkError);
        }
    }

    return remotePackages;
}

utils::error::Result<void> OSTreeRepo::unexportAppEntries(
  const std::filesystem::path &rootEntriesDir, const std::vector<LayerItem> &items) noexcept
{
    LINGLONG_TRACE("unexport app entries");

    if (items.empty()) {
        return LINGLONG_OK;
    }

    std::error_code ec;
    const auto exists = std::filesystem::exists(rootEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("cannot check entries directory", ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }
    const auto isDirectory = std::filesystem::is_directory(rootEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("cannot inspect entries directory", ec);
    }
    if (!isDirectory) {
        return LINGLONG_ERR("entries path is not a directory");
    }

    std::vector<QString> layerDirPrefixes;
    layerDirPrefixes.reserve(items.size());
    for (const auto &item : items) {
        layerDirPrefixes.emplace_back(QString::fromStdString(layerPath(item.commit).string()));
    }

    QDir entriesDir(rootEntriesDir.c_str());
    QDirIterator it(entriesDir.absolutePath(),
                    QDir::AllEntries | QDir::NoDot | QDir::NoDotDot | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const auto info = it.fileInfo();
        if (info.isDir()) {
            continue;
        }

        if (!info.isSymLink()) {
            // update-desktop-cache and update-mime-cache will generate system files in
            // specify a directory. these files do not belong to the applications and should not be
            // printed in the log.
            if (info.absoluteFilePath().contains("share/mime")
                || info.absoluteFilePath().contains("share/applications")
                || info.absoluteFilePath().startsWith(entriesDir.absoluteFilePath("bin") + "/")) {
                // entries/bin holds regular wrapper script files that are not symlinks.
                continue;
            }

            // NOTE: Everything in entries should be directory or symbol link.
            // But it can be some cache file, we should not remove it too.
            LogW("Invalid file detected. {}\nIf the file is a cache or something like that, ignore "
                 "this warning.",
                 info.absoluteFilePath().toStdString());
            continue;
        }

        auto relativePath = entriesDir.relativeFilePath(info.absoluteFilePath()).toStdString();
        if (relativePath == elfVerifyPath
            || common::strings::starts_with(relativePath, std::string{ elfVerifyPath } + "/")) {
            continue;
        }

        auto belongsToApp = std::any_of(layerDirPrefixes.cbegin(),
                                        layerDirPrefixes.cend(),
                                        [&info](const QString &layerDir) {
                                            return info.symLinkTarget().startsWith(layerDir);
                                        });
        if (!belongsToApp) {
            continue;
        }

        if (!entriesDir.remove(it.filePath())) {
            return LINGLONG_ERR("failed to remove entry " + it.filePath().toStdString());
        }
    }

    // Clean up binary wrapper scripts in entries/bin at the appID level: the wrapper is
    // removed only when no other undeleted layer with the same app id remains outside this
    // unexport batch. This keeps the wrapper alive across upgrades and module-level
    // uninstalls and removes it when the last layer of the app is uninstalled.
    std::vector<std::string> handledAppIDs;
    for (const auto &removed : items) {
        const auto &appID = removed.info.id;
        if (std::find(handledAppIDs.cbegin(), handledAppIDs.cend(), appID)
            != handledAppIDs.cend()) {
            continue;
        }
        handledAppIDs.emplace_back(appID);

        // Is there still an undeleted layer with the same app id that is not part of this
        // unexport batch?
        auto remaining =
          this->cache->queryLayerItem(repoCacheQuery{ .id = appID, .deleted = false });
        auto hasOtherLayer =
          std::any_of(remaining.cbegin(), remaining.cend(), [&](const auto &item) {
              return std::none_of(items.cbegin(), items.cend(), [&](const auto &removed) {
                  return removed.commit == item.commit;
              });
          });

        auto binDir = rootEntriesDir / "bin";
        if (hasOtherLayer) {
            // Upgrade or module-level uninstall: another version/module of the app remains.
            LogI("Keep binary wrapper for {}: another layer still exists", appID);
            continue;
        }

        // The last layer of this app is being removed: delete the wrapper contents.
        std::error_code ec;
        std::filesystem::remove(binDir / appID, ec);
        if (ec) {
            LogW("Failed to remove binary wrapper {} for {}: {}",
                 (binDir / appID).string(),
                 appID,
                 ec.message());
        }
        auto appBinDir = binDir / "apps" / appID;
        std::filesystem::remove_all(appBinDir, ec);
        if (ec) {
            LogW("Failed to remove {}: {}", appBinDir.string(), ec.message());
        }
    }

    const QString entriesRoot = entriesDir.absolutePath();
    std::function<void(const QString &path)> removeEmptySubdirectories =
      [&removeEmptySubdirectories, &entriesRoot](const QString &path) {
          QDir dir(path);

          // 获取目录下的所有子目录
          const QFileInfoList entries = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);

          // 遍历子目录
          for (const QFileInfo &entry : entries) {
              QString subDirPath = entry.absoluteFilePath();

              // 递归调用，先处理子目录
              removeEmptySubdirectories(subDirPath);

              // 检查子目录是否为空
              QDir subDir(subDirPath);
              if (subDir.isEmpty()) {
                  // Keep the top-level bin/share directories (referenced by the
                  // PATH/XDG_DATA_DIRS injection, created by the export logic) so the injected
                  // environment stays stable across uninstalls.
                  bool topLevelBinShare = path == entriesRoot
                    && (entry.fileName() == "bin" || entry.fileName() == "share");
                  // 如果子目录为空，则删除它
                  if (!topLevelBinShare && !subDir.rmdir(subDirPath)) {
                      LogD("Failed to remove directory: {}", subDirPath.toStdString());
                      continue;
                  }
              }
          }
      };
    removeEmptySubdirectories(entriesRoot);

    return LINGLONG_OK;
}

bool OSTreeRepo::referenceActive(const package::Reference &ref, bool complete) const noexcept
{
    if (!cache) {
        return false;
    }

    auto ready = cache->queryLayerItem({ .id = ref.id,
                                         .channel = ref.channel,
                                         .version = ref.version.toString(),
                                         .deleted = false,
                                         .architecture = ref.arch.toString(),
                                         .state = LayerState::Ready });
    const auto mergedItems = cache->queryMergedItems();
    return activeViewMatches(ready, mergedItems, complete);
}

bool OSTreeRepo::hasActiveView(const package::Reference &ref) const noexcept
{
    return referenceActive(ref, false);
}

bool OSTreeRepo::hasActiveView(const package::Reference &ref, const LayerView &view) const noexcept
{
    if (!cache || view.empty()) {
        return false;
    }

    const auto ready = cache->queryLayerItem({ .id = ref.id,
                                               .channel = ref.channel,
                                               .version = ref.version.toString(),
                                               .deleted = false,
                                               .architecture = ref.arch.toString(),
                                               .state = LayerState::Ready });
    const auto mergedItems = cache->queryMergedItems();
    LayerView selected;
    for (const auto &item : view) {
        auto current = std::find_if(ready.begin(), ready.end(), [&](const auto &candidate) {
            return candidate.commit == item.commit;
        });
        if (current == ready.end()) {
            return false;
        }
        selected.push_back(*current);
    }
    return activeViewMatches(selected, mergedItems, true);
}

bool OSTreeRepo::isReferenceActive(const package::Reference &ref) const noexcept
{
    return referenceActive(ref, true);
}

utils::error::Result<void>
OSTreeRepo::activateReference(const package::Reference &ref,
                              const std::optional<package::Reference> &oldRef,
                              const LayerView &view,
                              bool publish) noexcept
{
    LINGLONG_TRACE("activate reference view");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto loaded = cache->load();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    auto activated = activateReference(writeLock, ref, oldRef, view, publish);
    if (!activated) {
        return LINGLONG_ERR(activated);
    }
    if (publish && getLayerItem(ref)->info.kind == "app") {
        updateSharedInfo();
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::activateReference(const RepositoryWriteLock &writeLock,
                              const package::Reference &ref,
                              const std::optional<package::Reference> &oldRef,
                              const LayerView &view,
                              bool publish) noexcept
{
    LINGLONG_TRACE("activate prepared module view");
    auto target = view;
    if (target.empty()) {
        target = getReadyView(ref);
        const auto records = getRefItems(ref);
        const auto count = std::count_if(records.begin(), records.end(), isReady);
        if (static_cast<std::size_t>(count) != target.size()) {
            return LINGLONG_ERR("multiple Ready commits require an explicit activation view");
        }
    }
    const auto records = getRefItems(ref);
    std::set<std::string> modules;
    for (auto &item : target) {
        auto current = std::find_if(records.begin(), records.end(), [&](const auto &record) {
            return record.commit == item.commit && isReady(record);
        });
        if (current == records.end() || !modules.insert(current->info.packageInfoV2Module).second) {
            return LINGLONG_ERR("activation view must contain one Ready commit per module");
        }
        item = *current;
    }
    auto merged = ensureMerged(writeLock, target);
    if (!merged) {
        return LINGLONG_ERR(merged);
    }
    return publishReference(writeLock, ref, *merged, oldRef, target, publish);
}

utils::error::Result<void>
OSTreeRepo::publishReference(const RepositoryWriteLock &writeLock,
                             const package::Reference &ref,
                             const std::optional<api::types::v1::RepositoryCacheMergedItem> &merged,
                             const std::optional<package::Reference> &oldRef,
                             const LayerView &view,
                             bool publish) noexcept
{
    LINGLONG_TRACE("publish selected module view");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    const auto items = view.empty() ? getReadyView(ref) : view;
    const auto primary = findPrimaryModule(items.begin(), items.end());
    if (primary == items.end() || !isReady(*primary)) {
        return LINGLONG_ERR("no Ready main module to activate");
    }
    const auto records = getRefItems(ref);
    LayerView obsolete;
    for (const auto &item : records) {
        if (std::none_of(items.begin(), items.end(), [&](const auto &selected) {
                return selected.commit == item.commit;
            })) {
            obsolete.push_back(item);
        }
    }
    if (publish && primary->info.kind == "app") {
        // Entries can be partially overwritten on failure. Keep the content, but clear ownership.
        if (oldRef && *oldRef != ref) {
            auto cleared = updateActive(writeLock, *oldRef, std::nullopt);
            if (!cleared) {
                return LINGLONG_ERR(cleared);
            }
        }
        auto cleared = updateActive(writeLock, ref, std::nullopt);
        if (!cleared) {
            return LINGLONG_ERR(cleared);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }

        auto withdrawn = unexportAppEntries(getEntriesDir(), obsolete);
        if (!withdrawn) {
            return LINGLONG_ERR(withdrawn);
        }
        std::error_code ec;
        std::filesystem::create_directories(getEntriesDir(), ec);
        if (ec) {
            return LINGLONG_ERR("cannot create entries directory", ec);
        }

        auto wrapper = exportAppBinaries(getEntriesDir(), *primary);
        if (!wrapper) {
            return LINGLONG_ERR(wrapper);
        }

        for (const auto &item : items) {
            auto exported = exportAppEntries(getEntriesDir(), item);
            if (!exported) {
                return LINGLONG_ERR(exported);
            }
        }
    }
    auto activated = updateActive(writeLock, ref, merged ? merged->id : primary->commit, items);
    if (!activated) {
        return LINGLONG_ERR(activated);
    }
    if ((!publish || primary->info.kind != "app") && oldRef && *oldRef != ref) {
        auto cleared = updateActive(writeLock, *oldRef, std::nullopt);
        if (!cleared) {
            return LINGLONG_ERR(cleared);
        }
    }
    return cache->commit();
}

utils::error::Result<void> OSTreeRepo::updateActive(const RepositoryWriteLock &writeLock,
                                                    const package::Reference &ref,
                                                    const std::optional<std::string> &target,
                                                    const LayerView &view,
                                                    bool retire) noexcept
{
    LINGLONG_TRACE("commit view ownership and retire replaced content");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto layers = getRefItems(ref);
    if (layers.empty()) {
        return target ? LINGLONG_ERR("reference to activate does not exist")
                      : utils::error::Result<void>{};
    }
    const auto group = mergeGroupKey(layers.front());
    auto allMerged =
      cache->queryMergedItems().value_or(std::vector<api::types::v1::RepositoryCacheMergedItem>{});
    std::vector<api::types::v1::RepositoryCacheMergedItem> merged;
    for (auto item : allMerged) {
        if (item.name == group) {
            item.active = false;
            merged.push_back(std::move(item));
        }
    }
    for (auto &item : layers) {
        item.active = false;
    }
    if (!target) {
        return cache->updateItems(layers, merged);
    }
    std::vector<std::string> selected;
    for (const auto &item : view) {
        selected.push_back(item.commit);
    }
    std::sort(selected.begin(), selected.end());
    auto chosen = std::find_if(merged.begin(), merged.end(), [&](const auto &item) {
        auto commits = item.commits;
        std::sort(commits.begin(), commits.end());
        return item.id == *target && !item.deleted.value_or(false) && commits == selected;
    });
    if (view.size() == 1 && view.front().commit == *target) {
        auto item = std::find_if(layers.begin(), layers.end(), [&](const auto &layer) {
            return layer.commit == *target && isReady(layer);
        });
        if (item == layers.end()) {
            return LINGLONG_ERR("activation target is not Ready");
        }
        item->active = true;
    } else if (chosen != merged.end()) {
        chosen->active = true;
    } else {
        return LINGLONG_ERR("activation target does not match the prepared view");
    }
    for (auto &item : layers) {
        if (retire && isReady(item)
            && !std::binary_search(selected.begin(), selected.end(), item.commit)) {
            item.deleted = true;
        }
    }
    for (auto &item : merged) {
        if (retire && !item.active.value_or(false)) {
            item.deleted = true;
        }
    }
    return cache->updateItems(layers, merged);
}

// 递归源目录所有文件，并在目标目录创建软链接，max_depth 控制递归深度以避免环形链接导致的无限递归
utils::error::Result<void> OSTreeRepo::exportDir(const std::string &appID,
                                                 const std::filesystem::path &source,
                                                 const std::filesystem::path &rootEntriesDir,
                                                 const std::filesystem::path &relativeDestination,
                                                 const int &max_depth)
{
    LINGLONG_TRACE(fmt::format("export {}", source.string()));
    if (max_depth <= 0) {
        LogW("max depth reached, skipping export for {}", source.c_str());
        return LINGLONG_OK;
    }

    const auto normalizedDestination = relativeDestination.lexically_normal();
    if (normalizedDestination.is_absolute()
        || (!normalizedDestination.empty() && *normalizedDestination.begin() == "..")) {
        return LINGLONG_ERR("export destination must be relative to the entries root");
    }
    const auto destination = rootEntriesDir / normalizedDestination;

    std::error_code ec;
    // 检查源目录是否存在
    if (!std::filesystem::is_directory(source, ec)) {
        auto msg = fmt::format("{} is not a directory", source.string());
        if (ec) {
            return LINGLONG_ERR(std::move(msg), ec);
        }
        return LINGLONG_ERR(std::move(msg));
    }
    auto ret = utils::ensureDirectory(destination);
    if (!ret.has_value()) {
        return LINGLONG_ERR(ret);
    }

    auto iterator = std::filesystem::directory_iterator(source, ec);
    if (ec) {
        return LINGLONG_ERR("list directory: " + source.string(), ec);
    }

    // 遍历源目录中的所有文件和子目录
    for (const auto &entry : iterator) {
        const auto &source_path = entry.path();
        // 跳过无效的软链接
        auto status = std::filesystem::status(source_path, ec);
        if (ec) {
            return LINGLONG_ERR("failed to check file status: " + source_path.string(), ec);
        }

        const auto relativeTarget = normalizedDestination / source_path.filename();
        const auto target_path = rootEntriesDir / relativeTarget;
        // 如果是文件，创建符号链接
        if (std::filesystem::is_regular_file(status)) {
            // linyaps.original结尾的文件是重写之前的备份文件，不应该被导出
            if (common::strings::ends_with(source_path.string(), ".linyaps.original")) {
                continue;
            }
            // 在导出桌面文件和dbus服务文件时，需要修改其中的Exec和TryExec字段
            // 所以会先给原始文件添加.linyaps.original后缀作为备份，修改后的文件保存为原始文件名
            // 导出时，如果存在linyaps.original文件，则优先使用该原始文件进行重写，避免已经重写过的文件被再次重写
            auto info = QFileInfo(target_path.c_str());
            if ((info.path().contains("share/applications") && info.suffix() == "desktop")
                || (info.path().contains("share/dbus-1") && info.suffix() == "service")
                || (info.path().contains("share/systemd/user") && info.suffix() == "service")
                || (info.path().contains("share/applications/context-menus"))) {
                // We should not modify the files of the checked application directly, but
                // should copy them and then modify.
                auto timestamp = std::chrono::system_clock::now().time_since_epoch().count();
                auto sourceNewPath = QString{ "%1/%2_%3.%4" }
                                       .arg(QFileInfo(source_path.c_str()).absolutePath(),
                                            info.completeBaseName(),
                                            QString::number(timestamp),
                                            info.suffix())
                                       .toStdString();

                // 如果原始文件不存在，当前source作为原始文件
                auto originPath = source_path.string() + ".linyaps.original";
                if (!std::filesystem::exists(originPath, ec)) {
                    std::filesystem::rename(source_path, originPath, ec);
                    if (ec) {
                        return LINGLONG_ERR(fmt::format("failed to backup file: {}", source_path),
                                            ec);
                    }
                }
                // 复制原始文件到临时文件用于重写
                std::filesystem::copy_file(originPath, sourceNewPath, ec);
                if (ec) {
                    return LINGLONG_ERR(
                      fmt::format("failed to copy file from {} to {}", originPath, sourceNewPath),
                      ec);
                }

                // 目前的重写方式不支持重复重写，因此需要判断是否重写过
                // 旧版本直接在经过复制的 source_path 上进行重写，硬链接数为 1
                // 当前版本通过 rename source_path 创建，硬链接数大于 1
                auto hard_link_count = std::filesystem::hard_link_count(originPath, ec);
                if (ec) {
                    return LINGLONG_ERR("get hard link count", ec);
                }
                if (hard_link_count > 1) {
                    auto ret = IniLikeFileRewrite(QFileInfo(sourceNewPath.c_str()), appID.c_str());
                    if (!ret) {
                        LogW("rewrite file failed: {}", ret.error());
                        continue;
                    }
                }
                std::filesystem::rename(sourceNewPath, source_path, ec);
                if (ec) {
                    return LINGLONG_ERR("rename new path", ec);
                }
            }
            const auto oldAppDir = this->getDefaultSharedDir() / "applications";
            const auto newAppDir = this->getOverlayShareDir() / "applications";
            const auto relativePath = relativeTarget.lexically_relative("share/applications");
            // Read the existing layout from the live entries tree, but write all links
            // into this export's root (which may be a temporary tree during a rebuild).
            if (oldAppDir != newAppDir && !relativePath.empty() && *relativePath.begin() != ".."
                && !relativePath.is_absolute() && target_path.extension() == ".desktop") {
                std::vector<std::filesystem::path> exportPaths;
                for (const auto &appDir : { oldAppDir, newAppDir }) {
                    const auto status = std::filesystem::symlink_status(appDir / relativePath, ec);
                    if (ec && ec != std::errc::no_such_file_or_directory) {
                        return LINGLONG_ERR("check existing desktop entry", ec);
                    }
                    if (std::filesystem::exists(status)) {
                        exportPaths.push_back(appDir.lexically_relative(this->getEntriesDir())
                                              / relativePath);
                    }
                }
                if (exportPaths.empty()) {
                    exportPaths.push_back(newAppDir.lexically_relative(this->getEntriesDir())
                                          / relativePath);
                }
                for (const auto &path : exportPaths) {
                    const auto linkpath = rootEntriesDir / path;
                    auto ret = utils::ensureDirectory(linkpath.parent_path());
                    if (!ret) {
                        return LINGLONG_ERR("create parent dir", ret);
                    }
                    auto result =
                      utils::relinkFileTo(linkpath,
                                          source_path.lexically_relative(linkpath.parent_path()));
                    if (!result) {
                        return LINGLONG_ERR("export desktop entry", result);
                    }
                }
                continue;
            }

            // 在destination创建指向source的符号链接
            // 这里使用相对链接，避免容器环境下的路径问题（例如帮助手册）
            auto linkpath = target_path;
            auto target = source_path.lexically_relative(linkpath.parent_path());
            auto res = utils::relinkFileTo(linkpath, target);
            if (!res) {
                return LINGLONG_ERR(res);
            }
            continue;
        }

        if (std::filesystem::is_directory(status)) {
            auto ret =
              this->exportDir(appID, source_path, rootEntriesDir, relativeTarget, max_depth - 1);
            if (!ret.has_value()) {
                return ret;
            }
            continue;
        }

        LogW("ignore file {} type {}", source_path.string(), static_cast<int>(status.type()));
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::exportAppEntries(const std::filesystem::path &rootEntriesDir,
                             const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export app entries for {}", item.info.id));

    auto layerDir = getLayerDir(item);
    if (!layerDir.has_value()) {
        return LINGLONG_ERR("get layer dir", layerDir);
    }
    std::error_code ec;
    // 检查目录是否存在
    std::filesystem::path appEntriesDir = layerDir->path() / "entries";
    auto exists = std::filesystem::exists(appEntriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("check appEntriesDir exists", ec);
    }
    if (!exists) {
        LogE("Failed to export {}: {} not exists", item.info.id, appEntriesDir.string());
        return LINGLONG_OK;
    }

    // TODO: The current whitelist logic is not very flexible.
    // The application configuration file can be exported after configuring it in the build
    // configuration file(linglong.yaml).
    const std::filesystem::path exportDirConfigPath = LINGLONG_DATA_DIR "/export-dirs.json";
    exists = std::filesystem::exists(exportDirConfigPath, ec);
    if (ec) {
        return LINGLONG_ERR("check export config file", ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }
    auto exportDirConfig =
      linglong::utils::serialize::LoadJSONFile<linglong::api::types::v1::ExportDirs>(
        exportDirConfigPath);
    if (!exportDirConfig) {
        return LINGLONG_ERR(
          fmt::format("failed to load export config file: {}", exportDirConfigPath));
    }

    // 如果存在lib/systemd目录，优先导出lib/systemd，否则导出share/systemd（为兼容旧应用，新应用应该逐步将配置文件放在lib/systemd目录下）
    exists = std::filesystem::exists(appEntriesDir / "lib/systemd/user", ec);
    if (ec) {
        return LINGLONG_ERR("Failed to check the existence of lib/systemd directory: {}", ec);
    }
    if (exists) {
        exportDirConfig->exportPaths.push_back("lib/systemd/user");
    } else {
        exportDirConfig->exportPaths.push_back("share/systemd/user");
    }

    // 导出应用entries目录下的所有文件到玲珑仓库的entries目录下
    for (const auto &path : exportDirConfig->exportPaths) {
        // This path is exported for every layer above and must always be commit-isolated.
        if (path == elfVerifyPath) {
            continue;
        }

        auto source = appEntriesDir / path;
        std::filesystem::path relativeDestination = path;
        // 将 share/systemd 目录下的文件导出到 lib/systemd 目录下
        if (path == "share/systemd/user") {
            relativeDestination = "lib/systemd/user";
        }

        // 检查源目录是否存在，跳过不存在的目录
        exists = std::filesystem::exists(source, ec);
        if (ec) {
            return LINGLONG_ERR(fmt::format("Failed to check file existence: {}", source), ec);
        }
        if (!exists) {
            continue;
        }
        auto ret = this->exportDir(item.info.id, source, rootEntriesDir, relativeDestination, 10);
        if (!ret.has_value()) {
            return ret;
        }
    }

    return LINGLONG_OK;
}

namespace {

// Build the script content for a wrapper script: each element of command is
// single-quoted for shell safety.
std::string buildWrapperScriptContent(const std::string &appID,
                                      const std::vector<std::string> &command)
{
    auto quotedAppID = common::strings::quoteBashArg(appID);

    std::string cmdArgs;
    for (const auto &arg : command) {
        if (!cmdArgs.empty()) {
            cmdArgs += ' ';
        }
        cmdArgs += common::strings::quoteBashArg(arg);
    }
    return fmt::format("#!/usr/bin/env sh\nexec ll-cli run {} -- {} \"$@\"\n",
                       quotedAppID,
                       cmdArgs);
}

// Content: #!/usr/bin/env sh\nexec ll-cli run <appID> -- <command...> "$@"
// The wrapper is created atomically with O_EXCL. If the file already exists (e.g. a
// previous version was installed), the creation is idempotent: identical content is a
// no-op and different content is overwritten, so the script always tracks the latest command.
utils::error::Result<void>
createBinaryWrapperScript(const std::filesystem::path &path,
                          const std::string &appID,
                          const std::vector<std::string> &command) noexcept
{
    LINGLONG_TRACE(fmt::format("create binary wrapper script {}", path.string()));

    auto dir = path.parent_path();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return LINGLONG_ERR(
          fmt::format("create directories for {}: {}", path.string(), ec.message()));
    }

    const std::string content = buildWrapperScriptContent(appID, command);

    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0755);
    if (fd < 0) {
        if (errno != EEXIST) {
            return LINGLONG_ERR(
              fmt::format("open {}: {}", path.string(), common::error::errorString(errno)));
        }

        // The wrapper already exists. Keep it untouched when the content matches, otherwise
        // overwrite so the exported command always reflects the latest version.
        auto existing = linglong::utils::readFile(path);
        if (existing && *existing == content) {
            return LINGLONG_OK;
        }
        fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd < 0) {
            return LINGLONG_ERR(fmt::format("open {} for overwrite: {}",
                                            path.string(),
                                            common::error::errorString(errno)));
        }
    }

    // fchmod ensures executable bit regardless of process umask
    if (::fchmod(fd, 0755) != 0) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("fchmod {}: {}", path.string(), common::error::errorString(errno)));
    }

    ssize_t written = ::write(fd, content.data(), content.size());
    if (written < 0) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("write to {}: {}", path.string(), common::error::errorString(errno)));
    }
    if (static_cast<size_t>(written) != content.size()) {
        ::close(fd);
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(fmt::format("partial write to {}", path.string()));
    }

    if (::close(fd) != 0) {
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
        return LINGLONG_ERR(
          fmt::format("close {}: {}", path.string(), common::error::errorString(errno)));
    }

    return LINGLONG_OK;
}
} // namespace

utils::error::Result<void>
OSTreeRepo::exportAppBinaries(const std::filesystem::path &rootEntriesDir,
                              const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export app binaries for {}", item.info.id));

    // The appid-named wrapper belongs to the selected main module.
    if (!isPrimaryModule(item.info.packageInfoV2Module)) {
        return LINGLONG_OK;
    }

    // command is required for app kind; guard defensively
    const auto &cmd = item.info.command.value_or(std::vector<std::string>{});
    if (cmd.empty()) {
        // A previous version may have exported a wrapper script. Drop it so entries/bin
        // matches the current (command-less) layer, consistent with the cleanup that
        // unexportAppEntries performs.
        LogW("Skipping binary export for {}: command field is empty; removing stale wrapper",
             item.info.id);
        auto staleBinDir = rootEntriesDir / "bin";
        auto staleAppBinDir = staleBinDir / "apps" / item.info.id;
        std::error_code staleEc;
        std::filesystem::remove(staleBinDir / item.info.id, staleEc);
        std::filesystem::remove_all(staleAppBinDir, staleEc);
        return LINGLONG_OK;
    }

    auto binDir = rootEntriesDir / "bin";
    // Actual scripts live under entries/bin/apps/APPID/bin/
    auto appBinDir = binDir / "apps" / item.info.id / "bin";

    // The entries/bin and entries/share dirs are not pre-created by tmpfiles
    // anymore; the wrapper script path below creates entries/bin/apps/<APPID>/bin,
    // while entries/share (referenced by the environment injection) is ensured here.
    std::error_code dirEc;
    std::filesystem::create_directories(rootEntriesDir / "share", dirEc);
    if (dirEc) {
        return LINGLONG_ERR(
          fmt::format("create {}: {}", (rootEntriesDir / "share").string(), dirEc.message()));
    }

    // Helper: create a wrapper script and a symlink in entries/bin/ pointing to it
    auto exportOne = [&](const std::string &name, const std::vector<std::string> &command) -> void {
        auto realScript = appBinDir / name;
        auto ret = createBinaryWrapperScript(realScript, item.info.id, command);
        if (!ret) {
            LogW("Failed to create binary script {} for {}: {}",
                 name,
                 item.info.id,
                 ret.error().message());
            return;
        }
        // Create relative symlink: entries/bin/<name> → apps/APPID/bin/<name>
        auto linkPath = binDir / name;
        auto target = std::filesystem::path("apps") / item.info.id / "bin" / name;
        std::error_code ec;
        if (std::filesystem::exists(linkPath, ec) || std::filesystem::is_symlink(linkPath, ec)) {
            // Already exists (e.g. upgrade); remove old link before creating new one
            std::filesystem::remove(linkPath, ec);
        }
        std::filesystem::create_symlink(target, linkPath, ec);
        if (ec) {
            LogW("Failed to create symlink {} → {} for {}: {}",
                 linkPath.string(),
                 target.string(),
                 item.info.id,
                 ec.message());
        }
    };

    // Always export a single script named after the appid, using the full command array
    exportOne(item.info.id, cmd);

    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::exportLayerSignData(const std::filesystem::path &rootEntriesDir,
                                const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("export sign data for {}", item.info.id));

    auto shouldExport = this->shouldExportSignData();
    if (!shouldExport) {
        return LINGLONG_ERR("check whether layer sign data should be exported", shouldExport);
    }
    if (!*shouldExport) {
        return LINGLONG_OK;
    }

    auto layerDir = getLayerDir(item);
    if (!layerDir) {
        return LINGLONG_ERR("get layer dir", layerDir);
    }

    auto source = layerDir->path() / "entries" / elfVerifyPath;
    std::error_code ec;
    auto exists = std::filesystem::exists(source, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("Failed to check file existence: {}", source), ec);
    }
    if (!exists) {
        return LINGLONG_OK;
    }

    auto relativeDestination = std::filesystem::path(elfVerifyPath) / item.commit;
    return this->exportDir(item.info.id, source, rootEntriesDir, relativeDestination, 10);
}

utils::error::Result<bool> OSTreeRepo::shouldExportSignData() const noexcept
{
    LINGLONG_TRACE("check whether layer sign data should be exported");

    const std::filesystem::path exportDirConfigPath = LINGLONG_DATA_DIR "/export-dirs.json";
    std::error_code ec;
    auto exists = std::filesystem::exists(exportDirConfigPath, ec);
    if (ec) {
        return LINGLONG_ERR("check export config file", ec);
    }
    if (!exists) {
        return false;
    }
    auto exportDirConfig =
      linglong::utils::serialize::LoadJSONFile<linglong::api::types::v1::ExportDirs>(
        exportDirConfigPath);
    if (!exportDirConfig) {
        return LINGLONG_ERR(
          fmt::format("failed to load export config file: {}", exportDirConfigPath));
    }

    return std::find(exportDirConfig->exportPaths.cbegin(),
                     exportDirConfig->exportPaths.cend(),
                     std::string{ elfVerifyPath })
      != exportDirConfig->exportPaths.cend();
}

utils::error::Result<void>
OSTreeRepo::unexportLayerSignData(const std::filesystem::path &rootEntriesDir,
                                  const api::types::v1::RepositoryCacheLayersItem &item) noexcept
{
    LINGLONG_TRACE(fmt::format("unexport sign data for {}", item.info.id));

    auto signDataDir = rootEntriesDir / elfVerifyPath / item.commit;
    std::error_code ec;
    std::filesystem::remove_all(signDataDir, ec);
    if (ec) {
        return LINGLONG_ERR(fmt::format("failed to remove sign data directory {}", signDataDir),
                            ec);
    }

    auto signDataRoot = rootEntriesDir / elfVerifyPath;
    auto exists = std::filesystem::exists(signDataRoot, ec);
    if (ec) {
        return LINGLONG_ERR("failed to check sign data directory", ec);
    }
    if (exists && std::filesystem::is_empty(signDataRoot, ec)) {
        std::filesystem::remove(signDataRoot, ec);
    }
    if (ec) {
        return LINGLONG_ERR("failed to remove empty sign data directory", ec);
    }

    return LINGLONG_OK;
}

utils::error::Result<std::vector<LayerView>> OSTreeRepo::selectDefaultViews() const noexcept
{
    LINGLONG_TRACE("select default views to publish");
    std::set<std::string> groups;
    std::set<std::string> applications;
    std::vector<LayerView> views;
    for (const auto &item :
         queryLocalLayers({ .deleted = false, .state = LayerState::Ready }, true)) {
        if (!groups.insert(mergeGroupKey(item)).second) {
            continue;
        }
        if (item.info.kind == "app"
            && !applications.insert(item.info.id + "/" + item.info.arch.front()).second) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto view = getDefaultView(*ref);
        if (view.empty()) {
            return LINGLONG_ERR("no default view to rebuild entries for " + ref->toString());
        }
        views.push_back(std::move(view));
    }
    return views;
}

utils::error::Result<void> OSTreeRepo::fixExportAllEntries() noexcept
{
    LINGLONG_TRACE("fix all exported entries");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto refreshed = cache->load();
    if (!refreshed) {
        return LINGLONG_ERR(refreshed);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    const auto exportVersion = getEntriesDir() / ".version";
    auto data = utils::readFile(exportVersion);
    if (data && data == LINGLONG_EXPORT_VERSION) {
        LogD("skip export entry, already exported: {} {}", exportVersion, *data);
        return LINGLONG_OK;
    }

    // Select views before clearing ownership so unpublished Ready content stays unselected.
    auto views = selectDefaultViews();
    if (!views) {
        return LINGLONG_ERR(views);
    }
    std::set<std::string> cleared;
    for (const auto &item : cache->queryExistingLayerItem()) {
        if (item.info.kind != "app" || !cleared.insert(mergeGroupKey(item)).second) {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto updated = updateActive(writeLock, *ref, std::nullopt);
        if (!updated) {
            return LINGLONG_ERR(updated);
        }
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    auto exported = exportAllEntries(writeLock, *views);
    if (!exported) {
        return LINGLONG_ERR(exported);
    }
    committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }
    auto completed = utils::writeFile(exportVersion, LINGLONG_EXPORT_VERSION);
    if (!completed) {
        return LINGLONG_ERR(completed);
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::exportAllEntries(
  const RepositoryWriteLock &writeLock, const std::vector<LayerView> &views) noexcept
{
    LINGLONG_TRACE("export all entries");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    std::error_code ec;
    const auto id = QUuid::createUuid().toString(QUuid::Id128);
    const auto entriesDir = repoDir / ("entries_new_" + id).toStdString();
    std::filesystem::create_directory(entriesDir, ec);
    if (ec) {
        return LINGLONG_ERR("create temp share directory", ec);
    }
    auto cleanup = utils::finally::finally([&entriesDir] {
        std::error_code error;
        std::filesystem::remove_all(entriesDir, error);
        if (error) {
            LogW("failed to clean temporary entries directory {}: {}",
                 entriesDir.string(),
                 error.message());
        }
    });

    for (const auto &item : cache->queryExistingLayerItem()) {
        auto signs = exportLayerSignData(entriesDir, item);
        if (!signs) {
            return LINGLONG_ERR(signs);
        }
    }

    std::vector<std::string> activationTargets;
    for (const auto &view : views) {
        for (const auto &layer : view) {
            auto directory = getLayerDir(layer);
            if (!directory) {
                return LINGLONG_ERR(directory);
            }
        }
        auto merged = ensureMerged(writeLock, view);
        if (!merged) {
            return LINGLONG_ERR(merged);
        }
        const auto primary = findPrimaryModule(view.begin(), view.end());
        if (primary == view.end()) {
            return LINGLONG_ERR("no Ready main module to rebuild entries");
        }
        activationTargets.push_back(*merged ? (*merged)->id : primary->commit);
        if (primary->info.kind == "app") {
            auto wrapper = exportAppBinaries(entriesDir, *primary);
            if (!wrapper) {
                return LINGLONG_ERR(wrapper);
            }

            for (const auto &layer : view) {
                auto exported = exportAppEntries(entriesDir, layer);
                if (!exported) {
                    return LINGLONG_ERR(exported);
                }
            }
        }
    }

    const auto currentEntries = getEntriesDir();
    const auto existsOldEntries = std::filesystem::exists(currentEntries, ec);
    if (ec) {
        return LINGLONG_ERR("check entries directory", ec);
    }
    if (!existsOldEntries) {
        std::filesystem::rename(entriesDir, currentEntries, ec);
        if (ec) {
            return LINGLONG_ERR("rename new entries directory", ec);
        }
    } else {
        const auto oldID = QUuid::createUuid().toString(QUuid::Id128).toStdString();
        const auto oldEntriesDir = repoDir / ("entries_old_" + oldID);
        std::filesystem::rename(currentEntries, oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("rename old share directory", ec);
        }
        std::filesystem::rename(entriesDir, currentEntries, ec);
        if (ec) {
            std::error_code restored;
            std::filesystem::rename(oldEntriesDir, currentEntries, restored);
            if (restored) {
                LogE("failed to restore entries directory: {}", restored.message());
            }
            return LINGLONG_ERR("create new share directory", ec);
        }
        std::filesystem::remove_all(oldEntriesDir, ec);
        if (ec) {
            return LINGLONG_ERR("remove old share directory", ec);
        }
    }

    for (std::size_t i = 0; i < views.size(); ++i) {
        auto ref = package::Reference::fromPackageInfo(views[i].front().info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        // Publishing defaults must preserve other prepared Ready generations.
        auto activated = updateActive(writeLock, *ref, activationTargets[i], views[i], false);
        if (!activated) {
            return LINGLONG_ERR(activated);
        }
    }
    updateSharedInfo();
    return LINGLONG_OK;
}

void OSTreeRepo::updateSharedInfo() noexcept
{
    auto defaultApplicationDir = this->repoDir / "entries/share/applications";
    // 自定义desktop安装路径
    auto desktopExportPath = std::string{ LINGLONG_EXPORT_PATH } + "/applications";
    auto customApplicationDir = this->repoDir / "entries" / desktopExportPath;
    auto mimeDataDir = this->repoDir / "entries/share/mime";

    std::vector<std::string> desktopDirs;
    std::error_code ec;
    if (std::filesystem::exists(defaultApplicationDir, ec)) {
        desktopDirs.emplace_back(defaultApplicationDir.string());
    }

    if (defaultApplicationDir != customApplicationDir) {
        if (std::filesystem::exists(customApplicationDir, ec)) {
            desktopDirs.emplace_back(customApplicationDir.string());
        } else {
            LogW("custom application dir {} does not exist, ignoring", customApplicationDir);
        }
    }

    // 更新 desktop cache
    if (!desktopDirs.empty()) {
        auto ret = utils::Cmd("update-desktop-cache").exec(desktopDirs);
        if (!ret) {
            LogW("failed to update desktop cache in {}", common::strings::join(desktopDirs, ' '));
        }
    }

    // 更新 mime type cache
    if (std::filesystem::exists(mimeDataDir, ec)) {
        auto ret = utils::Cmd("update-mime-cache").exec({ mimeDataDir });
        if (!ret) {
            LogW("failed to update mime type cache in {}: {}", mimeDataDir, ret.error());
        }
    }
}

std::vector<LayerItem> OSTreeRepo::getRefItems(const package::Reference &ref) const noexcept
{
    return cache->queryLayerItem(repoCacheQuery{ .id = ref.id,
                                                 .channel = ref.channel,
                                                 .version = ref.version.toString(),
                                                 .architecture = ref.arch.toString() });
}

LayerView OSTreeRepo::getDefaultView(const package::Reference &ref) const noexcept
{
    return selectView(ref);
}

LayerView OSTreeRepo::getActiveView(const package::Reference &ref) const noexcept
{
    return selectView(ref, nullptr, true);
}

LayerView OSTreeRepo::getUsableView(const package::Reference &ref) const noexcept
{
    auto view = selectView(ref, nullptr, false, true);
    if (view.size() == 1 && !getLayerDir(view.front())) {
        return {};
    }
    return view;
}

bool OSTreeRepo::hasViewDirectory(const package::Reference &ref,
                                  const LayerView &view) const noexcept
{
    std::map<std::string, std::string> modules;
    for (const auto &item : view) {
        modules.emplace(item.info.packageInfoV2Module, item.commit);
    }
    return getMergedModuleDirForView(ref, modules).has_value();
}

LayerView
OSTreeRepo::selectView(const package::Reference &ref,
                       std::optional<api::types::v1::RepositoryCacheMergedItem> *selectedMerge,
                       bool activeOnly,
                       bool requireDirectory) const noexcept
{
    if (selectedMerge) {
        selectedMerge->reset();
    }
    if (!cache) {
        return {};
    }

    const auto ready = cache->queryLayerItem({ .id = ref.id,
                                               .channel = ref.channel,
                                               .version = ref.version.toString(),
                                               .deleted = false,
                                               .architecture = ref.arch.toString(),
                                               .state = LayerState::Ready });
    const auto mergedItems = cache->queryMergedItems();
    if (std::none_of(ready.begin(), ready.end(), [](const auto &item) {
            return item.info.packageInfoV2Module == "binary"
              || item.info.packageInfoV2Module == "runtime";
        })) {
        return {};
    }

    const auto primaryActive = std::find_if(ready.begin(), ready.end(), [](const auto &item) {
        return item.active.value_or(false)
          && (item.info.packageInfoV2Module == "binary"
              || item.info.packageInfoV2Module == "runtime");
    });
    const auto group = mergeGroupKey(ready.front());
    const api::types::v1::RepositoryCacheMergedItem *selected = nullptr;
    if (mergedItems) {
        for (const auto &merged : *mergedItems) {
            if (merged.name != group || merged.deleted.value_or(false) || merged.commits.empty()
                || (activeOnly && !merged.active.value_or(false))) {
                continue;
            }
            if (!merged.active.value_or(false) && primaryActive != ready.end()) {
                continue;
            }
            const bool usable =
              std::all_of(merged.commits.begin(), merged.commits.end(), [&](const auto &commit) {
                  return std::any_of(ready.begin(), ready.end(), [&](const auto &item) {
                      return item.commit == commit;
                  });
              });
            std::error_code ec;
            if (!usable
                || (requireDirectory
                    && !std::filesystem::is_directory(repoDir / "merged" / merged.id, ec))) {
                continue;
            }
            if (merged.active.value_or(false)) {
                selected = &merged;
                break;
            }
            if (!selected || merged.commits.size() >= selected->commits.size()) {
                selected = &merged;
            }
        }
    }

    if (selected) {
        LayerView view;
        for (const auto &commit : selected->commits) {
            auto item = std::find_if(ready.begin(), ready.end(), [&](const auto &candidate) {
                return candidate.commit == commit;
            });
            view.push_back(*item);
        }
        if (selectedMerge) {
            *selectedMerge = *selected;
        }
        return view;
    }

    if (primaryActive != ready.end()) {
        return { *primaryActive };
    }
    if (activeOnly) {
        return {};
    }

    if (!requireDirectory) {
        return getReadyView(ref);
    }

    for (const auto &module : { "binary", "runtime" }) {
        auto primary = std::find_if(ready.rbegin(), ready.rend(), [&](const auto &item) {
            return mergeGroupKey(item) == group && isReady(item)
              && item.info.packageInfoV2Module == module;
        });
        if (primary != ready.rend()) {
            return { *primary };
        }
    }
    return {};
}

LayerView OSTreeRepo::getReadyView(const package::Reference &ref) const noexcept
{
    LayerView view;
    std::set<std::string> modules;
    for (const auto &item : getRefItems(ref)) {
        if (isReady(item)) {
            modules.insert(item.info.packageInfoV2Module);
        }
    }

    for (const auto &module : modules) {
        auto item = getRefModuleItem(ref, module);
        if (item && isReady(*item)) {
            view.push_back(std::move(*item));
        }
    }
    return view;
}

std::optional<LayerItem> OSTreeRepo::getRefModuleItem(const package::Reference &ref,
                                                      const std::string &module) const noexcept
{
    const auto allItems = getRefItems(ref);
    auto items = allItems;
    items.erase(std::remove_if(items.begin(),
                               items.end(),
                               [&](const auto &item) {
                                   return item.info.packageInfoV2Module != module;
                               }),
                items.end());
    const auto mergedItems = cache->queryMergedItems();
    if (items.empty()) {
        return std::nullopt;
    }
    const auto group = mergeGroupKey(items.front());
    if (mergedItems) {
        for (const auto &merged : *mergedItems) {
            if (merged.name != group || !merged.active.value_or(false)
                || merged.deleted.value_or(false)) {
                continue;
            }
            if (!std::all_of(merged.commits.begin(), merged.commits.end(), [&](const auto &commit) {
                    return std::any_of(allItems.begin(), allItems.end(), [&](const auto &item) {
                        return item.commit == commit && isReady(item);
                    });
                })) {
                continue;
            }
            auto selected = std::find_if(items.begin(), items.end(), [&](const auto &item) {
                return isReady(item)
                  && std::find(merged.commits.begin(), merged.commits.end(), item.commit)
                  != merged.commits.end();
            });
            if (selected != items.end()) {
                return *selected;
            }
        }
    }
    auto active = std::find_if(items.begin(), items.end(), [](const auto &item) {
        return isReady(item) && item.active.value_or(false);
    });
    if (active != items.end()) {
        return *active;
    }
    // Cache insertion order gives a deterministic fallback when publication is unknown.
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if (mergeGroupKey(*it) == group && it->info.packageInfoV2Module == module && isReady(*it)) {
            return *it;
        }
    }
    auto pending = std::find_if(items.begin(), items.end(), [](const auto &item) {
        return !item.deleted.value_or(false) && item.state != LayerState::Removing;
    });
    return pending != items.end() ? *pending : items.front();
}

utils::error::Result<LayerItem> OSTreeRepo::stageLayer(const RepositoryWriteLock &writeLock,
                                                       LayerItem item) noexcept
{
    LINGLONG_TRACE("stage acquired layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    item.state = LayerState::CheckingOut;
    item.deleted = false;

    auto added = cache->addLayerItem(item);
    if (!added) {
        return LINGLONG_ERR(added);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    return item;
}

utils::error::Result<LayerItem> OSTreeRepo::checkoutLayer(const RepositoryWriteLock &writeLock,
                                                          LayerItem item) noexcept
{
    LINGLONG_TRACE("checkout acquired layer");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }

    if (item.deleted.value_or(false) || item.state == LayerState::Removing || !item.state) {
        return LINGLONG_ERR("layer cannot be installed");
    }

    if (needsCheckout(item)) {
        auto dir = prepareLayerDirectory(item);
        if (!dir) {
            return LINGLONG_ERR(dir);
        }

        item.state = LayerState::Merging;
        auto updated = cache->updateLayerItems({ item });
        if (!updated) {
            return LINGLONG_ERR(updated);
        }

        auto committed = cache->commit();
        if (!committed) {
            return LINGLONG_ERR(committed);
        }
    }

    return item;
}

// Prepared inputs can include reused Ready layers. Only Merging inputs change state.
utils::error::Result<void> OSTreeRepo::commitLayers(const RepositoryWriteLock &writeLock,
                                                    std::vector<LayerItem> items,
                                                    LayerView *view) noexcept
{
    LINGLONG_TRACE("prepare complete module view");
    if (!writeLock.owns(repoDir) || items.empty()) {
        return LINGLONG_ERR("cannot commit an empty or unlocked module batch");
    }
    auto ref = package::Reference::fromPackageInfo(items.front().info);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    auto target = getDefaultView(*ref);
    const auto isPrimary = [](const LayerItem &item) {
        return isPrimaryModule(item.info.packageInfoV2Module);
    };
    if (std::any_of(items.begin(), items.end(), isPrimary)) {
        target.erase(std::remove_if(target.begin(), target.end(), isPrimary), target.end());
    }

    for (const auto &item : items) {
        target.erase(std::remove_if(target.begin(),
                                    target.end(),
                                    [&](const auto &old) {
                                        return old.info.packageInfoV2Module
                                          == item.info.packageInfoV2Module;
                                    }),
                     target.end());
        target.push_back(item);
    }
    auto merged = ensureMerged(writeLock, target);
    if (!merged) {
        return LINGLONG_ERR(merged);
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    auto finished = finishLayerView(writeLock, target);
    if (!finished) {
        return LINGLONG_ERR(finished);
    }
    committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    if (view) {
        *view = std::move(target);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::finishLayerView(const RepositoryWriteLock &writeLock,
                                                       LayerView &view) noexcept
{
    LINGLONG_TRACE("complete module exports");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot modify repository without its write lock");
    }
    if (std::any_of(view.begin(), view.end(), [](const auto &item) {
            return !isReady(item);
        })) {
        std::error_code ec;
        std::filesystem::create_directories(getEntriesDir(), ec);
        if (ec) {
            return LINGLONG_ERR("cannot create entries directory", ec);
        }
    }
    LayerView changed;
    for (auto &item : view) {
        if (isReady(item)) {
            continue;
        }
        auto directory = getLayerDir(item);
        if (!directory) {
            return LINGLONG_ERR(directory);
        }
        auto exported = exportLayerSignData(getEntriesDir(), item);
        if (!exported) {
            return LINGLONG_ERR(exported);
        }
        item.state = LayerState::Ready;
        item.deleted = false;
        item.active = false;
        changed.push_back(item);
    }
    if (!changed.empty()) {
        auto saved = cache->updateLayerItems(changed);
        if (!saved) {
            return LINGLONG_ERR(saved);
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<api::types::v1::RepositoryCacheLayersItem>
OSTreeRepo::getLayerItem(const package::Reference &ref, std::string module) const noexcept
{
    LINGLONG_TRACE(fmt::format("get latest layer of {}", ref.toString()));
    if (module == "runtime") {
        module = "binary";
    }

    auto item = getRefModuleItem(ref, module);
    if (module == "binary" && (!item || !isReady(*item))) {
        auto legacy = getRefModuleItem(ref, "runtime");
        if (!item || item->state == LayerState::Removing || (legacy && isReady(*legacy))) {
            item = std::move(legacy);
        }
    }
    if (!item || item->state == LayerState::Removing) {
        return LINGLONG_ERR("failed to query layer " + ref.toString() + "/" + module);
    }
    return std::move(*item);
}

std::filesystem::path OSTreeRepo::layerPath(const std::string &commit) const noexcept
{
    return this->repoDir / "layers" / commit;
}

auto OSTreeRepo::getLayerDir(const std::string &commit) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from commit {}", commit));

    auto dir = this->layerPath(commit);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return LINGLONG_ERR(fmt::format("{} doesn't exist", dir));
    }

    return dir;
}

auto OSTreeRepo::getLayerDir(const api::types::v1::RepositoryCacheLayersItem &layer) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from layer {}", layer.commit));
    return getLayerDir(layer.commit);
}

auto OSTreeRepo::getLayerDir(const package::Reference &ref,
                             const std::string &module) const noexcept
  -> utils::error::Result<package::LayerDir>
{
    LINGLONG_TRACE(fmt::format("get dir from ref {}", ref.toString()));

    auto layer = this->getLayerItem(ref, module);
    if (!layer) {
        LogD("no such item: {}/{}:{}", ref.toString(), module, layer.error().message());
        return LINGLONG_ERR(layer);
    }

    if (!isReady(*layer)) {
        return LINGLONG_ERR("layer is not an available candidate");
    }
    return getLayerDir(*layer);
}

// get all module list
utils::error::Result<std::vector<std::string>> OSTreeRepo::getRemoteModuleList(
  const package::Reference &ref, const api::types::v1::Repo &repo) const noexcept
{
    LINGLONG_TRACE("get remote module list");
    auto fuzzy =
      package::FuzzyReference::create(ref.channel, ref.id, ref.version.toString(), ref.arch);
    if (!fuzzy.has_value()) {
        return LINGLONG_ERR("create fuzzy reference", fuzzy);
    }
    auto list = this->searchRemote(*fuzzy, repo, true);
    if (!list.has_value()) {
        return LINGLONG_ERR("list remote reference", fuzzy);
    }
    if (list->size() == 0) {
        return {};
    }

    std::vector<std::string> modules;
    for (const auto &ref : *list) {
        modules.emplace_back(ref.packageInfoV2Module);
    }
    std::sort(modules.begin(), modules.end());
    auto it = std::unique(modules.begin(), modules.end());
    modules.erase(it, modules.end());
    return modules;
}

// get all module list
std::vector<std::string> OSTreeRepo::getModuleList(const package::Reference &ref) const noexcept
{
    repoCacheQuery query{
        .id = ref.id,
        .repo = std::nullopt,
        .channel = ref.channel,
        .version = ref.version.toString(),
        .architecture = ref.arch.toString(),
    };
    auto layers = this->cache->queryLayerItem(query);
    layers.erase(std::remove_if(layers.begin(),
                                layers.end(),
                                [](const auto &item) {
                                    return !isReady(item);
                                }),
                 layers.end());
    // 按module字母从小到大排序，提前排序以保证后面的commits比较
    std::sort(layers.begin(),
              layers.end(),
              [](const api::types::v1::RepositoryCacheLayersItem &lhs,
                 const api::types::v1::RepositoryCacheLayersItem &rhs) {
                  return lhs.info.packageInfoV2Module < rhs.info.packageInfoV2Module;
              });

    std::vector<std::string> modules;
    modules.reserve(layers.size());
    for (auto &item : layers) {
        if (modules.empty() || modules.back() != item.info.packageInfoV2Module) {
            modules.push_back(item.info.packageInfoV2Module);
        }
    }
    return modules;
}

// Select the best available view: Active first, then the largest usable merge, then the main layer.
utils::error::Result<package::LayerDir>
OSTreeRepo::getMergedModuleDir(const package::Reference &ref,
                               std::vector<std::string> *selectedModules,
                               LayerView *selectedLayers) const noexcept
{
    LINGLONG_TRACE(fmt::format("get merge dir from ref {}", ref.toString()));
    LogD("getMergedModuleDir: {}", ref.toString());
    std::optional<api::types::v1::RepositoryCacheMergedItem> merged;
    const auto view = selectView(ref, &merged, false, true);
    if (view.empty()) {
        return LINGLONG_ERR("no available module view for " + ref.toString());
    }

    auto directory = merged ? utils::error::Result<package::LayerDir>{ package::LayerDir{
                                repoDir / "merged" / merged->id } }
                            : getLayerDir(view.front());
    if (!directory) {
        return LINGLONG_ERR(directory);
    }
    if (selectedModules) {
        selectedModules->clear();
        for (const auto &item : view) {
            selectedModules->push_back(item.info.packageInfoV2Module);
        }
    }
    if (selectedLayers) {
        *selectedLayers = view;
    }
    return directory;
}

// Select only the requested modules for a build or run context.
// The returned TempLayerDir owns and removes the directory automatically.
utils::error::Result<package::TempLayerDir>
OSTreeRepo::createTempMergedModuleDir(const package::Reference &ref,
                                      const std::vector<std::string> &loadModules,
                                      LayerView *selectedLayers) const noexcept
{
    LINGLONG_TRACE("merge selected modules");
    LayerView layers;
    const auto optimal = getDefaultView(ref);
    for (const auto &module : loadModules) {
        auto selected = std::find_if(optimal.begin(), optimal.end(), [&](const auto &item) {
            return item.info.packageInfoV2Module == module;
        });
        auto item = selected != optimal.end() ? utils::error::Result<LayerItem>{ *selected }
                                              : getLayerItem(ref, module);
        if (!item || !isReady(*item)) {
            return LINGLONG_ERR("module is not an available candidate");
        }
        layers.push_back(*item);
    }
    auto merged = createTempMergedModuleDir(layers);
    if (merged && selectedLayers) {
        *selectedLayers = std::move(layers);
    }
    return merged;
}

utils::error::Result<LayerItem>
OSTreeRepo::getLayerItemByCommit(const package::Reference &ref,
                                 const std::string &module,
                                 const std::string &commit) const noexcept
{
    LINGLONG_TRACE("resolve recorded module commit");
    for (const auto &item : getRefItems(ref)) {
        if (item.info.packageInfoV2Module == module && item.commit == commit
            && item.state == LayerState::Ready) {
            return item;
        }
    }
    return LINGLONG_ERR("recorded module is missing or not Ready: " + ref.toString() + "/"
                        + module);
}

utils::error::Result<LayerView> OSTreeRepo::getLayerView(
  const package::Reference &ref, const std::map<std::string, std::string> &modules) const noexcept
{
    LINGLONG_TRACE("resolve recorded module view");
    if (modules.empty()) {
        return LINGLONG_ERR("recorded module view is empty");
    }
    LayerView view;
    for (const auto &[module, commit] : modules) {
        auto item = getLayerItemByCommit(ref, module, commit);
        if (!item) {
            return LINGLONG_ERR(item);
        }
        view.push_back(*item);
    }
    return view;
}

utils::error::Result<package::LayerDir> OSTreeRepo::getMergedModuleDirForView(
  const package::Reference &ref, const std::map<std::string, std::string> &modules) const noexcept
{
    LINGLONG_TRACE("find directory for recorded module view");
    auto view = getLayerView(ref, modules);
    if (!view) {
        return LINGLONG_ERR(view);
    }
    if (view->size() == 1) {
        return getLayerDir(view->front());
    }
    std::vector<std::string> commits;
    for (const auto &item : *view) {
        commits.push_back(item.commit);
    }
    std::sort(commits.begin(), commits.end());
    const auto records = cache->queryMergedItems();
    if (records) {
        for (const auto &record : *records) {
            auto recorded = record.commits;
            std::sort(recorded.begin(), recorded.end());
            std::error_code ec;
            if (record.name == ref.toString() && recorded == commits
                && std::filesystem::is_directory(repoDir / "merged" / record.id, ec)) {
                return package::LayerDir(repoDir / "merged" / record.id);
            }
        }
    }
    return LINGLONG_ERR("no merged directory for recorded view");
}

utils::error::Result<package::TempLayerDir> OSTreeRepo::createTempMergedModuleDirForView(
  const package::Reference &ref, const std::map<std::string, std::string> &modules) const noexcept
{
    LINGLONG_TRACE("recreate recorded module view");
    auto view = getLayerView(ref, modules);
    if (!view) {
        return LINGLONG_ERR(view);
    }
    return createTempMergedModuleDir(*view);
}

utils::error::Result<package::TempLayerDir>
OSTreeRepo::createTempMergedModuleDir(const LayerView &layers) const noexcept
{
    LINGLONG_TRACE("checkout exact commits to temporary merged directory");
    auto mergedDir = this->repoDir / "merged";
    std::error_code ec;
    std::filesystem::create_directories(mergedDir, ec);
    if (ec) {
        return LINGLONG_ERR("cannot create merged directory", ec);
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::vector<std::string> commits;

    // ADD_FILES keeps files from the first checkout. Keep the main module first so its
    // info.json describes the merged layer.
    auto ordered = layers;
    std::sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) {
        return a.info.packageInfoV2Module < b.info.packageInfoV2Module;
    });
    const auto primary = findPrimaryModule(ordered.begin(), ordered.end());
    if (primary != ordered.end()) {
        std::iter_swap(ordered.begin(), primary);
    }
    for (const auto &layer : ordered) {
        commits.push_back(layer.commit);
        hash.addData(QString::fromStdString(layer.commit).toUtf8());
    }
    if (commits.empty()) {
        return LINGLONG_ERR("not found any layer");
    }
    // 合并layer，生成临时merged目录
    const QString mergeID = hash.result().toHex();
    auto temporaryDirectory =
      utils::TemporaryDirectory::create("tmp_" + mergeID.toStdString() + "_", mergedDir);
    if (!temporaryDirectory) {
        return LINGLONG_ERR("failed to create temporary merged module directory",
                            temporaryDirectory);
    }
    const auto mergeTmp = temporaryDirectory->path();
    for (const auto &commit : commits) {
        int root = open("/", O_DIRECTORY);
        auto _ = utils::finally::finally([root]() {
            close(root);
        });
        g_autoptr(GError) gErr = nullptr;
        OstreeRepoCheckoutAtOptions opt = {};
        opt.overwrite_mode = OSTREE_REPO_CHECKOUT_OVERWRITE_ADD_FILES;
        if (ostree_repo_checkout_at(this->ostreeRepo.get(),
                                    &opt,
                                    root,
                                    mergeTmp.relative_path().c_str(),
                                    commit.c_str(),
                                    nullptr,
                                    &gErr)
            == FALSE) {
            return LINGLONG_ERR(
              fmt::format("ostree_repo_checkout_at {} {}", mergeTmp, ptr_view(gErr)));
        }
    }

    return package::TempLayerDir{ std::move(*temporaryDirectory) };
}

utils::error::Result<void> OSTreeRepo::retireMerged(const RepositoryWriteLock &writeLock,
                                                    const package::Reference &ref) const noexcept
{
    LINGLONG_TRACE("retire superseded merge generations");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto merged = cache->queryMergedItems();
    if (!merged) {
        return LINGLONG_OK;
    }
    // An old active view remains usable until a complete new view is published.
    if (!isReferenceActive(ref)) {
        return LINGLONG_OK;
    }
    auto primary = getLayerItem(ref);
    if (!primary) {
        return LINGLONG_ERR(primary);
    }
    if (markSupersededMerged(primary->commit, *merged)) {
        return cache->updateItems({}, *merged);
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
OSTreeRepo::collectMerged(const std::vector<std::string> &busyReferences) noexcept
{
    LINGLONG_TRACE("collect obsolete merge generations");
    RepositoryWriteLock writeLock(repoDir);
    if (!writeLock) {
        return LINGLONG_ERR("cannot lock repository");
    }
    auto loaded = cache->load();
    if (!loaded) {
        return LINGLONG_ERR(loaded);
    }

    utils::Transaction transaction;
    transaction.addRollBack([this]() noexcept {
        auto loaded = cache->load();
        if (!loaded) {
            LogE("failed to reload repository cache: {}", loaded.error());
        }
    });

    // Repair superseded generations left by older writers before collecting directories.
    for (const auto &item : cache->queryExistingLayerItem()) {
        if (item.info.packageInfoV2Module != "binary"
            && item.info.packageInfoV2Module != "runtime") {
            continue;
        }
        auto ref = package::Reference::fromPackageInfo(item.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }

        auto retired = retireMerged(writeLock, *ref);
        if (!retired) {
            return LINGLONG_ERR(retired);
        }
    }

    auto committed = cache->commit();
    if (!committed) {
        return LINGLONG_ERR(committed);
    }

    auto merged = cache->queryMergedItems();
    if (!merged) {
        return LINGLONG_OK;
    }
    bool changed = false;
    for (auto it = merged->begin(); it != merged->end();) {
        // Older records without a resolvable owner are retained conservatively.
        if (it->active.value_or(false) || !it->deleted.value_or(false) || !it->name
            || !package::Reference::parse(*it->name)
            || std::find(busyReferences.begin(), busyReferences.end(), *it->name)
              != busyReferences.end()) {
            ++it;
            continue;
        }
        const std::filesystem::path id(it->id);
        if (id.empty() || id.filename() != id || id == "." || id == "..") {
            return LINGLONG_ERR("invalid merge generation path");
        }
        std::error_code ec;
        std::filesystem::remove_all(repoDir / "merged" / id, ec);
        if (ec) {
            return LINGLONG_ERR("failed to remove obsolete merge generation", ec);
        }
        // Delete the record last so a failed filesystem cleanup can be retried.
        it = merged->erase(it);
        changed = true;
    }
    if (changed) {
        auto updated = cache->updateMergedItems(*merged);
        if (!updated) {
            return LINGLONG_ERR(updated);
        }
        auto saved = cache->commit();
        if (!saved) {
            return LINGLONG_ERR(saved);
        }
    }
    transaction.commit();
    return LINGLONG_OK;
}

utils::error::Result<std::optional<api::types::v1::RepositoryCacheMergedItem>>
OSTreeRepo::ensureMerged(const RepositoryWriteLock &writeLock,
                         std::vector<LayerItem> items) const noexcept
{
    LINGLONG_TRACE("ensure merged modules");
    if (!writeLock.owns(repoDir)) {
        return LINGLONG_ERR("cannot modify repository without its write lock");
    }
    if (items.empty()) {
        return std::optional<api::types::v1::RepositoryCacheMergedItem>{};
    }

    const auto group = mergeGroupKey(items.front());
    for (const auto &item : items) {
        if (mergeGroupKey(item) != group) {
            return LINGLONG_ERR("merged modules must belong to one reference");
        }
    }

    // Keep a stable order for the generation ID and prefer the main module's metadata.
    std::sort(items.begin(), items.end(), [](const auto &lhs, const auto &rhs) {
        return lhs.info.packageInfoV2Module < rhs.info.packageInfoV2Module;
    });
    const auto primary = findPrimaryModule(items.begin(), items.end());
    if (primary == items.end()) {
        return LINGLONG_ERR("cannot merge modules without a main module");
    }

    if (items.size() == 1) {
        return std::optional<api::types::v1::RepositoryCacheMergedItem>{};
    }

    std::iter_swap(items.begin(), primary);

    std::vector<std::string> commits;
    std::vector<std::string> modules;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const auto &item : items) {
        commits.push_back(item.commit);
        modules.push_back(item.info.packageInfoV2Module);
        hash.addData(QString::fromStdString(item.commit).toUtf8());
    }
    const auto mergeID = hash.result().toHex().toStdString();

    std::error_code ec;
    const auto mergedDir = repoDir / "merged";
    auto mergedItems =
      cache->queryMergedItems().value_or(std::vector<api::types::v1::RepositoryCacheMergedItem>{});
    auto existing = std::find_if(mergedItems.begin(), mergedItems.end(), [&](const auto &item) {
        return item.id == mergeID;
    });
    const auto mergeOutput = mergedDir / mergeID;
    auto deployed = hasDeployment(mergeOutput);
    if (!deployed) {
        return LINGLONG_ERR(deployed);
    }
    if (existing != mergedItems.end() && existing->commits == commits && *deployed) {
        if (existing->deleted.value_or(false)) {
            existing->deleted = false;
            auto updated = cache->updateMergedItems(mergedItems);
            if (!updated) {
                return LINGLONG_ERR(updated);
            }
        }
        return std::optional<api::types::v1::RepositoryCacheMergedItem>{ std::move(*existing) };
    }

    if (!*deployed) {
        auto directory = createTempMergedModuleDir(items);
        if (!directory) {
            return LINGLONG_ERR(directory);
        }
        std::filesystem::remove_all(mergeOutput, ec);
        if (ec) {
            return LINGLONG_ERR("clean merge dir", ec);
        }
        std::filesystem::rename(directory->path(), mergeOutput, ec);
        if (ec) {
            return LINGLONG_ERR("rename merge dir", ec);
        }
    }

    api::types::v1::RepositoryCacheMergedItem merged{
        .active = existing != mergedItems.end() ? existing->active : std::nullopt,
        .binaryCommit = items.front().commit,
        .commits = commits,
        .deleted = false,
        .id = mergeID,
        .modules = modules,
        .name = group,
    };
    if (existing == mergedItems.end()) {
        mergedItems.push_back(merged);
    } else {
        *existing = merged;
    }
    auto updated = cache->updateMergedItems(mergedItems);
    if (!updated) {
        return LINGLONG_ERR(updated);
    }
    return std::optional<api::types::v1::RepositoryCacheMergedItem>{ std::move(merged) };
}

utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>
OSTreeRepo::listLocalBy(const linglong::repo::repoCacheQuery &query,
                        bool preferActive) const noexcept
{
    return queryLocalLayers(query, preferActive);
}

std::vector<LayerItem> OSTreeRepo::queryLocalLayers(const repoCacheQuery &query,
                                                    bool preferActive) const noexcept
{
    auto items = cache->queryLayerItem(query);
    if (!preferActive || items.empty()) {
        return items;
    }

    const auto mergedItems = cache->queryMergedItems();
    std::map<std::string, std::vector<LayerItem>> readyGroups;
    for (const auto &layer : cache->queryExistingLayerItem()) {
        if (isReady(layer)) {
            readyGroups[mergeGroupKey(layer)].push_back(layer);
        }
    }

    std::map<std::string, bool> active;
    for (const auto &item : items) {
        if (!isReady(item)) {
            continue;
        }
        auto group = mergeGroupKey(item);
        if (active.find(group) == active.end()) {
            active.emplace(group, activeViewMatches(readyGroups.at(group), mergedItems, false));
        }
    }

    // The cache already sorts by descending version; preserve that order within each partition.
    const auto activeEnd = std::stable_partition(items.begin(), items.end(), [&](const auto &item) {
        return isReady(item) && active.at(mergeGroupKey(item));
    });
    std::stable_partition(items.begin(), activeEnd, [&](const auto &item) {
        if (item.active.value_or(false)) {
            return true;
        }
        return mergedItems
          && std::any_of(mergedItems->begin(), mergedItems->end(), [&](const auto &merged) {
                   return merged.active.value_or(false) && !merged.deleted.value_or(false)
                     && std::find(merged.commits.begin(), merged.commits.end(), item.commit)
                     != merged.commits.end();
               });
    });
    return items;
}

QString getOriginRawExec(const QString &execArgs, [[maybe_unused]] const QString &id)
{
    // Note: These strings have appeared in the app-conf-generator.sh of linglong-builder.
    // We need to remove them.

    const QString oldExec = "--exec ";
    const QString newExec = "-- ";

    auto index = execArgs.indexOf(oldExec);
    if (index != -1) {
        return execArgs.mid(index + oldExec.length());
    }

    index = execArgs.indexOf(newExec);
    if (index != -1) {
        return execArgs.mid(index + newExec.length());
    }

    LogE("'-- ' or '--exec ' is not exist in {}, return an empty string", execArgs.toStdString());
    return "";
}

QString buildDesktopExec(QString origin, const QString &appID) noexcept
{
    auto newExec = QString{ "%1 run %2 " }.arg(LINGLONG_CLIENT_PATH, appID);

    if (origin.isEmpty()) {
        Q_ASSERT(false);
        return newExec;
    }

    auto *begin = origin.begin();
    while (true) {
        if (begin == origin.end()) {
            break;
        }

        begin = std::find(begin, origin.end(), '%');
        if (begin == origin.end()) {
            break;
        }

        auto *next = begin + 1;
        if (next == origin.end()) {
            break;
        }

        if (*next == '%') {
            begin = next + 1;
            continue;
        }

        QString code{ *next };
        switch (next->toLatin1()) {
        case 'f':
            [[fallthrough]];
        case 'F': {
            origin.insert(next - origin.begin(), '%');
            auto tmp = QString{ "--file %%1 -- -- %2" }.arg(std::move(code), std::move(origin));
            newExec.append(tmp);
            return newExec;
        }
        case 'u':
            [[fallthrough]];
        case 'U': {
            origin.insert(next - origin.begin(), '%');
            auto tmp = QString{ "--url %%1 -- -- %2" }.arg(std::move(code), std::move(origin));
            newExec.append(tmp);
            return newExec;
        }
        default: {
            LogD("no need to mapping {}", next->toLatin1());
        } break;
        }

        break;
    }

    return newExec.append(QString{ "-- %1" }.arg(origin));
}

utils::error::Result<void> desktopFileRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite desktop file {}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    const auto groups = file->getGroups();
    // set Exec
    for (const auto &group : groups) {
        auto hasExecRet = file->hasKey("Exec", group);
        if (!hasExecRet) {
            return LINGLONG_ERR(hasExecRet);
        }
        const auto &hasExec = *hasExecRet;
        if (!hasExec) {
            LogW("No Exec section in {} group, set a default value", group.toStdString());
            auto defaultExec = QString("%1 run %2").arg(LINGLONG_CLIENT_PATH, id);
            file->setValue("Exec", defaultExec, group);
            continue;
        }

        auto originExec = file->getValue<QString>("Exec", group);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }
        const auto &originExecStr = originExec->toStdString();

        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        file->setValue("Exec", buildDesktopExec(rawExec, id), group);
    }

    file->setValue("TryExec", LINGLONG_CLIENT_PATH, common::GKeyFileWrapper::DesktopEntry);
    file->setValue("X-linglong", id, common::GKeyFileWrapper::DesktopEntry);

    // save file
    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> dbusServiceRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite dbus service file {}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    auto hasExecRet = file->hasKey("Exec", common::GKeyFileWrapper::DBusService);
    if (!hasExecRet) {
        return LINGLONG_ERR(hasExecRet);
    }
    const auto &hasExec = *hasExecRet;
    if (!hasExec) {
        LogW("DBus service {} has no Exec Section.", filePath.toStdString());
        return LINGLONG_OK;
    }

    auto originExec = file->getValue<QString>("Exec", common::GKeyFileWrapper::DBusService);
    if (!originExec) {
        return LINGLONG_ERR(originExec);
    }

    auto rawExec = *originExec;
    if (originExec->contains(LINGLONG_CLIENT_NAME)) {
        LogD("The Exec section in {} has been generated, rewrite again.", filePath.toStdString());
        rawExec = getOriginRawExec(*originExec, id);
    }

    auto newExec = QString("%1 run %2 -- %3").arg(LINGLONG_CLIENT_PATH, id, rawExec);
    file->setValue("Exec", newExec, common::GKeyFileWrapper::DBusService);

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> systemdServiceRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite systemd user service {}", filePath.toStdString()));

    // Related doc: https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html
    // NOTE: The key is allowed to be repeated in the service group
    QStringList execKeys{ "ExecStart", "ExecStartPost", "ExecCondition",
                          "ExecStop",  "ExecStopPost",  "ExecReload" };
    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    auto keysRet = file->getkeys(common::GKeyFileWrapper::SystemdService);
    if (!keysRet) {
        return LINGLONG_ERR(keysRet);
    }
    const auto &keys = *keysRet;

    for (const auto &key : keys) {
        if (!execKeys.contains(key)) {
            continue;
        }

        auto originExec = file->getValue<QString>(key, common::GKeyFileWrapper::SystemdService);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }

        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        auto newExec = QString("%1 run %2 -- %3").arg(LINGLONG_CLIENT_PATH, id, rawExec);
        file->setValue(key, newExec, common::GKeyFileWrapper::SystemdService);
    }

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> contextMenuRewrite(const QString &filePath, const QString &id)
{
    LINGLONG_TRACE(fmt::format("rewrite context menu{}", filePath.toStdString()));

    auto file = common::GKeyFileWrapper::New(filePath);
    if (!file) {
        return LINGLONG_ERR(file);
    }

    const auto groups = file->getGroups();
    // set Exec
    for (const auto &group : groups) {
        auto hasExecRet = file->hasKey("Exec", group);
        if (!hasExecRet) {
            return LINGLONG_ERR(hasExecRet);
        }
        const auto &hasExec = *hasExecRet;
        // first group has no Exec, just skip it
        if (!hasExec) {
            continue;
        }

        auto originExec = file->getValue<QString>("Exec", group);
        if (!originExec) {
            return LINGLONG_ERR(originExec);
        }
        auto rawExec = *originExec;
        if (originExec->contains(LINGLONG_CLIENT_NAME)) {
            LogD("The Exec section in {} has been generated, rewrite again.",
                 filePath.toStdString());
            rawExec = getOriginRawExec(*originExec, id);
        }

        file->setValue("Exec", buildDesktopExec(rawExec, id), group);
    }

    auto ret = file->saveToFile(filePath);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> OSTreeRepo::IniLikeFileRewrite(const QFileInfo &info,
                                                          const QString &id) noexcept
{
    LINGLONG_TRACE("ini-like file rewrite");

    if (info.path().contains("share/applications") && info.suffix() == "desktop") {
        auto ret = desktopFileRewrite(info.absoluteFilePath(), id);
        if (!ret) {
            return LINGLONG_ERR(ret);
        }
        // In KDE environment, every desktop should own the executable permission
        // We just set the file permission to 0755 here.
        if (!QFile::setPermissions(info.absoluteFilePath(),
                                   QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                     | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                     | QFileDevice::ExeGroup | QFileDevice::ReadOther
                                     | QFileDevice::ExeOther)) {
            LogE("Failed to chmod {}", info.absoluteFilePath().toStdString());
            Q_ASSERT(false);
        }

    } else if (info.path().contains("share/dbus-1") && info.suffix() == "service") {
        return dbusServiceRewrite(info.absoluteFilePath(), id);
    } else if (info.path().contains("share/systemd/user") && info.suffix() == "service") {
        return systemdServiceRewrite(info.absoluteFilePath(), id);
    } else if (info.path().contains("share/applications/context-menus")
               && info.suffix() == "conf") {
        return contextMenuRewrite(info.absoluteFilePath(), id);
    }

    return LINGLONG_OK;
}

utils::error::Result<package::ReferenceWithRepo> OSTreeRepo::latestRemoteReference(
  const package::FuzzyReference &fuzzyRef, const std::string &module) const noexcept
{
    LINGLONG_TRACE("get latest reference");

    auto candidates = this->matchRemoteByPriority(fuzzyRef);
    if (!candidates) {
        return LINGLONG_ERR(candidates);
    }

    auto latestPackage = candidates->getLatestPackage();
    if (!latestPackage) {
        return LINGLONG_ERR(latestPackage);
    }

    auto ref = package::Reference::fromPackageInfo(latestPackage->second);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    const bool isMainModule = module == "binary" || module == "runtime";
    auto source = candidates->getReferenceRepo(*ref, isMainModule ? "binary" : module);
    if (!source && isMainModule) {
        source = candidates->getReferenceRepo(*ref, "runtime");
    }
    if (!source) {
        return LINGLONG_ERR("requested module not found: " + ref->toString() + "/" + module);
    }

    return package::ReferenceWithRepo{
        .repo = std::move(*source),
        .reference = std::move(ref).value(),
    };
}

utils::error::Result<package::Reference>
OSTreeRepo::latestLocalReference(const package::FuzzyReference &fuzzyRef) const noexcept
{
    LINGLONG_TRACE("get latest local reference");

    auto ref = this->clearReferenceLocal(fuzzyRef, true);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }
    return ref;
}

utils::error::Result<std::vector<std::pair<package::Reference, package::ReferenceWithRepo>>>
OSTreeRepo::upgradableApps() const noexcept
{
    LINGLONG_TRACE("get upgradable apps");

    auto appPkgs = this->listLocalApps();
    if (!appPkgs) {
        return LINGLONG_ERR(appPkgs);
    }

    std::vector<std::pair<package::Reference, package::ReferenceWithRepo>> upgradeList;
    for (const auto &pkg : *appPkgs) {
        auto fuzzy =
          package::FuzzyReference::create(pkg.channel,
                                          pkg.id,
                                          std::nullopt,
                                          package::Architecture::currentCPUArchitecture());
        if (!fuzzy) {
            LogW("failed to create fuzzy reference: {}", fuzzy.error());
            continue;
        }

        auto remoteRef = this->latestRemoteReference(*fuzzy);
        if (!remoteRef) {
            LogD("Failed to find remote latest reference: {}", remoteRef.error());
            continue;
        }

        auto localRef = package::Reference::fromPackageInfo(pkg);
        if (!localRef) {
            LogW("failed to parse local reference: {}", localRef.error());
            continue;
        }

        if (remoteRef->reference.version > localRef->version) {
            upgradeList.emplace_back(
              std::make_pair(std::move(localRef).value(), std::move(remoteRef).value()));
        }
    }
    return upgradeList;
}

std::filesystem::path OSTreeRepo::getEntriesDir() const noexcept
{
    return this->repoDir / "entries";
}

std::filesystem::path OSTreeRepo::getDefaultSharedDir() const noexcept
{
    return this->repoDir / "entries/share";
}

std::filesystem::path OSTreeRepo::resolveEntryExportPath(const std::filesystem::path &relativePath,
                                                         bool preferLibSystemdUser) const noexcept
{
    auto relative = relativePath.generic_string();
    if (relative.empty()) {
        return {};
    }

    const auto entriesDir = getEntriesDir();

    if (common::strings::starts_with(relative, "share/applications/")
        && common::strings::ends_with(relative, ".desktop")) {
        return this->resolveDesktopFileExportPath(
          std::filesystem::path(relative).lexically_relative(std::filesystem::path{ "share" }));
    }

    // exportAppEntries() will export systemd user units to entries/lib/systemd/user:
    // 1. Prefer entries/lib/systemd/user when the app ships it directly.
    // 2. Fall back to entries/share/systemd/user only for legacy apps, but still map the
    //    resulting visible path to entries/lib/systemd/user.
    // Returning an empty path here skips the legacy share path when lib/systemd/user exists,
    // so `ll-cli content` does not emit the same exported target twice.
    constexpr std::string_view shareSystemdUser = "share/systemd/user";
    if (relative == shareSystemdUser
        || common::strings::starts_with(relative, "share/systemd/user/")) {
        if (preferLibSystemdUser) {
            return {};
        }

        auto suffix = relative.substr(shareSystemdUser.size());
        return entriesDir / std::filesystem::path("lib/systemd/user" + suffix);
    }

    constexpr std::string_view libSystemdUser = "lib/systemd/user";
    if (relative == libSystemdUser || common::strings::starts_with(relative, "lib/systemd/user/")) {
        return entriesDir / relativePath;
    }

    return entriesDir / relativePath;
}

std::filesystem::path
OSTreeRepo::resolveDesktopFileExportPath(const std::filesystem::path &relativePath) const noexcept
{
    const auto defaultDesktopPath = getDefaultSharedDir() / relativePath;
    const auto overlayDesktopPath = getOverlayShareDir() / relativePath;
    if (overlayDesktopPath != defaultDesktopPath && std::filesystem::exists(overlayDesktopPath)) {
        return overlayDesktopPath;
    }

    if (std::filesystem::exists(defaultDesktopPath)) {
        return defaultDesktopPath;
    }

    return overlayDesktopPath;
}

std::filesystem::path OSTreeRepo::getOverlayShareDir() const noexcept
{
    return this->repoDir / "entries" / LINGLONG_EXPORT_PATH;
}

OSTreeRepo::~OSTreeRepo() = default;

} // namespace linglong::repo
