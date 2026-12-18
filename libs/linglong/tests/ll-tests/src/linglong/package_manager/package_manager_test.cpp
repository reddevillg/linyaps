/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/scoped_runtime_paths.h"
#include "../../common/tempdir.h"
#include "linglong/adaptors/package_manager/package_manager1.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/api/types/v1/RepositoryCacheLayersItem.hpp"
#include "linglong/common/dir.h"
#include "linglong/common/serialize/json.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/layer_packager.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/remote_packages.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/finally/finally.h"

#include <QCoreApplication>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusServer>
#include <QDBusUnixFileDescriptor>
#include <QString>
#include <QVariant>
#include <QVariantMap>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace {

using namespace linglong;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;

namespace v1 = api::types::v1;

utils::error::Result<void> ok() noexcept
{
    return utils::error::Result<void>{};
}

api::types::v1::RepoConfigV2 makeConfig()
{
    return api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { api::types::v1::Repo{ .name = "stable", .url = "https://example.com/repo" } },
        .version = 2,
    };
}

package::Reference makeRef(const std::string &version = "1.0.0")
{
    return package::Reference::parse("main:org.example/" + version + "/x86_64").value();
}

std::string hostArch()
{
    return package::Architecture::currentCPUArchitecture().toString();
}

package::FuzzyReference makeFuzzyRef()
{
    return package::FuzzyReference::parse("main:org.example/1.0.0/x86_64").value();
}

package::ReferenceWithRepo makeRefWithRepo()
{
    return package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "stable" },
                                       .reference = makeRef() };
}

package::Reference makeRefWithId(const std::string &id, const std::string &version = "1.0.0")
{
    return package::Reference::parse("main:" + id + "/" + version + "/x86_64").value();
}

package::ReferenceWithRepo makeRefWithRepoFor(const std::string &id)
{
    return package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "stable" },
                                       .reference = makeRefWithId(id) };
}

api::types::v1::PackageInfoV2 makeAppInfo(const std::string &version = "1.0.0")
{
    return api::types::v1::PackageInfoV2{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "org.example",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = version,
    };
}

api::types::v1::RepositoryCacheLayersItem makeLayerItem(const package::Reference &ref,
                                                        const std::string &kind)
{
    return api::types::v1::RepositoryCacheLayersItem{
        .commit = "commit-1",
        .deleted = std::nullopt,
        .info =
          api::types::v1::PackageInfoV2{
            .arch = std::vector<std::string>{ ref.arch.toString() },
            .channel = ref.channel,
            .id = ref.id,
            .kind = kind,
            .packageInfoV2Module = "binary",
            .version = ref.version.toString(),
          },
        .repo = "stable",
        .state = repo::LayerState::Ready,
    };
}

long long replyCode(const QVariantMap &result)

{
    return result.value("code").toLongLong();
}

QString replyMessage(const QVariantMap &result)
{
    return result.value("message").toString();
}

// A repo collaborator that initializes a real ostree repository inside a temp
// dir, overrides the value-returning virtuals with injectable functions (same
// pattern as MockOstreeRepo) and keeps gmock verification for preparation,
// activation and pruning.
class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path, v1::RepoConfigV2 cfg)
        : repo::OSTreeRepo(path)
        , initialConfig(std::move(cfg))
    {
    }

    bool initialize()
    {
        auto ret = this->createNew(initialConfig);
        return ret.has_value();
    }

    std::function<utils::error::Result<package::Reference>(const package::FuzzyReference &, bool)>
      onClearReferenceLocal;
    std::function<utils::error::Result<package::ReferenceWithRepo>(const package::FuzzyReference &)>
      onLatestRemoteReference;
    std::function<utils::error::Result<repo::RemotePackages>(const package::FuzzyReference &,
                                                             const std::optional<v1::Repo> &)>
      onMatchRemoteByPriority;
    std::function<std::vector<std::string>(const package::Reference &)> onGetModuleList;
    std::function<repo::LayerView(const package::Reference &)> onGetDefaultView;
    std::function<bool(const package::Reference &)> onHasActiveView;
    std::function<utils::error::Result<v1::RepositoryCacheLayersItem>(const package::Reference &,
                                                                      std::string)>
      onGetLayerItem;
    std::function<utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>(
      const linglong::repo::repoCacheQuery &)>
      onListLocalBy;

    utils::error::Result<package::Reference> clearReferenceLocal(
      const package::FuzzyReference &fuzzyRef, bool semanticMatching) const noexcept override
    {
        LINGLONG_TRACE("clearReferenceLocal");
        if (onClearReferenceLocal) {
            return onClearReferenceLocal(fuzzyRef, semanticMatching);
        }
        return LINGLONG_ERR("not mocked");
    }

    utils::error::Result<package::ReferenceWithRepo> latestRemoteReference(
      const package::FuzzyReference &fuzzyRef, const std::string &) const noexcept override
    {
        LINGLONG_TRACE("latestRemoteReference");
        if (onLatestRemoteReference) {
            return onLatestRemoteReference(fuzzyRef);
        }
        return LINGLONG_ERR("not mocked");
    }

    utils::error::Result<repo::RemotePackages>
    matchRemoteByPriority(const package::FuzzyReference &fuzzyRef,
                          const std::optional<v1::Repo> &repo) const noexcept override
    {
        LINGLONG_TRACE("matchRemoteByPriority");
        if (onMatchRemoteByPriority) {
            return onMatchRemoteByPriority(fuzzyRef, repo);
        }
        return LINGLONG_ERR("not mocked");
    }

    std::vector<std::string> getModuleList(const package::Reference &ref) const noexcept override
    {
        LINGLONG_TRACE("getModuleList");
        if (onGetModuleList) {
            return onGetModuleList(ref);
        }
        return {};
    }

    repo::LayerView getDefaultView(const package::Reference &ref) const noexcept override
    {
        if (onGetDefaultView) {
            return onGetDefaultView(ref);
        }
        return repo::OSTreeRepo::getDefaultView(ref);
    }

    bool hasActiveView(const package::Reference &ref) const noexcept override
    {
        return onHasActiveView ? onHasActiveView(ref) : repo::OSTreeRepo::hasActiveView(ref);
    }

    std::function<utils::error::Result<package::LayerDir>(
      const package::Reference &, std::vector<std::string> *, repo::LayerView *)>
      onGetMergedModuleDir;

    utils::error::Result<package::LayerDir>
    getMergedModuleDir(const package::Reference &ref,
                       std::vector<std::string> *modules = nullptr,
                       repo::LayerView *layers = nullptr) const noexcept override
    {
        if (onGetMergedModuleDir) {
            return onGetMergedModuleDir(ref, modules, layers);
        }
        return repo::OSTreeRepo::getMergedModuleDir(ref, modules, layers);
    }

    utils::error::Result<v1::RepositoryCacheLayersItem>
    getLayerItem(const package::Reference &ref, std::string module) const noexcept override
    {
        LINGLONG_TRACE("getLayerItem");
        if (onGetLayerItem) {
            return onGetLayerItem(ref, std::move(module));
        }
        return repo::OSTreeRepo::getLayerItem(ref, std::move(module));
    }

    utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>
    listLocalBy(const linglong::repo::repoCacheQuery &query,
                bool preferActive = false) const noexcept override
    {
        LINGLONG_TRACE("listLocalBy");
        if (onListLocalBy) {
            return onListLocalBy(query);
        }
        return repo::OSTreeRepo::listLocalBy(query, preferActive);
    }

    MOCK_METHOD(utils::error::Result<void>,
                prepareModules,
                (service::Task & taskContext,
                 const package::Reference &ref,
                 const std::vector<std::string> &modules,
                 const repo::ModuleSources &remote,
                 repo::LayerView *view),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                activateReference,
                (const package::Reference &ref,
                 const std::optional<package::Reference> &oldRef,
                 const repo::LayerView &view,
                 bool publish),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>, prune, (), (override, noexcept));

