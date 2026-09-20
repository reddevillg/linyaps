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
#include "linglong/common/serialize/json.h"
#include "linglong/package/architecture.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/layer_packager.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/finally/finally.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusUnixFileDescriptor>
#include <QVariantMap>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

namespace {

using namespace linglong;
namespace v1 = api::types::v1;

constexpr const char *kServiceName = "org.deepin.linglong.PackageManagerCommandTest";
constexpr const char *kObjectPath = "/org/deepin/linglong/PackageManager1";
constexpr const char *kInterfaceName = "org.deepin.linglong.PackageManager1";

v1::RepoConfigV2 makeConfig()
{
    return v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { v1::Repo{ .name = "stable", .priority = 0, .url = "https://example.com/repo" } },
        .version = 2,
    };
}

v1::RepositoryCacheLayersItem makeLayerItem(const std::string &version,
                                            const std::string &kind,
                                            const std::string &module)
{
    return v1::RepositoryCacheLayersItem{
        .commit = "commit-" + version,
        .deleted = std::nullopt,
        .info =
          v1::PackageInfoV2{
            .arch = std::vector<std::string>{ "x86_64" },
            .channel = "main",
            .id = "org.example.App",
            .kind = kind,
            .packageInfoV2Module = module,
            .version = version,
          },
        .repo = "stable",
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

class TaskResultReceiver : public QObject
{
    Q_OBJECT

public:
    QVariantMap result;
    bool finished{ false };

public Q_SLOTS:

    void onTaskFinished(const QVariantMap &payload)
    {
        result = payload;
        finished = true;
    }
};

class PrivateBus
{
public:
    bool start()
    {
        auto *pipe = ::popen("dbus-daemon --session --fork --print-address=1 --print-pid=1", "r");
        if (pipe == nullptr) {
            return false;
        }

        char addressBuf[1024] = {};
        char pidText[64] = {};
        const bool readAddress = std::fgets(addressBuf, sizeof(addressBuf), pipe) != nullptr;
        const bool readPid = std::fgets(pidText, sizeof(pidText), pipe) != nullptr;
        ::pclose(pipe);

        if (!readAddress || !readPid) {
            return false;
        }

        std::string addr{ addressBuf };
        while (!addr.empty() && (addr.back() == '\n' || addr.back() == '\r')) {
            addr.pop_back();
        }
        if (addr.empty()) {
            return false;
        }

        pid = static_cast<pid_t>(std::strtol(pidText, nullptr, 10));
        if (pid <= 0) {
            return false;
        }

        address = addr;
        return true;
    }

    void stop()
    {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int status = 0;
            ::waitpid(pid, &status, 0);
            pid = -1;
        }
    }

    ~PrivateBus() { stop(); }

    const std::string &busAddress() const { return address; }

private:
    pid_t pid{ -1 };
    std::string address;
};

struct SharedBus
{
    PrivateBus daemon;
    bool ready{ false };

    SharedBus() { ready = daemon.start(); }
};

SharedBus &sharedBus()
{
    static SharedBus shared;
    return shared;
}

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path, v1::RepoConfigV2 config)
        : repo::OSTreeRepo(path)
        , initialConfig(std::move(config))
    {
    }

    bool initialize() { return this->createNew(initialConfig).has_value(); }

    v1::RepoConfigV2 initialConfig;

    std::function<utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>(
      const repo::repoCacheQuery &)>
      onListLocalBy;
    std::function<utils::error::Result<std::vector<v1::PackageInfoV2>>(std::string,
                                                                       const v1::Repo &)>
      onSearchRemote;

    void useRealQueries()
    {
        onListLocalBy = [this](const repo::repoCacheQuery &query) {
            return repo::OSTreeRepo::listLocalBy(query);
        };
    }

    utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>
    listLocalBy(const repo::repoCacheQuery &query, bool = false) const noexcept override
    {
        LINGLONG_TRACE("listLocalBy");
        if (onListLocalBy) {
            return onListLocalBy(query);
        }
        return LINGLONG_ERR("not mocked");
    }

    utils::error::Result<std::vector<v1::PackageInfoV2>>
    searchRemote(std::string id, const v1::Repo &repo) const noexcept override
    {
        LINGLONG_TRACE("searchRemote");
        if (onSearchRemote) {
            return onSearchRemote(id, repo);
        }
        return std::vector<v1::PackageInfoV2>{};
    }
};

