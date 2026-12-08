/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <QCoreApplication>
#include <QMetaMethod>

#include <future>
#include <thread>

namespace {

using namespace linglong;
using ::testing::_;
using ::testing::AllOf;
using ::testing::DoAll;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsSubsetOf;
using ::testing::Return;
using ::testing::SetArgReferee;

namespace testdata {

api::types::v1::PackageInfoV2 baseV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .id = "base",
    .kind = "base",
    .packageInfoV2Module = "binary",
    .name = "base",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 baseV101{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .id = "base",
    .kind = "base",
    .packageInfoV2Module = "binary",
    .name = "base",
    .version = "1.0.1",
};

api::types::v1::PackageInfoV2 runtimeV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .extensions = std::vector<api::types::v1::ExtensionDefine>{ api::types::v1::ExtensionDefine{
      .directory = "/tmp", .name = "extension", .version = "1.0.0" } },
    .id = "runtime",
    .kind = "runtime",
    .packageInfoV2Module = "binary",
    .name = "runtime",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 idV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.0/x86_64",
    .channel = "main",
    .id = "id1",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id1",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 id2V100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.0/x86_64",
    .channel = "main",
    .id = "id2",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id2",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 id2V110{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.1/x86_64",
    .channel = "main",
    .id = "id2",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id2",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.1.0",
};

api::types::v1::PackageInfoV2 extension{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.1/x86_64",
    .channel = "main",
    .id = "extension",
    .kind = "extension",
    .packageInfoV2Module = "binary",
    .name = "extension",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

} // namespace testdata

class MockPackageManager : public service::PackageManager
{
public:
    MockPackageManager(std::unique_ptr<repo::OSTreeRepo> repo,
                       std::unique_ptr<runtime::ContainerBuilder> builder,
                       QObject *parent)
        : service::PackageManager(std::move(repo), std::move(builder), parent)
    {
    }

    MOCK_METHOD(utils::error::Result<void>,
                activateRef,
                (const package::Reference &ref, const repo::LayerView &view),
                (override, noexcept));

    MOCK_METHOD((utils::error::Result<
                  std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>>),
                needToUpgrade,
                (const package::FuzzyReference &fuzzy,
                 std::optional<package::Reference> &local,
                 bool installIfMissing),
                (override));

    MOCK_METHOD(utils::error::Result<bool>,
                uninstallRef,
                (const package::Reference &ref),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<bool>,
                cleanupOtherAppVersions,
                (const package::Reference &ref),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>, pruneUnused, (), (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                executePostInstallHooks,
                (const package::Reference &ref),
                (override, noexcept));
};

class MockRepo : public repo::OSTreeRepo
{
public:
    MOCK_METHOD(utils::error::Result<void>,
                prepareModules,
                (service::Task & task,
                 const package::Reference &ref,
                 const std::vector<std::string> &modules,
                 const std::optional<api::types::v1::Repo> &,
                 repo::LayerView *),
                (override, noexcept));

    MOCK_METHOD(bool,
                isReferenceActive,
                (const package::Reference &ref),
                (override, const, noexcept));

    MOCK_METHOD(bool, hasActiveView, (const package::Reference &ref), (override, const, noexcept));

    MOCK_METHOD(repo::LayerView,
                getDefaultView,
                (const package::Reference &ref),
                (override, const, noexcept));

    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>,
                listLocalApps,
                (),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<std::vector<repo::LayerItem>>,
                listLocalBy,
                (const repo::repoCacheQuery &query, bool preferActive),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefMetaData>,
                fetchRefMetaData,
                (const package::ReferenceWithRepo &ref, const std::string &module, bool fetchInfo),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefStatistics>,
                getRefStatistics,
                (const repo::RefMetaData &meta),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<void>, prune, (), (override));
};

class MockPackageTask : public service::PackageTask
{
public:
    MockPackageTask()
        : service::PackageTask()
    {
    }

    bool monitorsDownloads() const
    {
        return isSignalConnected(
          QMetaMethod::fromSignal(&service::PackageTask::DataProgressChanged));
    }

