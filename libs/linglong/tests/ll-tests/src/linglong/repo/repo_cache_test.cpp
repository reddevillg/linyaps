/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "../../common/scoped_umask.h"
#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/api/types/v1/RepositoryCache.hpp"
#include "linglong/common/constants.h"
#include "linglong/repo/repo_cache.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace linglong::repo::test {

namespace fs = std::filesystem;

namespace {

api::types::v1::RepoConfigV2 createRepoConfig()
{
    return api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { api::types::v1::Repo{ .name = "stable",
                                         .priority = 0,
                                         .url = "https://example.com/repo" } },
        .version = 2,
    };
}

api::types::v1::PackageInfoV2 createPackageInfo(std::string id, std::string version)
{
    return api::types::v1::PackageInfoV2{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = std::move(id),
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = std::move(version),
    };
}

api::types::v1::RepositoryCacheLayersItem
createLayerItem(std::string commit,
                std::string id,
                std::string version,
                std::optional<bool> deleted = std::nullopt)
{
    return api::types::v1::RepositoryCacheLayersItem{
        .commit = std::move(commit),
        .deleted = deleted,
        .info = createPackageInfo(std::move(id), std::move(version)),
        .repo = "stable",
        .state = LayerState::Ready,
    };
}

void writeCacheFile(const fs::path &path, const api::types::v1::RepositoryCache &cache)
{
    nlohmann::json data = cache;
    std::ofstream(path) << data.dump();
}

class RepoCacheTest : public ::testing::Test
{
protected:
    TempDir tempDir;
};

TEST_F(RepoCacheTest, loadFailsWhenCacheFileIsMissing)
{

    RepoCache cache(tempDir.path() / "states.json");
    auto result = cache.load();

    EXPECT_FALSE(result.has_value());
}

TEST_F(RepoCacheTest, loadRejectsVersionMismatch)
{

    auto cacheFile = tempDir.path() / "states.json";
    writeCacheFile(cacheFile,
                   api::types::v1::RepositoryCache{
                     .config = createRepoConfig(),
                     .layers = {},
                     .llVersion = "test",
                     .merged = std::nullopt,
                     .version = "1",
                   });

    RepoCache cache(cacheFile);
    auto result = cache.load();

    EXPECT_FALSE(result.has_value());
}

TEST_F(RepoCacheTest, LoadConfigIgnoresInvalidLayerState)
{
    auto cacheFile = tempDir.path() / "states.json";
    auto config = createRepoConfig();
    auto layer = createLayerItem("commit", "app.invalid", "1.0.0");
    layer.state = LayerState::Ready;
    auto data = nlohmann::json(api::types::v1::RepositoryCache{
      .config = config,
      .layers = { layer },
      .llVersion = "test",
      .merged = std::nullopt,
      .version = "3",
    });
    data["layers"][0]["state"] = 99;
    std::ofstream(cacheFile) << data.dump();

    RepoCache cache(cacheFile);
    EXPECT_FALSE(cache.load());
    auto loadedConfig = RepoCache::loadConfig(cacheFile);
    ASSERT_TRUE(loadedConfig.has_value()) << loadedConfig.error().message();
    EXPECT_EQ(nlohmann::json(*loadedConfig), nlohmann::json(config));
}

TEST_F(RepoCacheTest, queryExistingLayerItemSkipsDeletedEntriesAfterLoad)
{

    auto cacheFile = tempDir.path() / "states.json";
    writeCacheFile(cacheFile,
                   api::types::v1::RepositoryCache{
                     .config = createRepoConfig(),
                     .layers = { createLayerItem("commit-live", "app.live", "1.0.0"),
                                 createLayerItem("commit-deleted", "app.deleted", "1.0.0", true) },
                     .llVersion = "test",
                     .merged = std::nullopt,
                     .version = "3",
                   });

    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.load().has_value());

    auto items = cache.queryExistingLayerItem();
    ASSERT_EQ(items.size(), 1);
    EXPECT_EQ(items.front().commit, "commit-live");
    EXPECT_EQ(items.front().info.id, "app.live");
}

TEST_F(RepoCacheTest, ChangesAreVisibleToOtherReadersOnlyAfterCommit)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache cache(path);
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    EXPECT_FALSE(fs::exists(path));
    ASSERT_TRUE(cache.commit());

    auto item = createLayerItem("binary", "app.staged", "1.0.0");
    ASSERT_TRUE(cache.addLayerItem(item));
    auto config = createRepoConfig();
    config.repos.front().url = "https://updated.example/repo";
    ASSERT_TRUE(cache.updateConfig(config));
    ASSERT_TRUE(cache.updateMergedItems({ { .commits = { item.commit }, .id = "staged-view" } }));
    RepoCache reader(path);
    ASSERT_TRUE(reader.load());
    EXPECT_TRUE(reader.queryLayerItem({}).empty());
    EXPECT_FALSE(reader.queryMergedItems());
    auto before = RepoCache::loadConfig(path);
    ASSERT_TRUE(before);
    EXPECT_EQ(nlohmann::json(*before), nlohmann::json(createRepoConfig()));

    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(reader.load());
    ASSERT_EQ(reader.queryLayerItem({}).size(), 1);
    ASSERT_EQ(reader.queryMergedItems()->size(), 1);
    auto after = RepoCache::loadConfig(path);
    ASSERT_TRUE(after);
    EXPECT_EQ(nlohmann::json(*after), nlohmann::json(config));

    item.state = LayerState::Removing;
    item.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ item }));
    ASSERT_TRUE(cache.deleteLayerItem(item));
    ASSERT_TRUE(cache.markMergedDeleted({ item }));
    EXPECT_TRUE(cache.queryLayerItem({}).empty());
    ASSERT_TRUE(cache.load());
    EXPECT_TRUE(isReady(cache.queryLayerItem({}).front()));
    EXPECT_FALSE(cache.queryMergedItems()->front().deleted.value_or(false));
    ASSERT_TRUE(fs::create_directory(tempDir.path() / "temp-states.json"));
    EXPECT_TRUE(cache.commit()); // Reload discarded all pending changes.
}