class TestPackageManager : public service::PackageManager
{
public:
    TestPackageManager(std::unique_ptr<repo::OSTreeRepo> repository, std::filesystem::path lockPath)
        : PackageManager(std::move(repository), nullptr, nullptr)
        , lockPath(std::move(lockPath))
    {
    }

protected:
    utils::error::Result<LockedRunningContainers> lockRunningContainers() noexcept override
    {
        LINGLONG_TRACE("lock isolated command-test containers");
        auto lock = utils::filelock::FileLock::create(lockPath, utils::filelock::LockType::Write);
        if (!lock) {
            return LINGLONG_ERR(lock);
        }
        auto locked = lock->lock(utils::filelock::LockType::Write);
        if (!locked) {
            return LINGLONG_ERR(locked);
        }
        return LockedRunningContainers{ std::move(*lock), {} };
    }

private:
    std::filesystem::path lockPath;
};

std::string hostArch()
{
    return package::Architecture::currentCPUArchitecture().toString();
}

v1::PackageInfoV2 makePackageInfo(const std::string &id,
                                  const std::string &version,
                                  const std::string &kind,
                                  const std::string &module,
                                  const std::string &arch = hostArch())
{
    return v1::PackageInfoV2{
        .arch = std::vector<std::string>{ arch },
        .channel = "main",
        .id = id,
        .kind = kind,
        .packageInfoV2Module = module,
        .version = version,
    };
}

QVariantMap makeCommonOptions(bool force = false, bool skipInteraction = false)
{
    QVariantMap options;
    options.insert("force", force);
    options.insert("skipInteraction", skipInteraction);
    return options;
}

struct PackedLayer
{
    std::filesystem::path dir;
    std::filesystem::path file;
};

std::optional<PackedLayer> packLayer(const std::filesystem::path &root,
                                     const std::string &name,
                                     const v1::PackageInfoV2 &info)
{
    const auto dir = root / ("layer-" + name);
    std::error_code ec;
    std::filesystem::create_directories(dir / "files", ec);
    if (ec) {
        ADD_FAILURE() << "failed to create layer directory: " << ec.message();
        return std::nullopt;
    }
    std::ofstream(dir / "files" / "payload") << "payload";
    std::ofstream(dir / "info.json") << nlohmann::json(info).dump();

    const auto file = root / (name + ".layer");
    package::LayerPackager packager;
    auto packed = packager.pack(package::LayerDir(dir), QString::fromStdString(file.string()));
    if (!packed) {
        ADD_FAILURE() << "failed to pack layer: " << packed.error().message();
        return std::nullopt;
    }
    return PackedLayer{ dir, file };
}

class PackageManagerCommandTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto &shared = sharedBus();
        if (!shared.ready) {
            GTEST_SKIP() << "a private dbus-daemon is required for package manager command tests";
        }

        if (QCoreApplication::instance() == nullptr) {
            static int argc = 0;
            application = std::make_unique<QCoreApplication>(argc, nullptr);
        }

        connectionName = QString("linglong-test-%1").arg(instanceCounter++);
        connection =
          QDBusConnection::connectToBus(QString::fromStdString(shared.daemon.busAddress()),
                                        connectionName);
        if (!connection.isConnected()) {
            GTEST_SKIP() << "failed to connect to the private session bus";
        }
        clientConnection =
          QDBusConnection::connectToBus(QString::fromStdString(shared.daemon.busAddress()),
                                        connectionName + "-client");
        ASSERT_TRUE(clientConnection.isConnected());
        serviceName = QString("%1.T%2").arg(kServiceName).arg(instanceCounter++);

        tempDir = std::make_unique<TempDir>();
        repoDir = tempDir->path() / "repo";
        std::filesystem::create_directories(repoDir);

        config = makeConfig();
        repoOwner = std::make_unique<MockRepo>(repoDir, config);
        ASSERT_TRUE(repoOwner->initialize());
        repo = repoOwner.get();

        pmOwner = std::make_unique<TestPackageManager>(std::move(repoOwner),
                                                       tempDir->path() / "running.lock");
        pm = pmOwner.get();
        pm->initDaemonMode(peerMode());
        adaptor = new linglong::adaptors::package_manger::PackageManager1(pm);

        if (!connection.registerService(serviceName)) {
            ADD_FAILURE() << "registerService failed for " << serviceName.toStdString() << ": "
                          << connection.lastError().name().toStdString() << " "
                          << connection.lastError().message().toStdString();
        }
        ASSERT_TRUE(connection.registerObject(kObjectPath, pm));
    }

    void TearDown() override
    {
        if (connection.isConnected()) {
            connection.unregisterObject(kObjectPath);
            connection.unregisterService(serviceName);
        }
        pmOwner.reset();
        adaptor = nullptr;
        repo = nullptr;
        repoOwner.reset();
        tempDir.reset();
        QDBusConnection::disconnectFromBus(connectionName + "-client");
        clientConnection = QDBusConnection(QString());
        QDBusConnection::disconnectFromBus(connectionName);
        connection = QDBusConnection(QString());
        // Qt only supports one QCoreApplication per process; keep it alive.
        application.release();
    }

    virtual bool peerMode() const { return true; }

    QDBusMessage callRawCommand(const QString &method, const QVariantList &arguments)
    {
        auto message =
          QDBusMessage::createMethodCall(serviceName, kObjectPath, kInterfaceName, method);
        message.setArguments(arguments);
        auto pending = clientConnection.asyncCall(message, 5000);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!pending.isFinished() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        if (!pending.isFinished()) {
            ADD_FAILURE() << method.toStdString() << " did not reply";
        }
        return pending.reply();
    }

    QVariantMap runCommandTask(const QString &method, const QVariantMap &params)
    {
        auto queued = callCommand(method, params);
        if (replyCode(queued) != 0) {
            ADD_FAILURE() << "command was not queued";
            return queued;
        }
        TaskResultReceiver receiver;
        if (!startTaskAndWait(queued.value("taskObjectPath").toString(), receiver)) {
            ADD_FAILURE() << "queued task did not finish";
        }
        return receiver.result;
    }

    QVariantMap callCommand(const QString &method, const QVariantMap &params)
    {
        QDBusInterface iface(serviceName, kObjectPath, kInterfaceName, connection);
        auto reply = iface.call(method, params);
        if (reply.type() == QDBusMessage::ErrorMessage) {
            ADD_FAILURE() << method.toStdString()
                          << " failed: " << reply.errorMessage().toStdString();
            return {};
        }
        const auto argument = reply.arguments().value(0);
        if (argument.canConvert<QDBusArgument>()) {
            return qdbus_cast<QVariantMap>(argument.value<QDBusArgument>());
        }
        return argument.toMap();
    }

    QVariantMap callCommandWithoutArguments(const QString &method)
    {
        QDBusInterface iface(serviceName, kObjectPath, kInterfaceName, connection);
        auto reply = iface.call(method);
        if (reply.type() == QDBusMessage::ErrorMessage) {
            ADD_FAILURE() << method.toStdString()
                          << " failed: " << reply.errorMessage().toStdString();
            return {};
        }
        const auto argument = reply.arguments().value(0);
        if (argument.canConvert<QDBusArgument>()) {
            return qdbus_cast<QVariantMap>(argument.value<QDBusArgument>());
        }
        return argument.toMap();
    }

    QVariantMap callInstallFromFile(const QDBusUnixFileDescriptor &fd,
                                    const QString &fileType,
                                    const QVariantMap &options)
    {
        QDBusInterface iface(serviceName, kObjectPath, kInterfaceName, connection);
        auto reply = iface.call("InstallFromFile", QVariant::fromValue(fd), fileType, options);
        if (reply.type() == QDBusMessage::ErrorMessage) {
            ADD_FAILURE() << "InstallFromFile failed: " << reply.errorMessage().toStdString();
            return {};
        }
        const auto argument = reply.arguments().value(0);
        if (argument.canConvert<QDBusArgument>()) {
            return qdbus_cast<QVariantMap>(argument.value<QDBusArgument>());
        }
        return argument.toMap();
    }

    static bool waitFor(const std::atomic_bool &flag,
                        std::chrono::milliseconds timeout = std::chrono::seconds(5))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return flag.load();
    }

    bool startTaskAndWait(const QString &taskPath, TaskResultReceiver &receiver)
    {
        if (!connection.connect(serviceName,
                                taskPath,
                                "org.deepin.linglong.Task1",
                                "TaskFinished",
                                &receiver,
                                SLOT(onTaskFinished(QVariantMap)))) {
            return false;
        }

        QDBusInterface taskIface(serviceName, taskPath, "org.deepin.linglong.Task1", connection);
        if (!taskIface.isValid()) {
            return false;
        }
        if (taskIface.call("Start").type() == QDBusMessage::ErrorMessage) {
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!receiver.finished && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return receiver.finished;
    }

    static std::atomic<int> instanceCounter;
    std::unique_ptr<QCoreApplication> application;
    QString connectionName;
    QString serviceName;
    QDBusConnection connection{ QString() };
    QDBusConnection clientConnection{ QString() };
    std::unique_ptr<TempDir> tempDir;
    std::filesystem::path repoDir;
    v1::RepoConfigV2 config;
    std::unique_ptr<MockRepo> repoOwner;
    MockRepo *repo{ nullptr };
    std::unique_ptr<service::PackageManager> pmOwner;
    linglong::adaptors::package_manger::PackageManager1 *adaptor{ nullptr };
    service::PackageManager *pm{ nullptr };
};