private:
    v1::RepoConfigV2 initialConfig;
};

class TestPackageManager : public service::PackageManager
{
public:
    TestPackageManager(std::unique_ptr<repo::OSTreeRepo> repository,
                       std::filesystem::path runningLock)
        : PackageManager(std::move(repository), nullptr, nullptr)
        , runningLock(std::move(runningLock))
    {
    }

    std::vector<api::types::v1::ContainerProcessStateInfo> containers;

protected:
    utils::error::Result<LockedRunningContainers> lockRunningContainers() noexcept override
    {
        LINGLONG_TRACE("lock test running containers");
        auto lock =
          utils::filelock::FileLock::create(runningLock, utils::filelock::LockType::Write);
        if (!lock) {
            return LINGLONG_ERR(lock);
        }
        auto locked = lock->lock(utils::filelock::LockType::Write);
        if (!locked) {
            return LINGLONG_ERR(locked);
        }
        return LockedRunningContainers{ std::move(*lock), containers };
    }

private:
    std::filesystem::path runningLock;
};

class PackageManagerTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        LINGLONG_TRACE("SetUp");
        tempDir = std::make_unique<TempDir>();
        repoDir = tempDir->path() / "repo";
        std::filesystem::create_directories(repoDir);

        config = makeConfig();
        repoOwner = std::make_unique<NiceMock<MockRepo>>(repoDir, config);
        ASSERT_TRUE(repoOwner->initialize());
        repo = repoOwner.get();

        pmOwner = std::make_unique<TestPackageManager>(std::move(repoOwner),
                                                       tempDir->path() / "running.lock");
        pm = pmOwner.get();

        // Value-returning repo collaborators fail closed by default; the
        // void-returning mocks use gmock's built-in default (engaged Result<void>).
    }

    void setConfiguration(const v1::RepoConfigV2 &next)
    {
        pm->initDaemonMode(true);
        new adaptors::package_manger::PackageManager1(pm);
        QDBusServer server(
          QString::fromStdString("unix:path=" + (tempDir->path() / "bus").string()));
        ASSERT_TRUE(server.isConnected());
        std::vector<QDBusConnection> connections;
        const QString path = "/org/deepin/linglong/PackageManager1";
        QObject::connect(&server, &QDBusServer::newConnection, [&](const auto &connection) {
            connections.push_back(connection);
            EXPECT_TRUE(
              connections.back().registerObject(path, pm, QDBusConnection::ExportAdaptors));
        });
        auto client = QDBusConnection::connectToPeer(server.address(), "pm-configuration-test");
        ASSERT_TRUE(client.isConnected());
        auto disconnect = utils::finally::finally([] {
            QDBusConnection::disconnectFromPeer("pm-configuration-test");
        });
        auto message = QDBusMessage::createMethodCall({},
                                                      path,
                                                      "org.deepin.linglong.PackageManager1",
                                                      "SetConfiguration");
        message.setArguments({ common::serialize::toQVariantMap(next) });
        auto call = client.asyncCall(message, 5000);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!call.isFinished() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        ASSERT_TRUE(call.isFinished());
        ASSERT_NE(call.reply().type(), QDBusMessage::ErrorMessage)
          << call.reply().errorMessage().toStdString();
    }

    int argc{ 0 };
    QCoreApplication application{ argc, nullptr };
    std::unique_ptr<TempDir> tempDir;
    std::filesystem::path repoDir;
    v1::RepoConfigV2 config;
    std::unique_ptr<NiceMock<MockRepo>> repoOwner;
    NiceMock<MockRepo> *repo{ nullptr };
    std::unique_ptr<service::PackageManager> pmOwner;
    service::PackageManager *pm{ nullptr };
};

TEST_F(PackageManagerTest, GetConfiguration_WhenDaemonNotInitialized_ReturnsError)
{
    auto result = pm->getConfiguration();

    EXPECT_NE(replyCode(result), 0);
    EXPECT_THAT(replyMessage(result).toStdString(), HasSubstr("daemon mode not initialized"));
}

TEST_F(PackageManagerTest, GetConfiguration_AfterDaemonModeInit_ReturnsSerializedRepoConfig)
{
    pm->initDaemonMode(true);

    auto result = pm->getConfiguration();

    EXPECT_EQ(result.value("defaultRepo").toString(), QString("stable"));
    ASSERT_FALSE(result.value("repos").toList().isEmpty());
}

TEST_F(PackageManagerTest, SetConfiguration_AppliesNewValidConfig)
{
    pm->initDaemonMode(true);

    v1::RepoConfigV2 newConfig{
        .defaultRepo = "edge",
        .repos = { api::types::v1::Repo{ .name = "stable", .url = "https://example.com/repo" },
                   api::types::v1::Repo{ .name = "edge", .url = "https://edge.example.com/repo" } },
        .version = 2,
    };

    ASSERT_NO_FATAL_FAILURE(setConfiguration(newConfig));

    EXPECT_EQ(pm->getConfiguration().value("defaultRepo").toString(), QString("edge"));
}

TEST_F(PackageManagerTest, SetConfiguration_WhenConfigUnchanged_KeepsConfig)
{
    pm->initDaemonMode(true);

    ASSERT_NO_FATAL_FAILURE(setConfiguration(config));

    EXPECT_EQ(pm->getConfiguration().value("defaultRepo").toString(), QString("stable"));
}

TEST_F(PackageManagerTest, Install_WhenDaemonNotInitialized_ReturnsError)
{
    auto result = pm->Install(QVariantMap{});

    EXPECT_NE(replyCode(result), 0);
    EXPECT_THAT(replyMessage(result).toStdString(), HasSubstr("daemon mode not initialized"));
}

TEST_F(PackageManagerTest, Search_InvalidParameters_ReturnsError)
{
    pm->initDaemonMode(true);

    auto result = pm->Search(QVariantMap{});

    EXPECT_NE(replyCode(result), 0);
}

TEST_F(PackageManagerTest, InstallRef_PreparesAndActivatesSingleModule)
{
    LINGLONG_TRACE("prepare and activate one module");
    service::Task taskPlaceholder;
    const auto source = makeRefWithRepo();

    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, source.reference, ElementsAre("binary"), _, _))
      .WillOnce(testing::DoAll(
        testing::SetArgPointee<4>(repo::LayerView{ makeLayerItem(source.reference, "app") }),
        Return(ok())));
    EXPECT_CALL(*repo, activateReference(source.reference, testing::Eq(std::nullopt), _, true))
      .WillOnce(Return(ok()));

    auto result = pm->installRef(taskPlaceholder,
                                 source.reference,
                                 { "binary" },
                                 { { "binary", source.repo } });

    EXPECT_TRUE(result.has_value());
}