TEST_F(RepoCacheTest, addAndDeleteLayerItemPersistAcrossReload)
{

    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    auto item = createLayerItem("commit-1", "app.test", "1.0.0");

    ASSERT_TRUE(cache.addLayerItem(item).has_value());

    ASSERT_TRUE(cache.commit());
    RepoCache reloaded(cacheFile);
    ASSERT_TRUE(reloaded.load().has_value());
    auto loadedItems = reloaded.queryLayerItem(repoCacheQuery{ .id = "app.test" });
    ASSERT_EQ(loadedItems.size(), 1);
    EXPECT_EQ(loadedItems.front().commit, "commit-1");

    item.deleted = true;
    item.state = LayerState::Removing;
    ASSERT_TRUE(reloaded.updateLayerItems({ item }).has_value());
    ASSERT_TRUE(reloaded.deleteLayerItem(item).has_value());

    ASSERT_TRUE(reloaded.commit());
    RepoCache afterDelete(cacheFile);
    ASSERT_TRUE(afterDelete.load().has_value());
    EXPECT_TRUE(afterDelete.queryLayerItem(repoCacheQuery{ .id = "app.test" }).empty());
}

TEST_F(RepoCacheTest, PersistedFilesUsePackageManagerUmask)
{

    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    ScopedUmask scopedUmask{ 0022 };
    auto result = cache.addLayerItem(createLayerItem("commit-1", "app.test", "1.0.0"));

    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(cache.commit());
    EXPECT_EQ(fs::status(cacheFile).permissions() & fs::perms::mask,
              common::shared_file_permissions);
    EXPECT_EQ(fs::status(tempDir.path() / ".version").permissions() & fs::perms::mask,
              common::shared_file_permissions);
}

TEST_F(RepoCacheTest, QueryUsesEachFilter)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c2", "app.a", "2.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c3", "app.b", "1.0.0")).has_value());

    // filter by id
    auto byId = cache.queryLayerItem(repoCacheQuery{ .id = "app.a" });
    ASSERT_EQ(byId.size(), 2);

    // filter by version
    auto byVersion = cache.queryLayerItem(repoCacheQuery{ .id = "app.a", .version = "2.0.0" });
    ASSERT_EQ(byVersion.size(), 1);
    EXPECT_EQ(byVersion.front().commit, "c2");

    // filter by module (none has "runtime" module)
    auto byModule = cache.queryLayerItem(repoCacheQuery{ .id = "app.a", .module = "runtime" });
    EXPECT_TRUE(byModule.empty());

    // filter by deleted flag
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c4", "app.c", "1.0.0", true)).has_value());
    auto deleted = cache.queryLayerItem(repoCacheQuery{ .deleted = true });
    ASSERT_EQ(deleted.size(), 1);
    EXPECT_EQ(deleted.front().commit, "c4");
    auto notDeleted = cache.queryLayerItem(repoCacheQuery{ .deleted = false });
    EXPECT_EQ(notDeleted.size(), 3);
}

TEST_F(RepoCacheTest, QueryByIdExcludesDeletedLayer)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    // simulate the lazy-uninstall scenario: old version kept as deleted=true,
    // new version is the live install (same id, two versions)
    EXPECT_TRUE(
      cache.addLayerItem(createLayerItem("c-old", "app.editor", "1.0.0", true)).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-new", "app.editor", "2.0.0")).has_value());

    // without the deleted filter, both versions are returned (the pre-fix behavior)
    auto all = cache.queryLayerItem(repoCacheQuery{ .id = "app.editor" });
    ASSERT_EQ(all.size(), 2);

    // the uninstall entry query explicitly excludes deleted layers
    auto active = cache.queryLayerItem(repoCacheQuery{ .id = "app.editor", .deleted = false });
    ASSERT_EQ(active.size(), 1);
    EXPECT_EQ(active.front().commit, "c-new");
    EXPECT_EQ(active.front().info.version, "2.0.0");
}

TEST_F(RepoCacheTest, UpdateMergedItemsPersists)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    std::vector<api::types::v1::RepositoryCacheMergedItem> items = {
        api::types::v1::RepositoryCacheMergedItem{
          .commits = std::vector<std::string>{ "commit-1" },
          .id = "app.merged",
          .modules = std::vector<std::string>{ "binary" },
        },
    };
    ASSERT_TRUE(cache.updateMergedItems(items).has_value());

    ASSERT_TRUE(cache.commit());
    RepoCache reloaded(cacheFile);
    ASSERT_TRUE(reloaded.load().has_value());
    auto merged = reloaded.queryMergedItems();
    ASSERT_TRUE(merged.has_value());
    ASSERT_EQ(merged->size(), 1);
    EXPECT_EQ(merged->at(0).id, "app.merged");
}

TEST_F(RepoCacheTest, MarkMergedDeletedRetiresAllAffectedGenerationsAndPreservesOthers)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.markMergedDeleted({ LayerItem{ .commit = "missing" } }));
    EXPECT_FALSE(db.queryMergedItems());

    api::types::v1::RepositoryCacheMergedItem active{
        .active = true,
        .binaryCommit = "binary",
        .commits = { "binary", "locale" },
        .id = "active",
        .modules = { "binary", "locale" },
        .name = "main:app.a/1.0.0/x86_64",
    };
    auto older = active;
    older.id = "older";
    older.active = false;
    older.commits.push_back("develop");
    older.modules.push_back("develop");
    auto other = active;
    other.id = "other";
    other.binaryCommit = "other-binary";
    other.commits = { "other-binary", "other-locale" };
    other.name = "main:app.b/1.0.0/x86_64";
    auto unaffected = active;
    unaffected.id = "unaffected";
    unaffected.active = false;
    unaffected.commits = { "binary", "doc" };
    unaffected.modules = { "binary", "doc" };
    ASSERT_TRUE(db.updateMergedItems({ active, older, other, unaffected }));

    ASSERT_TRUE(db.markMergedDeleted({ LayerItem{ .commit = "locale" },
                                       LayerItem{ .commit = "other-locale" },
                                       LayerItem{ .commit = "missing" } }));
    const auto merged = db.queryMergedItems();
    ASSERT_TRUE(merged);
    ASSERT_EQ(merged->size(), 4);
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_TRUE(merged->at(i).deleted.value_or(false));
        EXPECT_FALSE(merged->at(i).active.value_or(false));
    }
    EXPECT_EQ(nlohmann::json(merged->back()), nlohmann::json(unaffected));

    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(*disk.queryMergedItems()), nlohmann::json(*merged));
}