    MOCK_METHOD(void, sendMessage, (const std::string &message), (override, noexcept));
};

class PackageUpdateActionTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        auto repoOwner = std::make_unique<MockRepo>(tempDir->path());
        repo = repoOwner.get();
        ON_CALL(*repo, isReferenceActive(_)).WillByDefault(Return(true));
        ON_CALL(*repo, hasActiveView(_)).WillByDefault(Return(true));
        cli = ocppi::cli::crun::Crun::New(tempDir->path()).value();
        auto containerBuilderOwner = std::make_unique<runtime::ContainerBuilder>(*cli);
        containerBuilder = containerBuilderOwner.get();
        pm = std::make_unique<MockPackageManager>(std::move(repoOwner),
                                                  std::move(containerBuilderOwner),
                                                  nullptr);
        EXPECT_CALL(*repo, getLayerItem(_, _))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](auto &&...) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("missing local module");
              return LINGLONG_ERR("not installed");
          });
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &) {
              return utils::error::Result<bool>{ false };
          });
        EXPECT_CALL(*pm, executePostInstallHooks(_))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const package::Reference &) {
              return utils::error::Result<void>{};
          });
    }

    void TearDown() override
    {
        pm.reset();
        cli.reset();
        tempDir.reset();
    }

    std::shared_ptr<service::PackageUpdateAction> planUpToDateApp(bool depsOnly)
    {
        auto app = testdata::id2V110;
        app.runtime.reset();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ app }));
        if (!depsOnly) {
            EXPECT_CALL(*pm, needToUpgrade(_, _, false)).WillOnce(Return(std::nullopt));
        }
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, getDefaultView(baseRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
        return service::PackageUpdateAction::create({}, depsOnly, false, *pm, *repo);
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<MockPackageManager> pm;
};

TEST_F(PackageUpdateActionTest, PrepareDoesNotReadRepositoryAndExecutionUsesCurrentApps)
{
    auto action = service::PackageUpdateAction::create({}, false, false, *pm, *repo);
    EXPECT_CALL(*repo, listLocalApps()).Times(0);
    ASSERT_TRUE(action->prepare());
    testing::Mock::VerifyAndClearExpectations(repo);

    const auto caller = std::this_thread::get_id();
    EXPECT_CALL(*repo, listLocalApps()).WillOnce([&]() {
        EXPECT_NE(std::this_thread::get_id(), caller);
        return utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>{
            std::vector<api::types::v1::PackageInfoV2>{}
        };
    });
    service::PackageTask task;
    auto executed = std::async(std::launch::async, [&] {
        return action->doAction(task);
    });
    auto result = executed.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeLocalNotFound));
}