TEST_F(PackageManagerTest, InstallRef_WhenPreparationFails_DoesNotActivate)
{
    LINGLONG_TRACE("preparation failure stops activation");
    service::Task taskPlaceholder;
    const auto source = makeRefWithRepo();

    EXPECT_CALL(*repo, prepareModules(_, source.reference, ElementsAre("binary"), _, _))
      .WillOnce(Return(LINGLONG_ERR("preparation failed")));
    EXPECT_CALL(*repo, activateReference(_, _, _, _)).Times(0);

    auto result = pm->installRef(taskPlaceholder,
                                 source.reference,
                                 { "binary" },
                                 { { "binary", source.repo } });

    EXPECT_FALSE(result.has_value());
}

TEST_F(PackageManagerTest, InstallRef_EmptyModules_PreparesAndActivatesLocalView)
{
    service::Task taskPlaceholder;

    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, makeRef(), testing::IsEmpty(), testing::IsEmpty(), _))
      .WillOnce(testing::DoAll(
        testing::SetArgPointee<4>(repo::LayerView{ makeLayerItem(makeRef(), "app") }),
        Return(ok())));
    EXPECT_CALL(*repo, activateReference(makeRef(), testing::Eq(std::nullopt), _, true))
      .WillOnce(Return(ok()));

    auto result = pm->installRef(taskPlaceholder, makeRef(), {}, {});

    EXPECT_TRUE(result.has_value());
}

TEST_F(PackageManagerTest, InstallRef_InstallsAllModules)
{
    service::Task taskPlaceholder;

    const auto source = makeRefWithRepo();
    repo::LayerView view{ makeLayerItem(source.reference, "app") };
    auto develop = view.front();
    develop.commit = "commit-2";
    develop.info.packageInfoV2Module = "develop";
    view.push_back(std::move(develop));

    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, source.reference, ElementsAre("binary", "develop"), _, _))
      .WillOnce(testing::DoAll(testing::SetArgPointee<4>(view), Return(ok())));
    EXPECT_CALL(*repo,
                activateReference(source.reference,
                                  testing::Eq(std::nullopt),
                                  ElementsAre(testing::Field(&repo::LayerItem::commit, "commit-1"),
                                              testing::Field(&repo::LayerItem::commit, "commit-2")),
                                  true))
      .WillOnce(Return(ok()));

    auto result = pm->installRef(taskPlaceholder,
                                 source.reference,
                                 { "binary", "develop" },
                                 { { "binary", source.repo }, { "develop", source.repo } });

    EXPECT_TRUE(result.has_value());
}

TEST_F(PackageManagerTest, InstallRef_WhenBatchPreparationFailsStopsAndReturnsError)
{
    LINGLONG_TRACE("failed module batch is not activated");
    service::Task taskPlaceholder;

    EXPECT_CALL(*repo, prepareModules(_, makeRef(), ElementsAre("binary", "develop"), _, _))
      .WillOnce(Return(LINGLONG_ERR("preparation failed")));
    EXPECT_CALL(*repo, activateReference(_, _, _, _)).Times(0);

    auto result = pm->installRef(taskPlaceholder, makeRef(), { "binary", "develop" }, {});

    EXPECT_FALSE(result.has_value());
}

TEST_F(PackageManagerTest, NeedToInstall_InstalledDependencyDoesNotQueryRemote)
{
    auto installed = makeRef();
    bool remoteQueried = false;
    repo->onClearReferenceLocal = [installed](const auto &, bool) {
        return utils::error::Result<package::Reference>{ installed };
    };
    repo->onLatestRemoteReference = [&remoteQueried](const auto &) {
        LINGLONG_TRACE("unexpected latestRemoteReference");
        remoteQueried = true;
        return LINGLONG_ERR("should not be reached");
    };
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);

    auto result = pm->needToInstall("org.example", std::nullopt);

    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(*result);
    EXPECT_FALSE(remoteQueried);
}

TEST_F(PackageManagerTest, NeedToInstall_MissingDependencyReturnsRemoteRef)
{
    LINGLONG_TRACE("NeedToInstall_MissingDependencyReturnsRemoteRef");
    repo->onClearReferenceLocal = [](const auto &, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("not found");
    };
    repo->onLatestRemoteReference = [](const auto &) {
        return utils::error::Result<package::ReferenceWithRepo>{ makeRefWithRepo() };
    };
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);

    auto result = pm->needToInstall("org.example", std::nullopt);

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(*result);
    EXPECT_EQ((*result)->reference, makeRef());
}

TEST_F(PackageManagerTest, NeedToInstall_WhenRemoteLookupFails_ReturnsError)
{
    LINGLONG_TRACE("NeedToInstall_WhenRemoteLookupFails_ReturnsError");
    repo->onClearReferenceLocal = [](const auto &, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("not found");
    };
    repo->onLatestRemoteReference = [](const auto &) {
        LINGLONG_TRACE("latestRemoteReference");
        return LINGLONG_ERR("remote lookup failed for org.example");
    };
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);

    auto result = pm->needToInstall("org.example", std::nullopt);

    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), HasSubstr("remote lookup failed for org.example"));
}

TEST_F(PackageManagerTest, NeedToInstall_InvalidDependencyRef_ReturnsError)
{

    auto result = pm->needToInstall("org.example/1.0.0/not-a-real-architecture", std::nullopt);

    EXPECT_FALSE(result.has_value());
}

TEST_F(PackageManagerTest, NeedToInstall_AppliesProvidedChannelWhenMissing)
{
    LINGLONG_TRACE("NeedToInstall_AppliesProvidedChannelWhenMissing");
    bool channelChecked = false;
    repo->onClearReferenceLocal = [&channelChecked](const package::FuzzyReference &fuzzyRef, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        channelChecked = true;
        EXPECT_EQ(fuzzyRef.channel, std::make_optional<std::string>("main"));
        return LINGLONG_ERR("not found");
    };
    repo->onLatestRemoteReference = [](const auto &) {
        LINGLONG_TRACE("latestRemoteReference");
        return LINGLONG_ERR("remote down");
    };

    auto result = pm->needToInstall("org.example", "main");

    EXPECT_FALSE(result.has_value());
    EXPECT_TRUE(channelChecked);
}

TEST_F(PackageManagerTest, NeedToInstall_WhenAlreadyInstalled_ReturnsNullopt)
{
    auto installed = makeRef();
    repo->onClearReferenceLocal = [installed](const auto &, bool) {
        return utils::error::Result<package::Reference>{ installed };
    };

    auto result = pm->needToInstall("org.example", std::nullopt);

    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(*result);
}

TEST_F(PackageManagerTest, NeedToInstall_WhenNotInstalled_ReturnsRemoteRef)
{
    LINGLONG_TRACE("NeedToInstall_WhenNotInstalled_ReturnsRemoteRef");
    auto remote = makeRefWithRepo();
    repo->onClearReferenceLocal = [](const auto &, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("not found");
    };
    repo->onLatestRemoteReference = [remote](const auto &) {
        return utils::error::Result<package::ReferenceWithRepo>{ remote };
    };

    auto result = pm->needToInstall("org.example", std::nullopt);

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(*result);
    EXPECT_EQ((*result)->reference.toString(), makeRef().toString());
}

TEST_F(PackageManagerTest, NeedToInstall_InvalidRef_ReturnsError)
{
    auto result = pm->needToInstall("org.example/1.0.0/not-a-real-architecture", std::nullopt);

    EXPECT_FALSE(result.has_value());
}

TEST_F(PackageManagerTest, NeedToUpgrade_WhenNoLocalAndNoInstallIfMissing_ReturnsNullopt)
{
    std::optional<package::Reference> local;
    repo->onClearReferenceLocal = [](const auto &, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("not found");
    };

    auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);

    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(*result);
}