TEST_F(RepoCacheTest, CommitFailureKeepsMergedDeletionStagedForRetry)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    api::types::v1::RepositoryCacheMergedItem first{
        .active = true,
        .commits = { "first" },
        .id = "first-merge",
        .modules = { "binary" },
    };
    auto second = first;
    second.id = "second-merge";
    second.commits = { "second" };
    ASSERT_TRUE(db.updateMergedItems({ first, second }));
    ASSERT_TRUE(db.commit());
    const auto original = nlohmann::json(*db.queryMergedItems());
    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    const std::vector<LayerItem> layers{ LayerItem{ .commit = "first" },
                                         LayerItem{ .commit = "second" } };

    ASSERT_TRUE(db.markMergedDeleted(layers));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(db.queryMergedItems()->front().deleted.value_or(false));
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(*disk.queryMergedItems()), original);
    EXPECT_TRUE(db.markMergedDeleted({}));
    EXPECT_TRUE(db.markMergedDeleted({ LayerItem{ .commit = "missing" } }));

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    const auto merged = db.queryMergedItems();
    ASSERT_TRUE(merged);
    for (const auto &item : *merged) {
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_FALSE(item.active.value_or(false));
    }
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(*disk.queryMergedItems()), nlohmann::json(*db.queryMergedItems()));

    ASSERT_TRUE(fs::create_directory(blocker));
    EXPECT_TRUE(db.markMergedDeleted(layers));
    EXPECT_TRUE(db.commit());
}

TEST_F(RepoCacheTest, FindActiveMergedSelectsThePublishedGenerationOfTheRequestedGroup)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    const std::string group = "main:app.a/1.0.0/x86_64";
    EXPECT_FALSE(db.findActiveMerged(group));
    api::types::v1::RepositoryCacheMergedItem active{
        .active = true,
        .binaryCommit = "binary",
        .commits = { "binary", "locale" },
        .id = "active",
        .modules = { "binary", "locale" },
        .name = group,
    };
    auto candidate = active;
    candidate.id = "candidate";
    candidate.active = false;
    auto deleted = active;
    deleted.id = "deleted";
    deleted.deleted = true;
    auto other = active;
    other.id = "other";
    other.name = "main:app.a/2.0.0/x86_64";
    ASSERT_TRUE(db.updateMergedItems({ candidate, other, deleted, active }));

    const auto found = db.findActiveMerged(group);
    ASSERT_TRUE(found);
    EXPECT_EQ(found->id, active.id);
    const auto otherActive = db.findActiveMerged(*other.name);
    ASSERT_TRUE(otherActive);
    EXPECT_EQ(otherActive->id, other.id);
    EXPECT_FALSE(db.findActiveMerged("main:app.b/1.0.0/x86_64"));

    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    ASSERT_TRUE(disk.findActiveMerged(group));
    EXPECT_EQ(disk.findActiveMerged(group)->id, active.id);
}

TEST_F(RepoCacheTest, FindActiveMergedRetainsOwnershipWhileLayersEnterRemoval)
{
    RepoCache db(tempDir.path() / "states.json");
    auto binary = createLayerItem("binary", "app.a", "1.0.0");
    auto locale = binary;
    locale.commit = "locale";
    locale.info.packageInfoV2Module = "locale";
    ASSERT_TRUE(db.addLayerItem(binary));
    ASSERT_TRUE(db.addLayerItem(locale));
    const auto group =
      "main:" + binary.info.id + "/" + binary.info.version + "/" + binary.info.arch.front();
    ASSERT_TRUE(db.updateMergedItems({ { .active = true,
                                         .binaryCommit = binary.commit,
                                         .commits = { binary.commit, locale.commit },
                                         .id = "active",
                                         .modules = { "binary", "locale" },
                                         .name = group } }));

    locale.deleted = true;
    locale.state = LayerState::Removing;
    ASSERT_TRUE(db.updateLayerItems({ locale }));
    const auto active = db.findActiveMerged(group);
    ASSERT_TRUE(active);
    EXPECT_EQ(active->id, "active");
}

TEST_F(RepoCacheTest, UpdateConfigPreservesLayerAndMergedState)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.updateConfig(createRepoConfig()).has_value());
    ASSERT_TRUE(cache.addLayerItem(createLayerItem("live", "app.live", "1.0.0")).has_value());
    ASSERT_TRUE(
      cache.addLayerItem(createLayerItem("deleted", "app.deleted", "1.0.0", true)).has_value());
    std::vector<api::types::v1::RepositoryCacheMergedItem> merged = {
        api::types::v1::RepositoryCacheMergedItem{
          .commits = { "live" },
          .id = "merged",
          .modules = { "binary" },
        },
    };
    ASSERT_TRUE(cache.updateMergedItems(merged).has_value());

    ASSERT_TRUE(cache.commit());
    std::ifstream before(cacheFile);
    auto expected = nlohmann::json::parse(before);
    auto config = createRepoConfig();
    config.repos.front().url = "https://example.com/updated";
    expected["config"] = config;

    ASSERT_TRUE(cache.updateConfig(config).has_value());
    ASSERT_TRUE(cache.commit());
    RepoCache reloaded(cacheFile);
    ASSERT_TRUE(reloaded.load().has_value());
    ASSERT_TRUE(reloaded
                  .updateMergedItems(reloaded.queryMergedItems().value_or(
                    std::vector<api::types::v1::RepositoryCacheMergedItem>{}))
                  .has_value());
    std::ifstream after(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(after), expected);
    EXPECT_EQ(reloaded.queryExistingLayerItem().size(), 1);
    EXPECT_EQ(reloaded.queryLayerItem(repoCacheQuery{ .deleted = true }).size(), 1);
}