std::atomic<int> PackageManagerCommandTest::instanceCounter{ 0 };

TEST_F(PackageManagerCommandTest, InstallInvalidParametersReturnsInstallFailed)
{
    auto result = callCommand("Install", {});
    EXPECT_EQ(replyCode(result), static_cast<long long>(utils::error::ErrorCode::AppInstallFailed));
    EXPECT_FALSE(replyMessage(result).isEmpty());
}

TEST_F(PackageManagerCommandTest, InstallUnknownRepoAliasReturnsInstallFailed)
{
    auto params = v1::PackageManager1InstallParameters{
        .options =
          v1::CommonOptions{ .force = false, .noAutoPrune = false, .skipInteraction = true },
        .package =
          v1::PackageManager1InstallParametersPacakge{
            .channel = "main",
            .id = "org.example.App",
            .version = "1.0.0",
          },
        .repo = "missing",
    };

    auto result = runCommandTask("Install", common::serialize::toQVariantMap(params));
    EXPECT_NE(replyCode(result), 0LL);
    EXPECT_THAT(replyMessage(result).toStdString(), ::testing::HasSubstr("no repo found"));
}

TEST_F(PackageManagerCommandTest, InstallRejectsMalformedParameters)
{
    auto result = callCommand("Install",
                              QVariantMap{ { "package", QString("not-a-package") },
                                           { "options", QString("not-options") } });
    EXPECT_EQ(replyCode(result), static_cast<long long>(utils::error::ErrorCode::AppInstallFailed));
}

TEST_F(PackageManagerCommandTest, UninstallInvalidParametersReturnsUninstallFailed)
{
    auto result = callCommand("Uninstall", {});
    EXPECT_EQ(replyCode(result),
              static_cast<long long>(utils::error::ErrorCode::AppUninstallFailed));
}