TEST_F(PackageManagerTest, NeedToUpgrade_WhenRemoteMatchFails_ReturnsError)
{
    LINGLONG_TRACE("NeedToUpgrade_WhenRemoteMatchFails_ReturnsError");
    std::optional<package::Reference> local = makeRef();
    bool moduleListQueried = false;
    repo->onGetDefaultView = [&moduleListQueried](const auto &) {
        moduleListQueried = true;
        return repo::LayerView{};
    };
    repo->onMatchRemoteByPriority = [](const auto &, const auto &) {
        LINGLONG_TRACE("matchRemoteByPriority");
        return LINGLONG_ERR("remote match failed for org.example");
    };
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _)).Times(0);

    auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);

    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), HasSubstr("remote match failed for org.example"));
    EXPECT_FALSE(moduleListQueried);
}

TEST_F(PackageManagerTest, NeedToUpgrade_WhenLocalIsUpToDate_ReturnsNullopt)
{
    std::optional<package::Reference> local = makeRef("1.0.0");

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "stable" }, { makeAppInfo("0.9.0") });
    repo->onMatchRemoteByPriority = [&remote](const auto &, const auto &) {
        return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
    };

    auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);

    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(*result);
}

TEST_F(PackageManagerTest, NeedToUpgrade_WhenMissingAndInstallRequested_ReturnsInstallPair)
{
    std::optional<package::Reference> local;

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "stable" }, { makeAppInfo("1.0.0") });
    repo->onClearReferenceLocal = [](const auto &, bool) {
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("not found");
    };
    repo->onMatchRemoteByPriority = [&remote](const auto &, const auto &) {
        return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
    };

    auto result = pm->needToUpgrade(makeFuzzyRef(), local, true);

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(*result);
    EXPECT_THAT((**result).modules, ElementsAre("binary"));
}

TEST_F(PackageManagerTest, NeedToUpgrade_WhenLocalIsOutdated_ReturnsUpgradeModules)
{
    std::optional<package::Reference> local = makeRef("0.9.0");

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "stable" }, { makeAppInfo("1.0.0") });
    repo->onGetDefaultView = [](const auto &ref) {
        auto binary = makeLayerItem(ref, "app");
        auto develop = binary;
        develop.info.packageInfoV2Module = "develop";
        return repo::LayerView{ binary, develop };
    };
    repo->onMatchRemoteByPriority = [&remote](const auto &, const auto &) {
        return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
    };

    auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(*result);
    EXPECT_THAT((**result).modules, ElementsAre("binary"));
}

TEST_F(PackageManagerTest, UpgradeVersionComesFromPrimaryRatherThanNewerExtraModules)
{
    std::optional<package::Reference> local = makeRef("1.0.0");
    auto binary = makeAppInfo("2.0.0");
    auto extra = makeAppInfo("3.0.0");
    extra.packageInfoV2Module = "develop";
    repo->onGetDefaultView = [](const auto &ref) {
        return repo::LayerView{ makeLayerItem(ref, "app") };
    };
    repo->onMatchRemoteByPriority = [binary, extra](const auto &, const auto &) {
        repo::RemotePackages candidates;
        candidates.addPackages(api::types::v1::Repo{ .name = "extra", .priority = 10 }, { extra });
        candidates.addPackages(api::types::v1::Repo{ .name = "main", .priority = 10 }, { binary });
        return utils::error::Result<repo::RemotePackages>{ std::move(candidates) };
    };
    auto result =
      pm->needToUpgrade(package::FuzzyReference::parse("main:org.example").value(), local, false);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(result->has_value());
    EXPECT_EQ(result->value().reference, makeRef("2.0.0"));
    EXPECT_THAT(result->value().modules, ElementsAre("binary"));
    EXPECT_EQ(result->value().sources.at("binary").name, "main");
}

TEST_F(PackageManagerTest, UpgradeSelectsBinaryWhenTheNewReferenceAlsoHasRuntime)
{
    std::optional<package::Reference> local = makeRef("1.0.0");
    auto binary = makeAppInfo("2.0.0");
    auto runtime = binary;
    runtime.packageInfoV2Module = "runtime";
    repo->onGetDefaultView = [](const auto &ref) {
        auto item = makeLayerItem(ref, "app");
        item.info.packageInfoV2Module = "runtime";
        return repo::LayerView{ item };
    };
    repo->onMatchRemoteByPriority = [binary, runtime](const auto &, const auto &) {
        repo::RemotePackages candidates;
        candidates.addPackages(api::types::v1::Repo{ .name = "legacy", .priority = 10 },
                               { runtime });
        candidates.addPackages(api::types::v1::Repo{ .name = "main", .priority = 10 }, { binary });
        return utils::error::Result<repo::RemotePackages>{ std::move(candidates) };
    };
    auto result =
      pm->needToUpgrade(package::FuzzyReference::parse("main:org.example").value(), local, false);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(result->has_value());
    EXPECT_THAT(result->value().modules, ElementsAre("binary"));
    EXPECT_EQ(result->value().sources.at("binary").name, "main");
}

TEST_F(PackageManagerTest, UpgradeSelectsSeparateModuleSourcesFromTheChosenCandidates)
{
    std::optional<package::Reference> local = makeRef("0.9.0");
    auto binary = makeAppInfo("1.0.0");
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    repo->onGetDefaultView = [](const auto &ref) {
        auto main = makeLayerItem(ref, "app");
        auto extra = main;
        extra.info.packageInfoV2Module = "develop";
        return repo::LayerView{ main, extra };
    };
    repo->onMatchRemoteByPriority = [binary, develop](const auto &, const auto &) {
        repo::RemotePackages candidates;
        candidates.addPackages(api::types::v1::Repo{ .name = "first", .priority = 10 }, { binary });
        candidates.addPackages(api::types::v1::Repo{ .name = "second", .priority = 10 },
                               { develop });
        return utils::error::Result<repo::RemotePackages>{ std::move(candidates) };
    };
    auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    EXPECT_EQ(result->value().reference, makeRef());
    EXPECT_THAT(result->value().modules, ElementsAre("binary", "develop"));
    EXPECT_EQ(result->value().sources.at("binary").name, "first");
    EXPECT_EQ(result->value().sources.at("develop").name, "second");
}

TEST_F(PackageManagerTest, NeedToUpgrade_KeepsLocalModulesRegardlessOfPreparationState)
{
    LINGLONG_TRACE("select locally available upgrade modules");

    for (const auto state :
         { repo::LayerState::CheckingOut, repo::LayerState::Merging, repo::LayerState::Ready }) {
        SCOPED_TRACE(static_cast<int>(state));
        std::optional<package::Reference> local = makeRef("0.9.0");
        const auto target = makeRef();
        repo->onGetDefaultView = [](const auto &ref) {
            auto binary = makeLayerItem(ref, "app");
            auto locale = binary;
            locale.info.packageInfoV2Module = "locale";
            auto develop = binary;
            develop.info.packageInfoV2Module = "develop";
            return repo::LayerView{ binary, locale, develop };
        };
        repo->onGetLayerItem =
          [target, state](const auto &ref,
                          std::string module) -> utils::error::Result<repo::LayerItem> {
            LINGLONG_TRACE("find local target module");
            EXPECT_EQ(ref, target);
            if (module == "develop") {
                return LINGLONG_ERR("module is missing locally and remotely");
            }

            auto item = makeLayerItem(ref, "app");
            item.info.packageInfoV2Module = module;
            item.state = state;
            return item;
        };
        repo->onMatchRemoteByPriority = [](const auto &, const auto &) {
            repo::RemotePackages remote;
            remote.addPackages(api::types::v1::Repo{ .name = "stable" }, { makeAppInfo() });
            return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
        };

        auto result = pm->needToUpgrade(makeFuzzyRef(), local, false);
        ASSERT_TRUE(result) << result.error().message();
        ASSERT_TRUE(result->has_value());
        EXPECT_EQ(result->value().reference, target);
        EXPECT_THAT(result->value().modules, ElementsAre("binary", "locale"));
    }
}