TEST_F(PackageUpdateActionTest, UpgradeUsesBaselineFromLocalAppList)
{
    auto previous = testdata::id2V100;
    previous.runtime.reset();
    auto target = testdata::id2V110;
    target.runtime.reset();
    auto oldRef = package::Reference::fromPackageInfo(previous).value();
    auto newRef = package::Reference::fromPackageInfo(target).value();
    auto action = service::PackageUpdateAction::create({}, false, false, *pm, *repo);
    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ previous }));
    EXPECT_CALL(*repo, listLocalBy(_, _)).Times(0);
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(
        [&](const package::FuzzyReference &, const std::optional<package::Reference> &local, bool)
          -> utils::error::Result<
            std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>> {
            EXPECT_EQ(local, oldRef);
            return std::make_pair(package::ReferenceWithRepo{ .reference = newRef },
                                  std::vector<std::string>{ "binary", "develop" });
        });
    EXPECT_CALL(*pm, needToUpgrade(_, _, true)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(target).dump() }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "develop" }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
    });
    EXPECT_CALL(*repo,
                prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, activateRef(newRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, Update)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        testdata::idV100,
        testdata::id2V100,
      }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    bool baseActivated = false;
    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      // id1: app has no updates
      .WillOnce(Return(std::nullopt))
      // id1: runtime's extension has no updates
      .WillOnce(Return(std::nullopt))
      // id2: app has updates
      .WillOnce(DoAll(testing::InvokeWithoutArgs([&] {
                          EXPECT_TRUE(baseActivated);
                      }),
                      Return(std::make_pair(
                        package::ReferenceWithRepo{
                          .repo = api::types::v1::Repo{ .name = "repo" },
                          .reference = package::Reference::parse("main:id2/1.1.0/x86_64").value() },
                        std::vector<std::string>{ "binary", "develop" }))))
      // id2's dependencies: runtime's extension has no updates
      .WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // id1: base has updates
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:base/1.0.1/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // id1: runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)))
      // id2's dependencies: base has no updates
      .WillOnce(DoAll(testing::InvokeWithoutArgs([&] {
                          EXPECT_TRUE(baseActivated);
                      }),
                      SetArgReferee<1>(*baseRef),
                      Return(std::nullopt)))
      // id2's dependencies: runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::baseV101).dump() }))
      .WillOnce(Return(repo::RefMetaData{ "rev2", nlohmann::json(testdata::id2V110).dump() }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev3", nlohmann::json(testdata::id2V110).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }
        };
    });

    EXPECT_CALL(*repo, getLayerItem(*baseRef, "binary"))
      .WillOnce([](auto &&...) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("updated dependency not installed yet");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .Times(2)
      .WillRepeatedly(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));

    testing::Sequence installation;
    EXPECT_CALL(*repo, prepareModules(_, *baseRef, testing::ElementsAre("binary"), _, testing::_))
      .InSequence(installation)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, activateRef(*baseRef, testing::_))
      .InSequence(installation)
      .WillOnce([&](auto &&...) {
          baseActivated = true;
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*repo,
                prepareModules(_,
                               package::Reference::fromPackageInfo(testdata::id2V110).value(),
                               testing::ElementsAre("binary", "develop"),
                               _,
                               testing::_))
      .InSequence(installation)
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, pruneUnused()).WillOnce([]() -> utils::error::Result<void> {
        return LINGLONG_OK;
    });

    EXPECT_CALL(
      *pm,
      activateRef(package::Reference::fromPackageInfo(testdata::id2V110).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, SkipPruneWhenNothingChanged)
{
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);

    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV100);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      // app has no updates
      .WillOnce(Return(std::nullopt))
      // runtime's extension has no updates
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // base has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*baseRef), Return(std::nullopt)))
      // runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV100 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, DoesNotCleanOtherVersionsWithoutAnApplicationUpdate)
{
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, activateRef(_, _)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    for (const bool depsOnly : { false, true }) {
        SCOPED_TRACE(depsOnly);
        auto action = planUpToDateApp(depsOnly);

        service::PackageTask task;

        ASSERT_TRUE(action->prepare());
        auto result = action->doAction(task);
        ASSERT_TRUE(result) << result.error().message();
    }
}