TEST_F(RepoCacheTest, CommitFailurePreservesConfigOnDiskAndLoadDiscardsChanges)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.updateConfig(createRepoConfig()).has_value());
    ASSERT_TRUE(cache.addLayerItem(createLayerItem("live", "app.live", "1.0.0")).has_value());
    ASSERT_TRUE(cache.updateMergedItems({}).has_value());
    ASSERT_TRUE(cache.commit());
    std::ifstream before(cacheFile);
    auto expected = nlohmann::json::parse(before);

    // A directory at the temporary file path prevents writing even when running as root.
    auto temporaryFile = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(temporaryFile));
    auto config = createRepoConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(cache.updateConfig(config));
    EXPECT_FALSE(cache.commit());
    std::ifstream failed(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(failed), expected);

    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(fs::remove(temporaryFile));
    ASSERT_TRUE(cache.updateMergedItems({}).has_value());
    ASSERT_TRUE(cache.commit());
    std::ifstream after(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(after), expected);
}

TEST_F(RepoCacheTest, MigrationPreservesLegacyModulesAndDeletionMarks)
{
    auto path = tempDir.path() / "states.json";
    auto live = createLayerItem("c1", "app.live", "1.0.0");
    auto deleted = createLayerItem("c3", "app.deleted", "1.0.0", true);
    auto nullable = createLayerItem("c5", "app.nullable", "1.0.0");
    auto document =
      nlohmann::json(api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                      .layers = { live, deleted, nullable },
                                                      .llVersion = "legacy",
                                                      .version = "2" });
    for (auto &layer : document["layers"]) {
        layer.erase("state");
        layer.erase("active");
    }
    document["layers"][2]["deleted"] = nullptr;
    std::ofstream(path) << document.dump();
    RepoCache db(path);
    EXPECT_FALSE(db.load());
    auto migrated = db.migrate();
    ASSERT_TRUE(migrated);
    EXPECT_TRUE(*migrated);
    EXPECT_FALSE(db.load());
    {
        std::ifstream input(path);
        EXPECT_EQ(nlohmann::json::parse(input), document);
    }
    EXPECT_EQ(db.queryLayerItem({}).size(), 3);
    EXPECT_EQ(db.queryLayerItem({ .id = "app.live" }).front().state, LayerState::Ready);
    EXPECT_EQ(db.queryLayerItem({ .id = "app.live" }).front().commit, live.commit);
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({ .id = "app.live" }).front().info),
              nlohmann::json(live.info));
    EXPECT_FALSE(db.queryLayerItem({ .id = "app.live" }).front().active.value_or(false));
    const auto retained = db.queryLayerItem({ .id = "app.deleted" }).front();
    EXPECT_EQ(retained.state, LayerState::Ready);
    EXPECT_TRUE(retained.deleted.value_or(false));
    EXPECT_EQ(db.queryLayerItem({ .id = "app.nullable" }).front().state, LayerState::Ready);
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(db.load());
    auto again = db.migrate();
    ASSERT_TRUE(again);
    EXPECT_FALSE(*again);
}

TEST_F(RepoCacheTest, LegacyCachesWithoutDeletionMarksMigrate)
{
    const auto path = tempDir.path() / "states.json";
    const auto original = createLayerItem("c1", "app.live", "1.0.0");
    auto document = nlohmann::json(api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                                    .layers = { original },
                                                                    .llVersion = "legacy",
                                                                    .version = "1" });
    for (auto &layer : document["layers"]) {
        layer.erase("state");
        layer.erase("active");
        layer.erase("deleted");
    }
    document["layers"][0]["state"] = "future-state";
    document["config"] = { { "version", 1 },
                           { "defaultRepo", "stable" },
                           { "repos", { { "stable", "https://example.com/repo" } } } };
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        document["version"] = version;
        std::ofstream(path) << document.dump();

        RepoCache cache(path);
        EXPECT_FALSE(cache.load());
        auto migrated = cache.migrate();
        ASSERT_TRUE(migrated) << migrated.error().message();
        EXPECT_TRUE(*migrated);
        EXPECT_FALSE(cache.load());
        {
            std::ifstream input(path);
            EXPECT_EQ(nlohmann::json::parse(input), document);
        }

        const auto layers = cache.queryLayerItem({});
        ASSERT_EQ(layers.size(), 1);
        EXPECT_EQ(layers.front().commit, original.commit);
        EXPECT_EQ(layers.front().repo, original.repo);
        EXPECT_EQ(nlohmann::json(layers.front().info), nlohmann::json(original.info));
        EXPECT_EQ(layers.front().state, LayerState::Ready);
        EXPECT_FALSE(layers.front().deleted.value_or(false));
        EXPECT_FALSE(layers.front().active.value_or(false));

        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(cache.load());
        std::ifstream input(path);
        const auto saved = nlohmann::json::parse(input);
        EXPECT_EQ(saved.at("version"), "3");
        EXPECT_EQ(saved.at("config"), nlohmann::json(createRepoConfig()));
        auto again = cache.migrate();
        ASSERT_TRUE(again);
        EXPECT_FALSE(*again);
    }
}