TEST_F(PackageManagerTest, Uninstall_WhenGetLayerItemFails_ReturnsError)
{
    service::PackageTask taskPlaceholder([](service::Task &) { }, nullptr);
    repo->onGetLayerItem = [](const package::Reference &, std::string) {
        LINGLONG_TRACE("getLayerItem");
        return LINGLONG_ERR("layer lookup failed for org.example");
    };
    EXPECT_CALL(*repo, prune()).Times(0);

    auto result = pm->Uninstall(taskPlaceholder, makeRef(), "binary", false);

    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), HasSubstr("layer lookup failed for org.example"));
}

TEST_F(PackageManagerTest, Uninstall_WhenUninstallingNonAppModule_Completes)
{
    service::PackageTask taskPlaceholder([](service::Task &) { }, nullptr);

    const auto ref = makeRef();
    std::vector<repo::OSTreeRepo::LayerImport> sources;
    for (const std::string module : { "binary", "develop" }) {
        const auto source = tempDir->path() / module;
        std::filesystem::create_directories(source / "files");
        auto info = makeLayerItem(ref, "base").info;
        info.packageInfoV2Module = module;
        std::ofstream(source / "info.json") << nlohmann::json(info).dump();
        std::ofstream(source / "files" / module) << module;
        sources.push_back({ package::LayerDir(source), {} });
    }
    ASSERT_TRUE(repo->importLayerDirs(sources));
    ASSERT_EQ(repo->getRefItems(ref).size(), 2);
    EXPECT_CALL(*repo, prune()).WillOnce(Return(ok()));

    auto result = pm->Uninstall(taskPlaceholder, ref, "binary", false);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(taskPlaceholder.state(), linglong::api::types::v1::State::Succeed);
    EXPECT_TRUE(repo->getRefItems(ref).empty());
}

TEST_F(PackageManagerTest, InstallFromFile_WhenDaemonNotInitialized_ReturnsError)
{
    auto result = pm->InstallFromFile(QDBusUnixFileDescriptor{ -1 }, "layer", QVariantMap{});

    EXPECT_NE(replyCode(result), 0);
    EXPECT_THAT(replyMessage(result).toStdString(), HasSubstr("daemon mode not initialized"));
}

TEST_F(PackageManagerTest, Prune_WhenDaemonNotInitialized_ReturnsError)
{
    auto result = pm->Prune();

    EXPECT_NE(replyCode(result), 0);
    EXPECT_THAT(replyMessage(result).toStdString(), HasSubstr("daemon mode not initialized"));
}

struct ImportedLayer
{
    package::Reference reference;
    api::types::v1::RepositoryCacheLayersItem item;
};

std::optional<ImportedLayer> importLayer(repo::OSTreeRepo &targetRepo,
                                         const std::filesystem::path &workspace,
                                         const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::optional<std::string> &base = std::nullopt,
                                         const std::optional<std::string> &runtime = std::nullopt);

TEST_F(PackageManagerTest, Prune_WhenListingLayersFails_ReturnsError)
{
    repo->onListLocalBy = [](const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        LINGLONG_TRACE("listLocalBy");
        return LINGLONG_ERR("cannot list layers");
    };

    auto result = pm->pruneUnused();

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), HasSubstr("cannot list layers"));
}

TEST_F(PackageManagerTest, Prune_WhenNoLayersExist_ReturnsSuccess)
{
    repo->onListLocalBy = [](const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        return std::vector<v1::RepositoryCacheLayersItem>{};
    };

    auto result = pm->pruneUnused();

    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, Prune_ReservesAppBaseAndRuntimeDependencies)
{
    const auto workspace = tempDir->path() / "layer-sources";
    auto appLayer = importLayer(*repo,
                                workspace,
                                "org.example.app",
                                "1.0.0",
                                "app",
                                "binary",
                                "org.deepin.base/23.0.0",
                                "org.deepin.runtime/23.0.0");
    auto baseLayer = importLayer(*repo, workspace, "org.deepin.base", "23.0.0", "base", "binary");
    auto runtimeLayer =
      importLayer(*repo, workspace, "org.deepin.runtime", "23.0.0", "runtime", "runtime");
    ASSERT_TRUE(appLayer);
    ASSERT_TRUE(baseLayer);
    ASSERT_TRUE(runtimeLayer);

    repo->onListLocalBy = [items =
                             std::vector<v1::RepositoryCacheLayersItem>{ appLayer->item,
                                                                         baseLayer->item,
                                                                         runtimeLayer->item }](
                            const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        return items;
    };
    repo->onClearReferenceLocal =
      [baseRef = baseLayer->reference,
       runtimeRef = runtimeLayer->reference](const package::FuzzyReference &fuzzy,
                                             bool) -> utils::error::Result<package::Reference> {
        if (fuzzy.id == "org.deepin.base") {
            return baseRef;
        }
        if (fuzzy.id == "org.deepin.runtime") {
            return runtimeRef;
        }
        LINGLONG_TRACE("clearReferenceLocal");
        return LINGLONG_ERR("unexpected reference");
    };
    repo->onGetModuleList = [](const package::Reference &ref) {
        if (ref.id == "org.deepin.runtime") {
            return std::vector<std::string>{ "runtime" };
        }
        return std::vector<std::string>{ "binary" };
    };
    repo->onGetLayerItem =
      [appItem = appLayer->item, baseItem = baseLayer->item, runtimeItem = runtimeLayer->item](
        const package::Reference &ref,
        std::string) -> utils::error::Result<v1::RepositoryCacheLayersItem> {
        if (ref.id == "org.example.app") {
            return appItem;
        }
        if (ref.id == "org.deepin.base") {
            return baseItem;
        }
        if (ref.id == "org.deepin.runtime") {
            return runtimeItem;
        }
        LINGLONG_TRACE("getLayerItem");
        return LINGLONG_ERR("unexpected reference");
    };

    auto result = pm->pruneUnused();

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(repo->getLayerDir(appLayer->reference, "binary").has_value())
      << "app layer must survive pruning as a reserved layer";
    EXPECT_TRUE(repo->getLayerDir(baseLayer->reference, "binary").has_value())
      << "base dependency must survive pruning as a reserved layer";
    EXPECT_TRUE(repo->getLayerDir(runtimeLayer->reference, "runtime").has_value())
      << "runtime dependency must survive pruning as a reserved layer";
}