TEST_F(PackageUpdateActionTest, PruneRepositoryWhenAutoPruneDisabled)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           true,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // runtime's extension has no updates
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(DoAll(SetArgReferee<1>(*baseRef), Return(std::nullopt)))
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::id2V110).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillOnce(Return(repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }));
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(
      *pm,
      activateRef(package::Reference::fromPackageInfo(testdata::id2V110).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).WillOnce(Return(utils::error::Result<void>{}));

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, InstallChangedDependencyAndPruneUnusedWhenAppUpdated)
{
    for (const bool activationSucceeds : { true, false }) {
        SCOPED_TRACE(activationSucceeds);
        auto action = service::PackageUpdateAction::create(
          std::vector<api::types::v1::PackageManager1Package>(),
          false,
          false,
          *pm,
          *repo);

        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));

        auto res = action->prepare();
        ASSERT_TRUE(res.has_value());

        auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
        ASSERT_TRUE(runtimeRef.has_value());

        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce(Return(std::make_pair(
            package::ReferenceWithRepo{
              .repo = api::types::v1::Repo{ .name = "repo" },
              .reference = package::Reference::parse("main:id2/1.1.0/x86_64").value() },
            std::vector<std::string>{ "binary" })))
          // runtime's extension has no updates
          .WillOnce(Return(std::nullopt));
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          // the updated app requires a new base
          .WillOnce(Return(std::make_pair(
            package::ReferenceWithRepo{
              .repo = api::types::v1::Repo{ .name = "repo" },
              .reference = package::Reference::parse("main:base/1.0.1/x86_64").value() },
            std::vector<std::string>{ "binary" })))
          .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::id2V110).dump() }))
          .WillOnce(Return(repo::RefMetaData{ "rev2", nlohmann::json(testdata::baseV101).dump() }));
        EXPECT_CALL(*repo, getRefStatistics(_))
          .Times(2)
          .WillRepeatedly([](const repo::RefMetaData &) {
              return utils::error::Result<repo::RefStatistics>{
                  repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }
              };
          });
        EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
        EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, testing::_))
          .Times(activationSucceeds ? 2 : 1)
          .WillRepeatedly([](service::Task &,
                             const package::Reference &,
                             const std::vector<std::string> &,
                             const std::optional<api::types::v1::Repo> &,
                             repo::LayerView *) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(
          *pm,
          activateRef(package::Reference::fromPackageInfo(testdata::baseV101).value(), testing::_))
          .WillOnce([activationSucceeds](const auto &,
                                         const repo::LayerView &) -> utils::error::Result<void> {
              LINGLONG_TRACE("activate updated dependency");
              if (!activationSucceeds) {
                  return LINGLONG_ERR("dependency activation failed");
              }
              return LINGLONG_OK;
          });
        EXPECT_CALL(
          *pm,
          activateRef(package::Reference::fromPackageInfo(testdata::id2V110).value(), testing::_))
          .Times(activationSucceeds ? 1 : 0)
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*pm, pruneUnused())
          .Times(activationSucceeds ? 1 : 0)
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*repo, prune()).Times(0);

        service::PackageTask task;

        res = action->doAction(task);
        EXPECT_EQ(res.has_value(), activationSucceeds);
    }
}

TEST_F(PackageUpdateActionTest, SendMessageWhenAppUpdateFails)
{
    LINGLONG_TRACE("send update failure message");

    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    MockPackageTask task;
    EXPECT_FALSE(task.monitorsDownloads());
    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(
        [&](const auto &, auto &, bool)
          -> utils::error::Result<
            std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>> {
            LINGLONG_TRACE("check monitor during update");
            EXPECT_FALSE(task.monitorsDownloads());
            return LINGLONG_ERR("update error");
        });
    EXPECT_CALL(*pm, pruneUnused()).Times(0);

    EXPECT_CALL(task, sendMessage(HasSubstr("failed to update app id1: update error")));

    res = action->doAction(task);
    ASSERT_FALSE(res.has_value());
    EXPECT_FALSE(task.monitorsDownloads());
}