TEST_F(PackageManagerCommandTest, UninstallReportsLocalQueryFailure)
{
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>(
          tl::make_unexpected(utils::error::Error::Err(__FILE__, __LINE__, "", "query failed")));
    };

    auto params = v1::PackageManager1UninstallParameters{
        .options =
          v1::CommonOptions{ .force = false, .noAutoPrune = false, .skipInteraction = true },
        .package = v1::PackageManager1Package{ .channel = "main",
                                               .id = "org.example.App",
                                               .packageManager1PackageModule = "binary",
                                               .version = "1.0.0" },
    };

    auto result = runCommandTask("Uninstall", common::serialize::toQVariantMap(params));
    EXPECT_NE(replyCode(result), 0LL);
    EXPECT_THAT(replyMessage(result).toStdString(), ::testing::HasSubstr("query failed"));
}

TEST_F(PackageManagerCommandTest, UninstallReportsMissingPackage)
{
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return std::vector<v1::RepositoryCacheLayersItem>{};
    };

    auto params = v1::PackageManager1UninstallParameters{
        .options =
          v1::CommonOptions{ .force = false, .noAutoPrune = false, .skipInteraction = true },
        .package = v1::PackageManager1Package{ .channel = "main",
                                               .id = "org.example.App",
                                               .packageManager1PackageModule = "binary",
                                               .version = "1.0.0" },
    };

    auto result = runCommandTask("Uninstall", common::serialize::toQVariantMap(params));
    EXPECT_EQ(replyCode(result),
              static_cast<long long>(utils::error::ErrorCode::AppUninstallNotFoundFromLocal));
}

TEST_F(PackageManagerCommandTest, UninstallRefusesBaseAndRuntimeWithoutForce)
{
    for (const auto &kind : { std::string("base"), std::string("runtime") }) {
        SCOPED_TRACE(kind);
        repo->onListLocalBy = [kind](const repo::repoCacheQuery &) {
            return std::vector<v1::RepositoryCacheLayersItem>{
                makeLayerItem("1.0.0", kind, "binary")
            };
        };

        auto params = v1::PackageManager1UninstallParameters{
            .options =
              v1::CommonOptions{ .force = false, .noAutoPrune = false, .skipInteraction = true },
            .package = v1::PackageManager1Package{ .channel = "main",
                                                   .id = "org.example.App",
                                                   .packageManager1PackageModule = "binary",
                                                   .version = "1.0.0" },
        };

        auto result = runCommandTask("Uninstall", common::serialize::toQVariantMap(params));
        EXPECT_EQ(replyCode(result),
                  static_cast<long long>(utils::error::ErrorCode::AppUninstallBaseOrRuntime));
    }
}

TEST_F(PackageManagerCommandTest, UninstallReportsMultipleInstalledVersions)
{
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return std::vector<v1::RepositoryCacheLayersItem>{
            makeLayerItem("1.0.0", "app", "binary"),
            makeLayerItem("2.0.0", "app", "binary"),
        };
    };

    auto params = v1::PackageManager1UninstallParameters{
        .options =
          v1::CommonOptions{ .force = false, .noAutoPrune = false, .skipInteraction = true },
        .package = v1::PackageManager1Package{ .channel = "main",
                                               .id = "org.example.App",
                                               .packageManager1PackageModule = "binary",
                                               .version = "1.0.0" },
    };

    auto result = runCommandTask("Uninstall", common::serialize::toQVariantMap(params));
    EXPECT_EQ(replyCode(result),
              static_cast<long long>(utils::error::ErrorCode::AppUninstallMultipleVersions));
    const auto message = replyMessage(result).toStdString();
    EXPECT_THAT(message, ::testing::HasSubstr("1.0.0"));
    EXPECT_THAT(message, ::testing::HasSubstr("2.0.0"));
}