TEST_F(PackageManagerTest, Prune_RemovesUnreferencedLayer)
{
    const auto workspace = tempDir->path() / "layer-sources";
    auto baseLayer = importLayer(*repo, workspace, "org.deepin.base", "23.0.0", "base", "binary");
    ASSERT_TRUE(baseLayer) << "failed to import unreferenced layer fixture";
    const auto deployedLayer = repoDir / "layers" / baseLayer->item.commit;
    ASSERT_TRUE(std::filesystem::exists(deployedLayer))
      << "layer fixture must be deployed before pruning";

    repo->onListLocalBy = [item = baseLayer->item](const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        return std::vector<v1::RepositoryCacheLayersItem>{ item };
    };
    repo->onGetModuleList = [](const package::Reference &) {
        return std::vector<std::string>{ "binary" };
    };
    repo->onGetLayerItem =
      [item = baseLayer->item](const package::Reference &,
                               std::string) -> utils::error::Result<v1::RepositoryCacheLayersItem> {
        return item;
    };

    auto result = pm->pruneUnused();

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(std::filesystem::exists(deployedLayer))
      << "unreferenced layer directory must be deleted";
}

TEST_F(PackageManagerTest, Prune_SkipsNonMainAndInvalidLayers)
{
    auto ref = package::Reference::parse("main:org.example.app/1.0.0/x86_64").value();
    auto developItem = makeLayerItem(ref, "app");
    developItem.info.packageInfoV2Module = "develop";

    auto invalidItem = makeLayerItem(ref, "app");
    invalidItem.info.arch.clear();

    repo->onListLocalBy = [developItem, invalidItem](const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        return std::vector<v1::RepositoryCacheLayersItem>{ developItem, invalidItem };
    };

    auto result = pm->pruneUnused();

    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, Prune_IgnoresInvalidDependencyReferences)
{
    auto appRef = package::Reference::parse("main:org.example.app/1.0.0/x86_64").value();
    auto appItem = makeLayerItem(appRef, "app");
    appItem.info.base = "not a reference";
    appItem.info.runtime = "also not a reference";

    repo->onListLocalBy = [appItem](const linglong::repo::repoCacheQuery &)
      -> utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>> {
        return std::vector<v1::RepositoryCacheLayersItem>{ appItem };
    };
    repo->onGetModuleList = [](const package::Reference &) {
        return std::vector<std::string>{ "binary" };
    };
    repo->onGetLayerItem =
      [appItem](const package::Reference &,
                std::string) -> utils::error::Result<v1::RepositoryCacheLayersItem> {
        return appItem;
    };

    auto result = pm->pruneUnused();

    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, InitRunContext_WhenDaemonNotInitialized_ReturnsError)
{
    auto result = pm->InitRunContext(QStringLiteral("{}"), QStringLiteral("id1"));

    EXPECT_NE(replyCode(result), 0);
    EXPECT_THAT(replyMessage(result).toStdString(), HasSubstr("daemon mode not initialized"));
}

std::optional<ImportedLayer> importLayer(repo::OSTreeRepo &targetRepo,
                                         const std::filesystem::path &workspace,
                                         const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::optional<std::string> &base,
                                         const std::optional<std::string> &runtime)
{
    const auto layerDir = workspace / (id + "-" + module);
    std::error_code ec;
    std::filesystem::remove_all(layerDir, ec);
    ec.clear();
    std::filesystem::create_directories(layerDir, ec);
    if (ec) {
        ADD_FAILURE() << "failed to create " << layerDir << ": " << ec.message();
        return std::nullopt;
    }

    api::types::v1::PackageInfoV2 info;
    info.arch = std::vector<std::string>{ hostArch() };
    info.base = base.value_or(std::string{});
    info.channel = "stable";
    info.command = std::vector<std::string>{ "echo", id };
    info.id = id;
    info.kind = kind;
    info.packageInfoV2Module = module;
    info.runtime = runtime;
    info.version = version;
    std::ofstream(layerDir / "info.json") << nlohmann::json(info).dump();

    auto imported = targetRepo.importLayerDir(package::LayerDir{ layerDir });
    if (!imported) {
        ADD_FAILURE() << "failed to import " << id << "/" << module << ": "
                      << imported.error().message();
        return std::nullopt;
    }

    auto ref = package::Reference::parse("stable:" + id + "/" + version + "/" + hostArch());
    if (!ref) {
        ADD_FAILURE() << ref.error().message();
        return std::nullopt;
    }

    for (const auto &item : targetRepo.getRefItems(*ref)) {
        if (item.info.packageInfoV2Module == module) {
            return ImportedLayer{ .reference = *ref, .item = item };
        }
    }
    ADD_FAILURE() << "imported module was not registered";
    return std::nullopt;
}

TEST_F(PackageManagerTest, InstallRefActivatesBeforeTheOldReferenceIsUninstalled)
{
    const auto workspace = tempDir->path() / "layer-sources";
    auto oldLayer = importLayer(*repo, workspace, "org.example.app", "1.0.0", "app", "binary");
    auto newLayer = importLayer(*repo, workspace, "org.example.app", "2.0.0", "app", "binary");
    ASSERT_TRUE(oldLayer);
    ASSERT_TRUE(newLayer);

    const auto entries = repoDir / "entries" / "bin" / "apps";
    const auto wrapper = entries / "org.example.app" / "bin" / "org.example.app";

    ON_CALL(*repo, prepareModules(_, _, _, _, _))
      .WillByDefault([this](service::Task &task,
                            const package::Reference &ref,
                            const std::vector<std::string> &modules,
                            const repo::ModuleSources &remote,
                            repo::LayerView *view) {
          return repo->OSTreeRepo::prepareModules(task, ref, modules, remote, view);
      });
    ON_CALL(*repo, activateReference(_, _, _, _))
      .WillByDefault([this](const package::Reference &ref,
                            const std::optional<package::Reference> &old,
                            const repo::LayerView &view,
                            bool publish) {
          return repo->OSTreeRepo::activateReference(ref, old, view, publish);
      });

    service::Task task;
    ASSERT_TRUE(pm->installRef(task, oldLayer->reference, { "binary" }, {}));
    EXPECT_TRUE(std::filesystem::is_regular_file(wrapper));

    ASSERT_TRUE(pm->installRef(task, newLayer->reference, { "binary" }, {}));
    EXPECT_TRUE(std::filesystem::is_regular_file(wrapper));
    EXPECT_FALSE(repo->hasActiveView(oldLayer->reference));
    EXPECT_TRUE(repo->hasActiveView(newLayer->reference));
    EXPECT_FALSE(repo->getRefItems(oldLayer->reference).empty());
    ASSERT_TRUE(pm->uninstallRef(oldLayer->reference));
    EXPECT_TRUE(std::filesystem::is_regular_file(wrapper));
    EXPECT_TRUE(repo->getRefItems(oldLayer->reference).empty());
}

TEST_F(PackageManagerTest, UninstallRef_RemovesWholeViewWithoutPerModuleLookup)
{
    auto main = importLayer(*repo,
                            tempDir->path() / "layer-sources",
                            "org.example",
                            "1.0.0",
                            "app",
                            "binary");
    ASSERT_TRUE(main);
    auto layer = importLayer(*repo,
                             tempDir->path() / "layer-sources",
                             "org.example",
                             "1.0.0",
                             "app",
                             "develop");
    ASSERT_TRUE(layer);
    const auto layerPath = repoDir / "layers" / layer->item.commit;
    ASSERT_TRUE(std::filesystem::exists(layerPath));

    repo->onGetModuleList = [](const package::Reference &) {
        return std::vector<std::string>{ "binary", "develop" };
    };
    bool lookedUpModule = false;
    repo->onGetLayerItem =
      [&lookedUpModule, item = layer->item](
        const package::Reference &,
        std::string module) -> utils::error::Result<v1::RepositoryCacheLayersItem> {
        lookedUpModule = true;
        if (module == "develop") {
            return item;
        }
        LINGLONG_TRACE("getLayerItem");
        return LINGLONG_ERR("missing binary layer");
    };

    auto result = pm->uninstallRef(layer->reference);

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(lookedUpModule);
    EXPECT_FALSE(std::filesystem::exists(layerPath));
    EXPECT_TRUE(repo->getRefItems(layer->reference).empty());
}