TEST_F(PackageUpdateActionTest, BothModesContinueAfterOneApplicationFails)
{
    int argc = 0;
    QCoreApplication application(argc, nullptr);
    using UpgradeResult = utils::error::Result<
      std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>>;
    for (const bool downloadOnly : { false, true }) {
        SCOPED_TRACE(downloadOnly);
        auto app = testdata::id2V110;
        app.runtime.reset();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100, app }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce([](auto &&...) -> UpgradeResult {
              LINGLONG_TRACE("cannot prepare the first application");
              return LINGLONG_ERR("update unavailable");
          })
          .WillOnce(Return(std::nullopt));
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, getDefaultView(baseRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
        EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);
        EXPECT_CALL(*pm, activateRef(_, _)).Times(0);
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
        EXPECT_CALL(*pm, executePostInstallHooks(_)).Times(0);
        EXPECT_CALL(*pm, pruneUnused()).Times(0);

        auto action =
          service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
        ASSERT_TRUE(action->prepare());
        QStringList messages;
        QVariantMap result;
        service::PackageTaskQueue queue(nullptr);
        auto cleanup = utils::finally::finally([&] {
            queue.wait();
        });
        auto created =
          queue.addPackageTask([&](service::Task &task) -> linglong::utils::error::Result<void> {
              auto &package = dynamic_cast<service::PackageTask &>(task);
              auto executed = action->doAction(package);
              EXPECT_TRUE(executed);
              if (!executed) {
                  task.reportError(std::move(executed).error());
                  return LINGLONG_OK;
              }

              EXPECT_FALSE(task.isTaskDone());
              if (downloadOnly) {
                  package.Cancel();
              }
              return LINGLONG_OK;
          });
        ASSERT_TRUE(created);
        QObject::connect(&created->get(),
                         &service::PackageTask::TaskEvent,
                         &application,
                         [&](const QString &event, const QVariantMap &data) {
                             if (event == "message") {
                                 messages.push_back(data.value("message").toString());
                             }
                         });
        QObject::connect(&created->get(),
                         &service::PackageTask::TaskFinished,
                         &application,
                         [&](const QVariantMap &value) {
                             result = value;
                         });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (result.empty() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        ASSERT_FALSE(result.empty());
        EXPECT_EQ(result.value("code").toInt(),
                  downloadOnly ? static_cast<int>(utils::error::ErrorCode::Canceled) : 0);
        EXPECT_THAT(messages,
                    testing::ElementsAre(downloadOnly
                                           ? "failed to prepare update for id1: update unavailable"
                                           : "failed to update app id1: update unavailable"));
    }
}

TEST_F(PackageUpdateActionTest, BothModesFailWhenEveryApplicationFails)
{
    using UpgradeResult = utils::error::Result<
      std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>>;
    for (const bool downloadOnly : { false, true }) {
        SCOPED_TRACE(downloadOnly);
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(
            std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100, testdata::id2V100 }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .Times(2)
          .WillRepeatedly([](auto &&...) -> UpgradeResult {
              LINGLONG_TRACE("cannot prepare application updates");
              return LINGLONG_ERR("update unavailable");
          });
        EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);
        EXPECT_CALL(*pm, activateRef(_, _)).Times(0);
        EXPECT_CALL(*pm, pruneUnused()).Times(0);

        MockPackageTask task;
        EXPECT_CALL(task, sendMessage(HasSubstr("id1: update unavailable")));
        EXPECT_CALL(task, sendMessage(HasSubstr("id2: update unavailable")));
        auto action =
          service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
        ASSERT_TRUE(action->prepare());
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AppUpgradeFailed));
        EXPECT_NE(result.error().message().find(downloadOnly ? "all apps failed to prepare"
                                                             : "all apps failed to upgrade"),
                  std::string::npos);
    }
}

class PackageUpdateFlowTest : public PackageUpdateActionTest
{
protected:
    std::shared_ptr<service::PackageUpdateAction> planUpdate(bool updateBase,
                                                             bool downloadOnly = false)
    {
        auto previous = testdata::id2V100;
        previous.runtime.reset();
        auto target = testdata::id2V110;
        target.runtime.reset();
        const auto appRef = package::Reference::fromPackageInfo(target).value();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ previous }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce(Return(std::make_pair(
            package::ReferenceWithRepo{ .repo = { .name = "repo" }, .reference = appRef },
            std::vector<std::string>{ "binary" })));
        if (updateBase) {
            EXPECT_CALL(*pm, needToUpgrade(_, _, true))
              .WillOnce(Return(std::make_pair(
                package::ReferenceWithRepo{ .repo = { .name = "repo" }, .reference = baseRef },
                std::vector<std::string>{ "binary" })));
        } else {
            EXPECT_CALL(*pm, needToUpgrade(_, _, true))
              .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
            EXPECT_CALL(*repo, getDefaultView(baseRef))
              .WillOnce(Return(repo::LayerView{
                { .info = testdata::baseV101, .state = repo::LayerState::Ready } }));
        }
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .Times(updateBase ? 2 : 1)
          .WillRepeatedly([target, appRef](const auto &source, auto &&...) {
              const auto &info = source.reference == appRef ? target : testdata::baseV101;
              return utils::error::Result<repo::RefMetaData>{
                  repo::RefMetaData{ source.reference.id, nlohmann::json(info).dump() }
              };
          });
        EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](auto &&...) {
            return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
        });
        ON_CALL(*repo, prepareModules(_, _, _, _, _)).WillByDefault([](auto &&...) {
            return utils::error::Result<void>{};
        });
        ON_CALL(*pm, activateRef(_, _)).WillByDefault([](auto &&...) {
            return utils::error::Result<void>{};
        });
        return service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
    }
};