TEST_F(PackageManagerCommandTest, UpdateInvalidParametersReturnsUpgradeFailed)
{
    auto result = callCommand("Update", {});
    EXPECT_EQ(replyCode(result), static_cast<long long>(utils::error::ErrorCode::AppUpgradeFailed));
}

TEST_F(PackageManagerCommandTest, SearchInvalidParametersReturnsError)
{
    auto result = callCommand("Search", {});
    EXPECT_NE(replyCode(result), 0LL);
}

TEST_F(PackageManagerCommandTest, SearchQueuesTaskAndQueriesConfiguredRepo)
{
    std::atomic_bool searched{ false };
    repo->onSearchRemote = [&searched](std::string id, const v1::Repo &) {
        EXPECT_EQ(id, "org.example.App");
        searched = true;
        return std::vector<v1::PackageInfoV2>{};
    };

    auto result = callCommand(
      "Search",
      common::serialize::toQVariantMap(
        v1::PackageManager1SearchParameters{ .id = "org.example.App", .repos = { "stable" } }));

    EXPECT_EQ(replyCode(result), 0LL);
    EXPECT_THAT(result.value("message").toString().toStdString(),
                ::testing::HasSubstr("org.example.App"));
    EXPECT_TRUE(waitFor(searched));
}

TEST_F(PackageManagerCommandTest, InitRunContextRejectsMalformedConfig)
{
    auto result = pm->initRunContext("not-a-json", "container-id");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(),
                ::testing::HasSubstr("failed to parse run context config"));
}

TEST_F(PackageManagerCommandTest, InitRunContextRejectsMismatchedContainerId)
{
    auto result = pm->initRunContext(R"({"id":"org.example.App"})", "container-id");
    ASSERT_FALSE(result);
    EXPECT_FALSE(result.error().message().empty());
}

TEST_F(PackageManagerCommandTest, InstallFromFileRejectsUnsupportedFileType)
{
    int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_NE(fd, -1);
    auto closeFd = utils::finally::finally([fd] {
        ::close(fd);
    });

    QVariantMap options;
    options.insert("force", false);
    options.insert("skipInteraction", false);
    auto result = callInstallFromFile(QDBusUnixFileDescriptor{ fd }, "bogus", options);

    EXPECT_EQ(replyCode(result),
              static_cast<long long>(utils::error::ErrorCode::AppInstallUnsupportedFileFormat));
    EXPECT_THAT(replyMessage(result).toStdString(),
                ::testing::HasSubstr("bogus is unsupported fileType"));
}

TEST_F(PackageManagerCommandTest, InstallFromFileRejectsMalformedOptions)
{
    int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_NE(fd, -1);
    auto closeFd = utils::finally::finally([fd] {
        ::close(fd);
    });

    QVariantMap options;
    options.insert("force", QVariantMap{});
    auto result = callInstallFromFile(QDBusUnixFileDescriptor{ fd }, "uab", options);

    EXPECT_NE(replyCode(result), 0LL);
}

TEST_F(PackageManagerCommandTest, InstallFromFileRejectsBrokenLayerPayload)
{
    const auto payload = tempDir->path() / "broken.layer";
    std::ofstream{ payload } << "this is not an erofs layer";
    int fd = ::open(payload.c_str(), O_RDONLY | O_CLOEXEC);
    ASSERT_NE(fd, -1);
    auto closeFd = utils::finally::finally([fd] {
        ::close(fd);
    });

    auto result = callInstallFromFile(QDBusUnixFileDescriptor{ fd }, "layer", makeCommonOptions());

    EXPECT_NE(replyCode(result), 0LL);
}