namespace {

class ScopedContainerStates
{
public:
    ScopedContainerStates()
    {
        if (!test::isIsolatedRuntime()) {
            failure = test::isolatedRuntimeRequirement();
            return;
        }

        root = std::filesystem::path{ "/run/linglong" };
        dir = root / std::to_string(::getuid());
        std::error_code ec;
        rootExisted = std::filesystem::exists(root, ec);
        if (ec) {
            failure = "failed to inspect " + root.string() + ": " + ec.message();
            return;
        }

        dirExisted = std::filesystem::exists(dir, ec);
        if (ec) {
            failure = "failed to inspect " + dir.string() + ": " + ec.message();
            return;
        }

        std::filesystem::create_directories(dir, ec);
        if (ec) {
            failure = "failed to create " + dir.string() + ": " + ec.message();
            return;
        }
        dirCreated = !dirExisted;
        rootCreated = !rootExisted;

        const auto probe = dir / (".ll-tests-probe-" + std::to_string(::getpid()));
        int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd == -1) {
            failure = "container state directory " + dir.string() + " is not writable";
            return;
        }
        ::close(fd);
        std::filesystem::remove(probe, ec);
    }

    ~ScopedContainerStates()
    {
        std::error_code ec;
        for (const auto &file : files) {
            std::filesystem::remove(file, ec);
        }
        if (dirCreated) {
            std::filesystem::remove(dir, ec);
        }
        if (rootCreated) {
            std::filesystem::remove(root, ec);
        }
    }

    bool write(pid_t pid,
               const std::string &app,
               const std::string &base = "",
               const std::optional<std::string> &runtime = std::nullopt,
               const std::optional<std::vector<std::string>> &extensions = std::nullopt)
    {
        nlohmann::json content{ { "app", app }, { "base", base }, { "containerID", "container" } };
        if (runtime) {
            content["runtime"] = *runtime;
        }
        if (extensions) {
            content["extensions"] = *extensions;
        }

        return writeRaw(pid, content.dump());
    }

    bool writeRaw(pid_t pid, const std::string &content)
    {
        if (!failure.empty()) {
            return false;
        }

        auto file = dir / std::to_string(pid);
        int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd == -1) {
            failure = "failed to create " + file.string() + " without overwriting existing state";
            return false;
        }

        const char *data = content.data();
        size_t remaining = content.size();
        while (remaining > 0) {
            auto written = ::write(fd, data, remaining);
            if (written == -1) {
                failure = "failed to write " + file.string();
                break;
            }
            data += written;
            remaining -= static_cast<size_t>(written);
        }
        ::close(fd);
        if (!failure.empty()) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
            return false;
        }

        files.push_back(file);
        return true;
    }

    [[nodiscard]] bool ok() const noexcept { return failure.empty(); }

    [[nodiscard]] const std::string &error() const noexcept { return failure; }

private:
    std::filesystem::path root;
    std::filesystem::path dir;
    std::vector<std::filesystem::path> files;
    bool rootExisted{ false };
    bool dirExisted{ false };
    bool rootCreated{ false };
    bool dirCreated{ false };
    std::string failure;
};

TEST_F(PackageManagerTest, CopyToStagingCopiesRegularFilesAndCleansStaging)
{
    test::ScopedStagingDir staging;
    if (!staging.ok()) {
        GTEST_SKIP() << staging.error();
    }

    const auto source = tempDir->path() / "package.layer";
    std::ofstream{ source } << "layer payload";
    int fd = ::open(source.c_str(), O_RDONLY | O_CLOEXEC);
    ASSERT_NE(fd, -1);
    auto closeSource = utils::finally::finally([fd] {
        ::close(fd);
    });

    auto staged = pm->copyToStaging(fd);
    ASSERT_TRUE(staged) << staged.error().message();
    EXPECT_EQ(std::filesystem::path(staged->parent_path()).filename(), "staging");
    std::ifstream stagedInput{ *staged };
    std::string payload;
    std::getline(stagedInput, payload);
    EXPECT_EQ(payload, "layer payload");

    auto cleaned = pm->cleanStaging();
    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_FALSE(std::filesystem::exists(*staged)) << "staged file must be deleted";
    EXPECT_FALSE(std::filesystem::exists(staging.stagingPath()))
      << "staging directory must be deleted";
}

TEST_F(PackageManagerTest, CopyToStagingRejectsInvalidAndNonRegularDescriptors)
{
    test::ScopedStagingDir staging;
    if (!staging.ok()) {
        GTEST_SKIP() << staging.error();
    }

    auto invalid = pm->copyToStaging(-1);
    EXPECT_FALSE(invalid.has_value());
    EXPECT_THAT(invalid.error().message(), HasSubstr("failed to stat source file"));

    std::array<int, 2> pipeFds{ -1, -1 };
    ASSERT_EQ(::pipe2(pipeFds.data(), O_CLOEXEC), 0);
    auto closePipes = utils::finally::finally([pipeFds] {
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
    });

    auto nonRegular = pm->copyToStaging(pipeFds[0]);
    EXPECT_FALSE(nonRegular.has_value());
    EXPECT_THAT(nonRegular.error().message(), HasSubstr("not a regular file"));
}

TEST_F(PackageManagerTest, ExecutePostInstallHooksReportsMissingMergedModuleDir)
{
    repo->onGetMergedModuleDir = [](const package::Reference &, auto *, auto *) {
        LINGLONG_TRACE("getMergedModuleDir");
        return LINGLONG_ERR("merged module dir not found");
    };

    auto result = pm->executePostInstallHooks(makeRef());

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), HasSubstr("merged module dir not found"));
}