TEST_F(RepoCacheTest, MigrationChangesAreStagedAndFailedCommitCanBeRetried)
{
    const auto path = tempDir.path() / "states.json";
    const auto temporaryFile = tempDir.path() / "temp-states.json";
    const auto original = createLayerItem("c1", "app.live", "1.0.0");
    auto document = nlohmann::json(api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                                    .layers = { original },
                                                                    .llVersion = "legacy",
                                                                    .version = "2" });
    document["layers"][0].erase("state");
    document["layers"][0].erase("active");
    std::ofstream(path) << document.dump();
    ASSERT_TRUE(fs::create_directory(temporaryFile));

    RepoCache cache(path);
    auto migrated = cache.migrate();
    ASSERT_TRUE(migrated);
    ASSERT_TRUE(*migrated);
    auto selected = cache.queryLayerItem({}).front();
    selected.active = true;
    ASSERT_TRUE(cache.updateLayerItems({ selected }));
    api::types::v1::RepositoryCacheMergedItem merged{
        .binaryCommit = original.commit,
        .commits = { original.commit },
        .id = "prepared-view",
        .modules = { "binary" },
        .name = "main:app.live/1.0.0/x86_64",
    };
    ASSERT_TRUE(cache.updateMergedItems({ merged }));
    auto config = createRepoConfig();
    config.repos.front().url = "https://changed.example/repo";
    ASSERT_TRUE(cache.updateConfig(config));
    EXPECT_FALSE(cache.commit());
    {
        std::ifstream input(path);
        EXPECT_EQ(nlohmann::json::parse(input), document);
    }
    EXPECT_TRUE(cache.queryLayerItem({}).front().active.value_or(false));
    ASSERT_EQ(cache.queryMergedItems()->size(), 1);
    EXPECT_EQ(cache.queryMergedItems()->front().id, merged.id);
    EXPECT_FALSE(cache.load());

    ASSERT_TRUE(fs::remove(temporaryFile));
    ASSERT_TRUE(cache.commit());
    RepoCache loaded(path);
    ASSERT_TRUE(loaded.load());
    EXPECT_TRUE(loaded.queryLayerItem({}).front().active.value_or(false));
    ASSERT_EQ(loaded.queryMergedItems()->size(), 1);
    EXPECT_EQ(loaded.queryMergedItems()->front().id, merged.id);
    auto savedConfig = RepoCache::loadConfig(path);
    ASSERT_TRUE(savedConfig);
    EXPECT_EQ(nlohmann::json(*savedConfig), nlohmann::json(config));

    ASSERT_TRUE(fs::create_directory(temporaryFile));
    selected.active = false;
    ASSERT_TRUE(cache.updateLayerItems({ selected }));
    EXPECT_FALSE(cache.commit());
    EXPECT_FALSE(cache.queryLayerItem({}).front().active.value_or(false));
    ASSERT_TRUE(cache.load());
    EXPECT_TRUE(cache.queryLayerItem({}).front().active.value_or(false));
}

TEST_F(RepoCacheTest, UncommittedMigrationCanRestartFromTheLegacyFile)
{
    const auto path = tempDir.path() / "states.json";
    auto document = nlohmann::json(
      api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                       .layers = { createLayerItem("c1", "app.live", "1.0.0") },
                                       .llVersion = "legacy",
                                       .version = "2" });
    document["layers"][0].erase("state");
    document["layers"][0].erase("active");
    std::ofstream(path) << document.dump();
    {
        RepoCache interrupted(path);
        auto migrated = interrupted.migrate();
        ASSERT_TRUE(migrated);
        ASSERT_TRUE(*migrated);
        auto selected = interrupted.queryLayerItem({}).front();
        selected.active = true;
        ASSERT_TRUE(interrupted.updateLayerItems({ selected }));
    }
    {
        std::ifstream input(path);
        EXPECT_EQ(nlohmann::json::parse(input), document);
    }
    RepoCache retry(path);
    auto migrated = retry.migrate();
    ASSERT_TRUE(migrated);
    EXPECT_TRUE(*migrated);
    EXPECT_FALSE(retry.queryLayerItem({}).front().active.value_or(false));
    ASSERT_TRUE(retry.commit());
    ASSERT_TRUE(retry.load());
}

TEST_F(RepoCacheTest, InvalidLegacyRepositoryConfigIsPreserved)
{
    const auto path = tempDir.path() / "states.json";
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        const auto document =
          nlohmann::json{ { "version", version },
                          { "ll-version", "legacy" },
                          { "layers", nlohmann::json::array() },
                          { "config",
                            { { "version", 1 },
                              { "defaultRepo", "missing" },
                              { "repos", { { "stable", "https://example.com/repo" } } } } } };
        const auto contents = document.dump();
        std::ofstream(path) << contents;

        EXPECT_FALSE(RepoCache::loadConfig(path));
        RepoCache cache(path);
        EXPECT_FALSE(cache.migrate());

        std::ifstream input(path);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), contents);
    }
}

TEST_F(RepoCacheTest, UnknownVersionsAndStatesAreNeverMigratedOrOverwritten)
{
    auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(db.commit());
    std::ifstream input(path);
    const auto original = nlohmann::json::parse(input);
    for (const auto &version : { "3", "4" }) {
        auto document = original;
        document["version"] = version;
        document["layers"][0]["state"] = "future-state";
        const auto contents = document.dump();
        std::ofstream(path) << contents;
        RepoCache reader(path);
        EXPECT_FALSE(reader.load());
        auto migrated = reader.migrate();
        if (std::string(version) != "3") {
            EXPECT_FALSE(migrated);
        }
        std::ifstream after(path);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), contents);
    }
}

TEST_F(RepoCacheTest, LifecyclePredicatesOnlyPublishReadyLayers)
{
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    for (auto state : { LayerState::CheckingOut,
                        LayerState::Merging,
                        LayerState::Ready,
                        LayerState::Removing }) {
        item.state = state;
        item.deleted = false;
        EXPECT_EQ(isReady(item), state == LayerState::Ready);
        EXPECT_EQ(needsCheckout(item), state == LayerState::CheckingOut);
        EXPECT_EQ(needsMerge(item), state == LayerState::Merging);
        item.deleted = true;
        EXPECT_FALSE(isReady(item));
        EXPECT_EQ(needsCheckout(item), state == LayerState::CheckingOut);
        EXPECT_FALSE(needsMerge(item));
    }
    item.state.reset();
    item.deleted = false;
    EXPECT_FALSE(isReady(item));
}