TEST_F(PackageUpdateFlowTest, DownloadProgressIncludesDependenciesAndWaitsForSuccessfulCompletion)
{
    service::PackageTask task;
    auto action = planUpdate(true);
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](auto &&...) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{ .needed_archived =
                                                                                 100 } };
    });
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _))
      .WillOnce([&task](service::Task &progress, auto &&...) {
          progress.reportDataProgress(200, 100);
          EXPECT_DOUBLE_EQ(task.percentage(), 49.5);
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _))
      .WillOnce([&task](service::Task &progress, auto &&...) {
          progress.reportDataProgress(200, 200);
          EXPECT_DOUBLE_EQ(task.percentage(), 99);
          EXPECT_FALSE(task.isTaskDone());
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, cleanupOtherAppVersions(appRef)).WillOnce([](auto &&...) {
        return utils::error::Result<bool>{ false };
    });

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(PackageUpdateFlowTest, CleanupFailureDoesNotFailAnAlreadyActivatedUpgrade)
{
    LINGLONG_TRACE("old version cleanup failure after successful activation");
    auto action = planUpdate(false);
    const auto targetRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    bool activated = false;
    EXPECT_CALL(*pm, activateRef(targetRef, _)).WillOnce([&](auto &&...) {
        activated = true;
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef))
      .WillOnce(Return(LINGLONG_ERR("old cleanup failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef))
      .WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    EXPECT_TRUE(activated);
    EXPECT_TRUE(result) << result.error().message();
}

TEST_F(PackageUpdateFlowTest, SuccessfulDependencyRunsHooksBeforeApplicationFailure)
{
    LINGLONG_TRACE("dependency is active before application download fails");
    auto action = planUpdate(true);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    bool dependencyActive = false;
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, activateRef(baseRef, _)).WillOnce([&](auto &&...) {
        dependencyActive = true;
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _))
      .WillOnce(Return(LINGLONG_ERR("application download failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(appRef)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(baseRef))
      .WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    EXPECT_FALSE(result);
    EXPECT_TRUE(dependencyActive);
}

TEST_F(PackageUpdateFlowTest, HooksRunImmediatelyAfterEachActivationAndBeforeCleanup)
{
    LINGLONG_TRACE("hooks follow each successful activation");
    auto action = planUpdate(true);
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, activateRef(baseRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(baseRef))
      .WillOnce(Return(LINGLONG_ERR("dependency hook failed")));
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, activateRef(appRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(appRef))
      .WillOnce(Return(LINGLONG_ERR("application hook failed")));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(appRef))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateFlowTest, DownloadOnlyDoActionCanBeCancelledAfterPlanningWithoutDeploying)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    auto action = planUpdate(true, true);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, activateRef(_, _)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_)).Times(0);
    ASSERT_TRUE(action->prepare());

    service::PackageTaskQueue queue(nullptr);
    QVariantMap result;
    auto cleanup = utils::finally::finally([&] {
        queue.wait();
    });
    auto created =
      queue.addPackageTask([action](service::Task &task) -> linglong::utils::error::Result<void> {
          auto &package = dynamic_cast<service::PackageTask &>(task);
          auto planned = action->doAction(package);
          EXPECT_TRUE(planned);
          if (!planned) {
              task.reportError(std::move(planned).error());
              return LINGLONG_OK;
          }

          EXPECT_FALSE(task.isTaskDone());
          package.Cancel();
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(),
                     &service::PackageTask::TaskFinished,
                     [&](const QVariantMap &value) {
                         result = value;
                     });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (result.empty() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::yield();
    }
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Canceled));
}

} // namespace