TEST_F(PackageManagerTest, ExecutePostInstallHooksIgnoresMissingHookDirectory)
{
    if (std::filesystem::exists("/etc/linglong/config.d")) {
        GTEST_SKIP() << "hook directory exists in this environment";
    }

    const auto merged = tempDir->path() / "merged";
    std::filesystem::create_directories(merged);
    repo->onGetMergedModuleDir = [merged](const package::Reference &, auto *, auto *) {
        return package::LayerDir{ merged };
    };

    auto result = pm->executePostInstallHooks(makeRef());

    EXPECT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, ExecuteInstallHooksIgnoresMissingHookDirectory)
{
    if (std::filesystem::exists("/etc/linglong/config.d")) {
        GTEST_SKIP() << "hook directory exists in this environment";
    }

    auto result = pm->executeInstallHooks(tempDir->path() / "package.uab");

    EXPECT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, ExecutePostUninstallHooksIgnoresMissingHookDirectory)
{
    if (std::filesystem::exists("/etc/linglong/config.d")) {
        GTEST_SKIP() << "hook directory exists in this environment";
    }

    auto result = pm->executePostUninstallHooks(makeRef());

    EXPECT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, InstallRefFindsTheActiveApplicationVersionToReplaceAcrossChannels)
{
    const auto oldRef = makeRef("1.0.0");
    const auto newRef = package::Reference::parse("testing:org.example/2.0.0/x86_64").value();
    repo->onListLocalBy = [oldRef](const auto &query) {
        EXPECT_EQ(query.id, oldRef.id);
        EXPECT_FALSE(query.channel);
        EXPECT_EQ(query.architecture, oldRef.arch.toString());
        EXPECT_EQ(query.deleted, false);
        EXPECT_EQ(query.state, repo::LayerState::Ready);
        return utils::error::Result<std::vector<repo::LayerItem>>{ std::vector<repo::LayerItem>{
          makeLayerItem(oldRef, "app") } };
    };
    repo->onHasActiveView = [oldRef](const auto &ref) {
        EXPECT_EQ(ref, oldRef);
        return true;
    };
    EXPECT_CALL(*repo, prepareModules(_, newRef, ElementsAre("binary"), _, _))
      .WillOnce(
        testing::DoAll(testing::SetArgPointee<4>(repo::LayerView{ makeLayerItem(newRef, "app") }),
                       Return(ok())));
    EXPECT_CALL(*repo, activateReference(newRef, testing::Optional(oldRef), _, _))
      .WillOnce(Return(ok()));

    service::Task task;
    auto result = pm->installRef(task, newRef, { "binary" }, {});
    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(PackageManagerTest, ActivateRefDoesNotReplaceAReadyOnlyApplication)
{
    const auto previous = makeRef("1.0.0");
    const auto target = makeRef("2.0.0");
    repo->onListLocalBy = [previous](const auto &) {
        return utils::error::Result<std::vector<repo::LayerItem>>{ std::vector<repo::LayerItem>{
          makeLayerItem(previous, "app") } };
    };
    repo->onHasActiveView = [](const auto &) {
        return false;
    };
    EXPECT_CALL(*repo, activateReference(target, testing::Eq(std::nullopt), _, true))
      .WillOnce(Return(ok()));

    EXPECT_TRUE(pm->activateRef(target, { makeLayerItem(target, "app") }));
}

TEST_F(PackageManagerTest, ActivateRefDoesNotReplaceTheTargetItself)
{
    const auto target = makeRef();
    repo->onListLocalBy = [target](const auto &) {
        return utils::error::Result<std::vector<repo::LayerItem>>{ std::vector<repo::LayerItem>{
          makeLayerItem(target, "app") } };
    };
    repo->onHasActiveView = [](const auto &) {
        ADD_FAILURE() << "the target itself cannot be a replaced reference";
        return true;
    };
    EXPECT_CALL(*repo, activateReference(target, testing::Eq(std::nullopt), _, true))
      .WillOnce(Return(ok()));

    EXPECT_TRUE(pm->activateRef(target, { makeLayerItem(target, "app") }));
}

TEST_F(PackageManagerTest, ActivateRefDoesNotReplaceOtherNonAppVersions)
{
    repo->onListLocalBy = [](const auto &) {
        ADD_FAILURE() << "non-App activation must not select another version";
        return utils::error::Result<std::vector<repo::LayerItem>>{};
    };
    for (const auto *kind : { "base", "runtime", "extension" }) {
        SCOPED_TRACE(kind);
        const auto target = makeRef();
        EXPECT_CALL(*repo, activateReference(target, testing::Eq(std::nullopt), _, true))
          .WillOnce(Return(ok()));
        EXPECT_TRUE(pm->activateRef(target, { makeLayerItem(target, kind) }));
    }
}

TEST_F(PackageManagerTest, ActivateRefDoesNotPublishWhenVersionLookupFails)
{
    LINGLONG_TRACE("activation requires known Active ownership");
    repo->onListLocalBy = [](const auto &) -> utils::error::Result<std::vector<repo::LayerItem>> {
        LINGLONG_TRACE("find Active application version");
        return LINGLONG_ERR("version lookup failed");
    };
    EXPECT_CALL(*repo, activateReference(_, _, _, _)).Times(0);

    auto result = pm->activateRef(makeRef(), { makeLayerItem(makeRef(), "app") });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), HasSubstr("version lookup failed"));
}

TEST_F(PackageManagerTest, ActivateRefRequiresAPrimaryModule)
{
    EXPECT_CALL(*repo, activateReference(_, _, _, _)).Times(0);
    EXPECT_FALSE(pm->activateRef(makeRef(), {}));

    auto extra = makeLayerItem(makeRef(), "app");
    extra.info.packageInfoV2Module = "develop";
    EXPECT_FALSE(pm->activateRef(makeRef(), { extra }));
}

TEST_F(PackageManagerTest, UninstallRefWhenIdleRemovesInstalledModules)
{
    const auto workspace = tempDir->path() / "sources";
    auto main = importLayer(*repo, workspace, "org.example.idle", "1.0.0", "app", "binary");
    ASSERT_TRUE(main);
    ASSERT_TRUE(importLayer(*repo, workspace, main->reference.id, "1.0.0", "app", "develop"));

    auto result = pm->uninstallRef(main->reference);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(*result);
    EXPECT_TRUE(repo->getRefItems(main->reference).empty());
}

TEST_F(PackageManagerTest, UninstallRefPropagatesRemovalFailure)
{
    auto main = importLayer(*repo,
                            tempDir->path() / "sources",
                            "org.example.failure",
                            "1.0.0",
                            "app",
                            "binary");
    ASSERT_TRUE(main);
    std::filesystem::rename(repoDir / "states.json", repoDir / "states-saved.json");
    ASSERT_TRUE(std::filesystem::create_directory(repoDir / "states.json"));

    auto result = pm->uninstallRef(main->reference);
    EXPECT_FALSE(result);
    EXPECT_TRUE(std::filesystem::exists(repoDir / "layers" / main->item.commit));
}

TEST_F(PackageManagerTest, InitRunContextRejectsMalformedJson)
{
    auto result = pm->initRunContext("not-a-json", "container-id");

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), HasSubstr("failed to parse run context config"));
}

TEST_F(PackageManagerTest, InitRunContextRejectsUnresolvableConfig)
{
    auto result =
      pm->initRunContext(R"({"id":"org.example.App","containerID":"other"})", "container-id");

    ASSERT_FALSE(result);
    EXPECT_FALSE(result.error().message().empty());
}

} // namespace

} // namespace

TEST_F(PackageManagerTest, UninstallRefMarksDeletedWhenApplicationIsRunning)
{
    auto main =
      importLayer(*repo, tempDir->path() / "sources", "org.example.busy", "1.0.0", "app", "binary");
    ASSERT_TRUE(main);
    static_cast<TestPackageManager *>(pm)->containers = { { .app = main->reference.toString() } };

    auto result = pm->uninstallRef(main->reference);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_FALSE(*result);
    auto retained = repo->getRefItems(main->reference);
    ASSERT_EQ(retained.size(), 1);
    EXPECT_TRUE(retained.front().deleted.value_or(false));
    EXPECT_TRUE(std::filesystem::exists(repoDir / "layers" / main->item.commit));
}

TEST_F(PackageManagerTest, UninstallRefRemovesWhenApplicationIsIdle)
{
    auto main =
      importLayer(*repo, tempDir->path() / "sources", "org.example.idle", "1.0.0", "app", "binary");
    ASSERT_TRUE(main);
    auto result = pm->uninstallRef(main->reference);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(*result);
    EXPECT_TRUE(repo->getRefItems(main->reference).empty());
}