TEST_F(PackageManagerCommandTest, InstallFromFileRejectsValidLayerAsUnsupported)
{
    auto layer = packLayer(tempDir->path(),
                           "valid",
                           makePackageInfo("org.example.Layer", "1.0.0.0", "app", "binary"));
    ASSERT_TRUE(layer);

    int fd = ::open(layer->file.c_str(), O_RDONLY | O_CLOEXEC);
    ASSERT_NE(fd, -1);
    auto closeFd = utils::finally::finally([fd] {
        ::close(fd);
    });

    auto result = callInstallFromFile(QDBusUnixFileDescriptor{ fd }, "layer", makeCommonOptions());
    EXPECT_EQ(replyCode(result),
              static_cast<long long>(utils::error::ErrorCode::AppInstallUnsupportedFileFormat));
    EXPECT_THAT(replyMessage(result).toStdString(),
                ::testing::HasSubstr("layer is unsupported fileType"));
}

TEST_F(PackageManagerCommandTest, SetConfigurationUpdatesRepoConfiguration)
{
    auto updated = config;
    updated.repos.front().url = "https://example.com/updated-repo";
    updated.repos.front().priority = 10;

    auto reply = callRawCommand("SetConfiguration", { common::serialize::toQVariantMap(updated) });
    ASSERT_EQ(reply.type(), QDBusMessage::ReplyMessage) << reply.errorMessage().toStdString();

    const auto current = pm->getConfiguration();
    EXPECT_EQ(current.value("defaultRepo").toString(), QStringLiteral("stable"));
    const auto repos = current.value("repos").toList();
    ASSERT_EQ(repos.size(), 1);
    EXPECT_EQ(repos.front().toMap().value("url").toString(),
              QStringLiteral("https://example.com/updated-repo"));
    EXPECT_EQ(repos.front().toMap().value("priority").toInt(), 10);
}

TEST_F(PackageManagerCommandTest, SetConfigurationIgnoresUnchangedConfiguration)
{
    auto reply = callRawCommand("SetConfiguration", { common::serialize::toQVariantMap(config) });
    EXPECT_EQ(reply.type(), QDBusMessage::ReplyMessage);
    EXPECT_EQ(pm->getConfiguration().value("defaultRepo").toString(), QStringLiteral("stable"));
}

} // namespace

TEST_F(PackageManagerCommandTest, SetConfigurationRejectsMissingDefaultRepo)
{
    v1::RepoConfigV2 badConfig{
        .defaultRepo = "ghost",
        .repos = { v1::Repo{ .name = "stable", .priority = 0, .url = "https://example.com/repo" } },
        .version = 2,
    };

    auto reply =
      callRawCommand("SetConfiguration", { common::serialize::toQVariantMap(badConfig) });

    EXPECT_EQ(reply.type(), QDBusMessage::ErrorMessage);
    EXPECT_EQ(pm->getConfiguration().value("defaultRepo").toString(), QStringLiteral("stable"));
}

TEST_F(PackageManagerCommandTest, SetConfigurationRejectsMalformedParameters)
{
    QVariantMap malformed;
    malformed.insert("version", QStringLiteral("not-a-number"));

    auto reply = callRawCommand("SetConfiguration", { malformed });

    EXPECT_EQ(reply.type(), QDBusMessage::ErrorMessage);
    EXPECT_EQ(pm->getConfiguration().value("defaultRepo").toString(), QStringLiteral("stable"));
}

TEST_F(PackageManagerCommandTest, UninstallQueuesInstalledAppForRemoval)
{
    test::ScopedRepoLockFile lockFile;
    if (!lockFile.ok()) {
        GTEST_SKIP() << lockFile.error();
    }
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return std::vector<v1::RepositoryCacheLayersItem>{
            makeLayerItem("1.0.0", "app", "binary")
        };
    };

    auto params = v1::PackageManager1UninstallParameters{
        .options = v1::CommonOptions{ .force = true, .noAutoPrune = true, .skipInteraction = true },
        .package = v1::PackageManager1Package{ .channel = "main",
                                               .id = "org.example.App",
                                               .packageManager1PackageModule = "binary",
                                               .version = "1.0.0" },
    };

    auto result = callCommand("Uninstall", common::serialize::toQVariantMap(params));
    EXPECT_EQ(replyCode(result), 0LL);
    EXPECT_THAT(replyMessage(result).toStdString(), ::testing::HasSubstr("queued for uninstall"));
}