TEST_F(RepoCacheTest, BatchUpdatePersistsLayerAndMergedChangesTogether)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto binary = createLayerItem("binary", "app.active", "1.0.0");
    binary.active = true;
    ASSERT_TRUE(db.addLayerItem(binary));
    const auto group =
      "main:" + binary.info.id + "/" + binary.info.version + "/" + binary.info.arch.front();
    auto higher = createLayerItem("higher", "app.active", "2.0.0");
    ASSERT_TRUE(db.addLayerItem(higher));
    EXPECT_EQ(db.queryLayerItem({ .id = binary.info.id }).front().commit, higher.commit);

    auto locale = binary;
    locale.active = false;
    locale.commit = "locale";
    locale.info.packageInfoV2Module = "locale";
    ASSERT_TRUE(db.addLayerItem(locale));
    api::types::v1::RepositoryCacheMergedItem merged{
        .binaryCommit = binary.commit,
        .commits = { binary.commit, locale.commit },
        .id = "merged",
        .modules = { "binary", "locale" },
        .name = group,
    };
    auto other = merged;
    other.id = "other";
    other.binaryCommit = higher.commit;
    other.commits = { higher.commit };
    other.modules = { "binary" };
    other.name =
      "main:" + higher.info.id + "/" + higher.info.version + "/" + higher.info.arch.front();
    ASSERT_TRUE(db.updateMergedItems({ merged, other }));
    const auto selected = db.queryLayerItem({ .version = "1.0.0", .module = "binary" });
    ASSERT_EQ(selected.size(), 1);
    EXPECT_EQ(selected.front().commit, binary.commit);

    ASSERT_TRUE(db.commit());
    const auto originalLayers = nlohmann::json(db.queryLayerItem({}));
    const auto originalMerged = nlohmann::json(*db.queryMergedItems());

    binary.active = false;
    merged.active = true;
    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(db.updateItems({ binary }, { merged }));
    EXPECT_FALSE(db.commit());
    EXPECT_FALSE(
      db.queryLayerItem({ .version = "1.0.0", .module = "binary" }).front().active.value_or(false));
    EXPECT_TRUE(db.queryMergedItems()->front().active.value_or(false));
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), originalLayers);
    EXPECT_EQ(nlohmann::json(*disk.queryMergedItems()), originalMerged);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    EXPECT_FALSE(
      db.queryLayerItem({ .version = "1.0.0", .module = "binary" }).front().active.value_or(false));
    const auto generations = db.queryMergedItems();
    ASSERT_TRUE(generations);
    ASSERT_EQ(generations->size(), 2);
    EXPECT_TRUE(generations->front().active.value_or(false));
    EXPECT_EQ(nlohmann::json(generations->back()), nlohmann::json(other));
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({ .version = "2.0.0" }).front()),
              nlohmann::json(higher));
    ASSERT_TRUE(disk.load());
    EXPECT_TRUE(disk.queryMergedItems()->front().active.value_or(false));
}

TEST_F(RepoCacheTest, BatchUpdateValidationFailurePreservesBothCollections)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto binary = createLayerItem("binary", "app.active", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(binary));
    api::types::v1::RepositoryCacheMergedItem merged{
        .binaryCommit = binary.commit,
        .commits = { binary.commit },
        .id = "merged",
        .modules = { "binary" },
    };
    ASSERT_TRUE(db.updateMergedItems({ merged }));
    const auto originalLayers = nlohmann::json(db.queryLayerItem({}));
    const auto originalMerged = nlohmann::json(*db.queryMergedItems());

    binary.active = true;
    auto missingMerged = merged;
    missingMerged.id = "missing";
    missingMerged.active = true;
    EXPECT_FALSE(db.updateItems({ binary }, { missingMerged }));

    merged.active = true;
    auto invalidLayer = binary;
    invalidLayer.state.reset();
    EXPECT_FALSE(db.updateItems({ invalidLayer }, { merged }));
    auto missingLayer = binary;
    missingLayer.commit = "missing";
    EXPECT_FALSE(db.updateItems({ missingLayer }, { merged }));

    EXPECT_EQ(nlohmann::json(db.queryLayerItem({})), originalLayers);
    EXPECT_EQ(nlohmann::json(*db.queryMergedItems()), originalMerged);
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), originalLayers);
    EXPECT_EQ(nlohmann::json(*disk.queryMergedItems()), originalMerged);
}

TEST_F(RepoCacheTest, RemovingCannotBeRevived)
{
    RepoCache db(tempDir.path() / "states.json");
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(item));
    EXPECT_FALSE(db.deleteLayerItem(item));
    item.state = LayerState::Removing;
    EXPECT_FALSE(db.updateLayerItems({ item }));
    item.deleted = true;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    auto revived = item;
    revived.state = LayerState::Ready;
    EXPECT_FALSE(db.updateLayerItems({ revived }));
    ASSERT_TRUE(db.deleteLayerItem(item));
    EXPECT_TRUE(db.deleteLayerItem(item));
}

TEST_F(RepoCacheTest, BatchDeletionValidatesEveryLayerBeforeRemovingRecords)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    first.state = LayerState::Removing;
    first.deleted = true;
    auto second = createLayerItem("c2", "app.b", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));
    ASSERT_TRUE(db.addLayerItem(second));
    const auto original = nlohmann::json(db.queryLayerItem({}));

    EXPECT_FALSE(db.deleteLayerItems({ first, second }));
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({})), original);
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);

    second.deleted = true;
    second.state = LayerState::Removing;
    ASSERT_TRUE(db.updateLayerItems({ second }));
    ASSERT_TRUE(db.deleteLayerItems({ first, second }));
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(disk.load());
    EXPECT_TRUE(disk.queryLayerItem({}).empty());
    EXPECT_TRUE(db.deleteLayerItems({ first, second }));
}