TEST_F(PackageManagerCommandTest, SearchSkipsUnknownRepository)
{
    auto result = callCommand(
      "Search",
      common::serialize::toQVariantMap(
        v1::PackageManager1SearchParameters{ .id = "org.example.App", .repos = { "ghost" } }));

    EXPECT_EQ(replyCode(result), 0LL);
    EXPECT_THAT(replyMessage(result).toStdString(), ::testing::HasSubstr("waiting to be searched"));
}

TEST_F(PackageManagerCommandTest, PruneCompletesAndReturnsEmptyPackageList)
{
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return std::vector<v1::RepositoryCacheLayersItem>{};
    };

    auto result = callCommandWithoutArguments("Prune");
    ASSERT_EQ(replyCode(result), 0LL);
    const auto taskPath = result.value("taskObjectPath").toString();
    ASSERT_FALSE(taskPath.isEmpty());

    TaskResultReceiver receiver;
    ASSERT_TRUE(connection.connect(serviceName,
                                   taskPath,
                                   "org.deepin.linglong.Task1",
                                   "TaskFinished",
                                   &receiver,
                                   SLOT(onTaskFinished(QVariantMap))));

    QDBusInterface taskIface(serviceName, taskPath, "org.deepin.linglong.Task1", connection);
    ASSERT_TRUE(taskIface.isValid());
    ASSERT_NE(taskIface.call("Start").type(), QDBusMessage::ErrorMessage);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!receiver.finished && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(receiver.finished) << "prune task did not finish";
    EXPECT_EQ(replyCode(receiver.result), 0LL);
    EXPECT_EQ(receiver.result.value("type").toString(),
              QStringLiteral("PackageManager1PruneResult"));
    EXPECT_TRUE(receiver.result.value("packages").toList().isEmpty());
}

TEST_F(PackageManagerCommandTest, PruneReportsLocalQueryFailure)
{
    repo->onListLocalBy = [](const repo::repoCacheQuery &) {
        return utils::error::Result<std::vector<v1::RepositoryCacheLayersItem>>(
          tl::make_unexpected(utils::error::Error::Err(__FILE__, __LINE__, "", "query down")));
    };

    auto result = callCommandWithoutArguments("Prune");
    ASSERT_EQ(replyCode(result), 0LL);
    const auto taskPath = result.value("taskObjectPath").toString();
    ASSERT_FALSE(taskPath.isEmpty());

    TaskResultReceiver receiver;
    ASSERT_TRUE(connection.connect(serviceName,
                                   taskPath,
                                   "org.deepin.linglong.Task1",
                                   "TaskFinished",
                                   &receiver,
                                   SLOT(onTaskFinished(QVariantMap))));

    QDBusInterface taskIface(serviceName, taskPath, "org.deepin.linglong.Task1", connection);
    ASSERT_TRUE(taskIface.isValid());
    ASSERT_NE(taskIface.call("Start").type(), QDBusMessage::ErrorMessage);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!receiver.finished && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(receiver.finished) << "prune task did not finish";
    EXPECT_NE(replyCode(receiver.result), 0LL);
    EXPECT_THAT(receiver.result.value("message").toString().toStdString(),
                ::testing::HasSubstr("query down"));
}

TEST_F(PackageManagerCommandTest, SearchContinuesWhenRemoteQueryFails)
{
    repo->onSearchRemote = [](std::string, const v1::Repo &) {
        return utils::error::Result<std::vector<v1::PackageInfoV2>>(
          tl::make_unexpected(utils::error::Error::Err(__FILE__, __LINE__, "", "remote down")));
    };

    auto result = callCommand(
      "Search",
      common::serialize::toQVariantMap(
        v1::PackageManager1SearchParameters{ .id = "org.example.App", .repos = { "stable" } }));

    EXPECT_EQ(replyCode(result), 0LL);
}

#include "package_manager_command_test.moc"