TEST_F(RepoCacheTest, FailedCommitRetainsPendingDeletionForRetry)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    first.state = LayerState::Removing;
    first.deleted = true;
    auto second = first;
    second.commit = "c2";
    second.info.id = "app.b";
    ASSERT_TRUE(db.addLayerItem(first));
    ASSERT_TRUE(db.addLayerItem(second));
    ASSERT_TRUE(db.commit());
    const auto original = nlohmann::json(db.queryLayerItem({}));
    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));

    ASSERT_TRUE(db.deleteLayerItems({ first, second }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    ASSERT_TRUE(disk.load());
    EXPECT_TRUE(disk.queryLayerItem({}).empty());
}

TEST_F(RepoCacheTest, CommitIdentifiesExactlyOneLayer)
{
    RepoCache db(tempDir.path() / "states.json");
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));

    auto second = createLayerItem("c1", "app.b", "1.0.0");
    EXPECT_FALSE(db.addLayerItem(second));
    ASSERT_EQ(db.queryLayerItem({}).size(), 1);
    EXPECT_EQ(db.queryLayerItem({}).front().info.id, "app.a");
}

TEST_F(RepoCacheTest, ReferenceModuleAllowsMultipleReadyGenerations)
{
    RepoCache db(tempDir.path() / "states.json");
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));

    auto second = createLayerItem("c2", "app.a", "1.0.0");
    EXPECT_TRUE(db.addLayerItem(second));
    ASSERT_EQ(db.queryLayerItem({}).size(), 2);
    EXPECT_EQ(db.queryExistingLayerItem().size(), 2);
}

TEST_F(RepoCacheTest, PreparingNewReadyCommitKeepsTheOldGenerationUntilRetirement)
{
    RepoCache db(tempDir.path() / "states.json");
    auto old = createLayerItem("old", "app.a", "1.0.0");
    auto next = createLayerItem("new", "app.a", "1.0.0");
    next.state = LayerState::Merging;
    ASSERT_TRUE(db.addLayerItem(old));
    ASSERT_TRUE(db.addLayerItem(next));
    next.state = LayerState::Ready;
    ASSERT_TRUE(db.updateLayerItems({ next }));
    EXPECT_EQ(db.queryExistingLayerItem().size(), 2);

    old.deleted = true;
    ASSERT_TRUE(db.updateLayerItems({ old, next }));
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(db.load());
    auto ready = db.queryExistingLayerItem();
    ASSERT_EQ(ready.size(), 1);
    EXPECT_EQ(ready.front().commit, "new");
    EXPECT_EQ(db.queryLayerItem({}).size(), 2);
}

TEST_F(RepoCacheTest, FailedCommitPreservesAllLayersOnDisk)
{
    RepoCache db(tempDir.path() / "states.json");
    auto a = createLayerItem("c1", "app.a", "1.0.0");
    auto b = createLayerItem("c2", "app.b", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(a));
    ASSERT_TRUE(db.addLayerItem(b));
    ASSERT_TRUE(db.commit());
    auto original = nlohmann::json(db.queryLayerItem({}));
    a.state = LayerState::CheckingOut;
    b.state = LayerState::CheckingOut;
    auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(db.updateLayerItems({ a, b }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(db.queryExistingLayerItem().empty());
    RepoCache disk(tempDir.path() / "states.json");
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);
    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    EXPECT_TRUE(db.queryExistingLayerItem().empty());
}

TEST_F(RepoCacheTest, LoadDiscardsStateChangesAfterFailedCommit)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto item = createLayerItem("c1", "app.state", "1.0.0");
    item.state = LayerState::CheckingOut;
    ASSERT_TRUE(db.addLayerItem(item));

    item.state = LayerState::Merging;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({}).front()), nlohmann::json(item));

    const auto original = nlohmann::json(item);
    ASSERT_TRUE(fs::create_directory(tempDir.path() / "temp-states.json"));
    item.state = LayerState::Ready;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(isReady(db.queryLayerItem({}).front()));
    ASSERT_TRUE(db.load());
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({}).front()), original);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({}).front()), original);
}

TEST_F(RepoCacheTest, BatchStateCommitFailureCanBeRetried)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto binary = createLayerItem("binary", "app.batch", "1.0.0");
    binary.state = LayerState::Merging;
    auto develop = binary;
    develop.commit = "develop";
    develop.info.packageInfoV2Module = "develop";
    ASSERT_TRUE(db.addLayerItem(binary));
    ASSERT_TRUE(db.addLayerItem(develop));
    std::vector<LayerItem> items{ binary, develop };
    ASSERT_TRUE(db.commit());
    const auto originalCache = nlohmann::json(db.queryLayerItem({}));
    for (auto &item : items) {
        item.state = LayerState::Ready;
    }

    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(db.updateLayerItems(items));
    EXPECT_FALSE(db.commit());
    EXPECT_EQ(db.queryExistingLayerItem().size(), 2);
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), originalCache);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    for (const auto &item : items) {
        EXPECT_TRUE(isReady(item));
        const auto stored = db.queryLayerItem({ .module = item.info.packageInfoV2Module });
        ASSERT_EQ(stored.size(), 1);
        EXPECT_EQ(nlohmann::json(stored.front()), nlohmann::json(item));
    }
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), nlohmann::json(db.queryLayerItem({})));
}

TEST_F(RepoCacheTest, InvalidStateOnDiskIsRejectedWithoutOverwrite)
{
    auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(db.commit());
    std::ifstream input(path);
    auto data = nlohmann::json::parse(input);
    data["layers"][0]["state"] = "unknown-state";
    std::ofstream(path) << data.dump();
    RepoCache invalid(path);
    EXPECT_FALSE(invalid.load());
    std::ifstream after(path);
    EXPECT_EQ(nlohmann::json::parse(after), data);
}

TEST_F(RepoCacheTest, DuplicateLayersOnDiskAreRejected)
{
    auto path = tempDir.path() / "states.json";
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    auto data = api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                 .layers = { item, item },
                                                 .llVersion = "test",
                                                 .version = "3" };
    writeCacheFile(path, data);

    RepoCache cache(path);
    EXPECT_FALSE(cache.load());
}

TEST_F(RepoCacheTest, CallerReloadsBeforeSequentialWrite)
{
    auto path = tempDir.path() / "states.json";
    RepoCache first(path);
    ASSERT_TRUE(first.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(first.commit());
    RepoCache stale(path);
    ASSERT_TRUE(stale.load());
    auto preparing = first.queryLayerItem({}).front();
    preparing.state = LayerState::CheckingOut;
    ASSERT_TRUE(first.updateLayerItems({ preparing }));
    ASSERT_TRUE(first.commit());
    // The caller refreshes the snapshot before performing its next serialized write.
    ASSERT_TRUE(stale.load());
    ASSERT_TRUE(stale.updateConfig(createRepoConfig()));
    ASSERT_TRUE(stale.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(disk.queryLayerItem({}).front().state, LayerState::CheckingOut);
    EXPECT_EQ(stale.queryLayerItem({}).front().state, LayerState::CheckingOut);
}

TEST_F(RepoCacheTest, CommitFailsWhenParentMissing)
{
    RepoCache cache(tempDir.path() / "missing" / "states.json");
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    auto result = cache.addLayerItem(item);
    ASSERT_TRUE(result);
    EXPECT_FALSE(cache.commit());
    ASSERT_EQ(cache.queryLayerItem({}).size(), 1);
}

TEST_F(RepoCacheTest, AddDuplicateItemFails)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(cache.addLayerItem(item).has_value());
    EXPECT_FALSE(cache.addLayerItem(item).has_value());
}

TEST_F(RepoCacheTest, LoadCorruptFileFails)
{
    auto cacheFile = tempDir.path() / "states.json";
    std::ofstream(cacheFile) << "{ not valid json !";
    RepoCache cache(cacheFile);
    EXPECT_FALSE(cache.load().has_value());
}

TEST_F(RepoCacheTest, ConcurrentWritersDoNotLoseUpdatesWithoutRepositoryLock)
{
    RepoCache cache(tempDir.path() / "states.json");
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    std::promise<void> start;
    auto started = start.get_future().share();
    std::vector<std::future<bool>> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.push_back(std::async(std::launch::async, [&, writer] {
            started.wait();
            for (int item = 0; item < 12; ++item) {
                const auto id =
                  "app.writer" + std::to_string(writer) + ".item" + std::to_string(item);
                if (!cache.addLayerItem(createLayerItem(id, id, "1.0.0"))) {
                    return false;
                }
            }
            return true;
        }));
    }
    start.set_value();
    for (auto &writer : writers) {
        EXPECT_TRUE(writer.get());
    }
    EXPECT_EQ(cache.queryLayerItem({}).size(), 48U);
    ASSERT_TRUE(cache.commit());
    RepoCache disk(tempDir.path() / "states.json");
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(cache.queryLayerItem({})), nlohmann::json(disk.queryLayerItem({})));
    EXPECT_FALSE(fs::exists(tempDir.path() / ".database.lock"));
}

TEST_F(RepoCacheTest, ConcurrentQueriesObserveCompleteStateUpdates)
{
    RepoCache cache(tempDir.path() / "states.json");
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    auto binary = createLayerItem("binary", "app.concurrent", "1.0.0");
    auto develop = binary;
    develop.commit = "develop";
    develop.info.packageInfoV2Module = "develop";
    ASSERT_TRUE(cache.addLayerItem(binary));
    ASSERT_TRUE(cache.addLayerItem(develop));

    std::promise<void> start;
    auto started = start.get_future().share();
    std::atomic<bool> consistent{ true };
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            started.wait();
            for (int iteration = 0; iteration < 300; ++iteration) {
                auto items = cache.queryLayerItem({ .id = "app.concurrent" });
                if (items.size() != 2
                    || items[0].state.value_or(LayerState::Ready)
                      != items[1].state.value_or(LayerState::Ready)) {
                    consistent = false;
                }
                auto existing = cache.queryExistingLayerItem();
                if (!existing.empty() && existing.size() != 2) {
                    consistent = false;
                }
                std::this_thread::yield();
            }
        });
    }
    start.set_value();
    std::vector<LayerItem> batch{ binary, develop };
    for (int iteration = 0; iteration < 100; ++iteration) {
        auto state = iteration % 2 == 0 ? LayerState::CheckingOut : LayerState::Ready;
        for (auto &item : batch) {
            item.state = state;
        }
        auto updated = cache.updateLayerItems(batch);
        EXPECT_TRUE(updated) << updated.error().message();
    }
    for (auto &reader : readers) {
        reader.join();
    }
    EXPECT_TRUE(consistent);
    auto snapshot = cache.queryLayerItem({});
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.load());
    EXPECT_EQ(nlohmann::json(snapshot), nlohmann::json(cache.queryLayerItem({})));
}

TEST_F(RepoCacheTest, QueryUsesRemainingFilters)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    auto item = createLayerItem("c1", "app.filter", "3.4.5");
    item.repo = "alpha";
    item.info.channel = "edge";
    item.info.arch = { "aarch64" };
    ASSERT_TRUE(cache.addLayerItem(item).has_value());

    // filter by repo
    auto byRepo = cache.queryLayerItem(repoCacheQuery{ .repo = "alpha" });
    ASSERT_EQ(byRepo.size(), 1);
    EXPECT_EQ(byRepo.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .repo = "nightly" }).empty());

    // filter by channel
    auto byChannel = cache.queryLayerItem(repoCacheQuery{ .channel = "edge" });
    ASSERT_EQ(byChannel.size(), 1);
    EXPECT_EQ(byChannel.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .channel = "stable" }).empty());

    // filter by architecture
    auto byArch = cache.queryLayerItem(repoCacheQuery{ .architecture = "aarch64" });
    ASSERT_EQ(byArch.size(), 1);
    EXPECT_EQ(byArch.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .architecture = "x86_64" }).empty());

    // queryLayerItem returns the highest version first
    auto byId = cache.queryLayerItem(repoCacheQuery{ .id = "app.filter" });
    ASSERT_EQ(byId.size(), 1);
}

} // namespace

} // namespace linglong::repo::test
