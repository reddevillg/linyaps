// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "configure.h"
#include "linglong/adaptors/package_manager/package_manager1.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/linglong_builder.h"
#include "linglong/common/serialize/json.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/package_manager/ref_installation.h"
#include "linglong/package_manager/task.h"
#include "linglong/repo/http2.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/finally/finally.h"

#include <glib.h>
#include <ostree.h>

#include <QCoreApplication>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusServer>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <thread>

namespace linglong::repo::test {

namespace fs = std::filesystem;

namespace {

using linglong::api::types::v1::PackageInfoV2;
using linglong::api::types::v1::Repo;
using linglong::api::types::v1::RepoConfigV2;
using linglong::package::FuzzyReference;
using linglong::package::LayerDir;
using linglong::package::Reference;
using linglong::repo::OSTreeRepo;

// Reads the http2 option of a remote from the on-disk OSTree config file.
std::optional<bool> readRemoteHttp2(const fs::path &repoRoot,
                                    const std::string &remoteName) noexcept
{
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    if (!g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr)) {
        return std::nullopt;
    }

    const auto group = "remote \"" + remoteName + "\"";
    g_autoptr(GError) keyErr = nullptr;
    const auto value = g_key_file_get_boolean(keyFile, group.c_str(), "http2", &keyErr);
    if (keyErr != nullptr) {
        return std::nullopt;
    }
    return static_cast<bool>(value);
}

// Overwrites the http2 option of a remote in the on-disk OSTree config to
// simulate an existing install that predates automatic http2 switching.
bool setRemoteHttp2(const fs::path &repoRoot, const std::string &remoteName, bool value) noexcept
{
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    if (!g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr)) {
        return false;
    }

    const auto group = "remote \"" + remoteName + "\"";
    g_key_file_set_boolean(keyFile, group.c_str(), "http2", value ? TRUE : FALSE);
    gsize length = 0;
    g_autofree char *data = g_key_file_to_data(keyFile, &length, &loadErr);
    if (data == nullptr) {
        return false;
    }

    std::ofstream configStream{ configPath };
    configStream.write(data, static_cast<std::streamsize>(length));
    return configStream.good();
}

RepoConfigV2 makeRepoConfig()
{
    return RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { Repo{ .name = "stable", .priority = 0, .url = "https://example.com/repo" } },
        .version = 2,
    };
}

class RealRepoTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repoRoot = tempDir->path() / "repo-root";
        ASSERT_TRUE(fs::create_directories(repoRoot));

        auto created = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(created.has_value()) << created.error().message();
        repo = std::move(*created);

        appRef = importLayer(
          "com.example.app",
          "1.0.0",
          "app",
          "binary",
          { "files/usr/bin/hello", "files/share/applications/com.example.app.desktop" });
        ASSERT_TRUE(appRef.has_value()) << "failed to import app layer";
        runtimeRef = importLayer(
          "org.deepin.runtime",
          "23",
          "runtime",
          "binary",
          { "files/usr/lib/libruntime.so", "files/lib/systemd/user/org.deepin.runtime.service" });
        ASSERT_TRUE(runtimeRef.has_value()) << "failed to import runtime layer";
        ASSERT_TRUE(repo->activateReference(*runtimeRef));
    }

    // Creates a layer directory on disk (info.json + files), commits it into
    // the real ostree repo, and returns the resulting local reference.
    std::optional<Reference> importLayer(const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::vector<std::string> &relFiles)
    {
        std::error_code ec;
        auto layerDir = repoRoot / ("layersrc-" + id);
        fs::remove_all(layerDir, ec);
        ec.clear();
        for (const auto &rel : relFiles) {
            auto p = layerDir / rel;
            fs::create_directories(p.parent_path(), ec);
            if (ec) {
                ADD_FAILURE() << "create dirs failed: " << ec.message();
                return std::nullopt;
            }
            std::ofstream{ p } << "test content";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = version;
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        nlohmann::json j = info;
        std::ofstream{ layerDir / "info.json" } << j.dump();

        LayerDir ld(layerDir);
        if (!ld.valid()) {
            ADD_FAILURE() << "layer dir should be valid";
            return std::nullopt;
        }
        auto imported = repo->importLayerDir(ld);
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }

        auto ref = Reference::parse("stable:" + id + "/" + version + "/x86_64");
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        return *ref;
    }

    std::vector<OSTreeRepo::LayerImport> moduleSources(const Reference &ref,
                                                       const std::vector<std::string> &modules,
                                                       const std::string &kind = "app")
    {
        std::vector<OSTreeRepo::LayerImport> sources;
        for (const auto &module : modules) {
            const auto source = repoRoot / ("batch-" + ref.id + "-" + module);
            fs::create_directories(source / "files");
            auto info = repo->getLayerItem(*appRef)->info;
            info.id = ref.id;
            info.version = ref.version.toString();
            info.channel = ref.channel;
            info.arch = { ref.arch.toString() };
            info.kind = kind;
            info.packageInfoV2Module = module;
            std::ofstream(source / "info.json") << nlohmann::json(info).dump();
            std::ofstream(source / "files" / module) << module;
            sources.push_back({ LayerDir(source), {} });
        }
        return sources;
    }

    void openDownloadRepo()
    {
        const auto remoteRoot = tempDir->path() / "remote";
        ASSERT_TRUE(fs::create_directories(remoteRoot / "repos"));
        fs::create_directory_symlink(repoRoot / "repo", remoteRoot / "repos/stable");
        auto config = makeRepoConfig();
        config.repos.front().url = "file://" + remoteRoot.string();

        const auto downloadRoot = tempDir->path() / "download-root";
        ASSERT_TRUE(fs::create_directories(downloadRoot));
        auto created = OSTreeRepo::loadOrCreate(downloadRoot, config);
        ASSERT_TRUE(created) << created.error().message();
        repo = std::move(*created);
        repoRoot = downloadRoot;
    }

    nlohmann::json readCache() const
    {
        std::ifstream input(repoRoot / "states.json");
        return nlohmann::json::parse(input);
    }

    void writeLegacyCache(nlohmann::json document, const std::string &version = "2") const
    {
        document["version"] = version;
        if (version == "1") {
            auto repositories = nlohmann::json::object();
            for (const auto &repository : document["config"]["repos"]) {
                repositories[repository.at("name").get<std::string>()] = repository.at("url");
            }
            document["config"]["version"] = 1;
            document["config"]["repos"] = std::move(repositories);
        }
        for (auto &layer : document["layers"]) {
            layer.erase("state");
            layer.erase("active");
            if (version == "1") {
                layer.erase("deleted");
            }
        }
        if (document.contains("merged") && document["merged"].is_array()) {
            for (auto &merged : document["merged"]) {
                merged.erase("active");
                merged.erase("deleted");
            }
        }
        std::ofstream(repoRoot / "states.json") << document.dump();
    }

    void setOstreeRef(const std::string &spec, const char *commit = nullptr) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        ASSERT_TRUE(ostree_repo_open(ostree, nullptr, &error)) << error->message;

        g_autofree char *remote = nullptr;
        g_autofree char *ref = nullptr;
        ASSERT_TRUE(ostree_parse_refspec(spec.c_str(), &remote, &ref, &error)) << error->message;
        ASSERT_TRUE(ostree_repo_set_ref_immediate(ostree, remote, ref, commit, nullptr, &error))
          << error->message;
    }

    void setOstreeRef(const LayerItem &item, const char *commit = nullptr) const
    {
        const auto &info = item.info;
        setOstreeRef(item.repo + ":" + info.channel + "/" + info.id + "/" + info.version + "/"
                       + info.arch.front() + "/" + info.packageInfoV2Module,
                     commit);
    }

    std::string resolveOstreeRef(const std::string &spec) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        if (!ostree_repo_open(ostree, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        g_autofree char *commit = nullptr;
        if (!ostree_repo_resolve_rev(ostree, spec.c_str(), TRUE, &commit, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        return commit ? commit : "";
    }

    std::string resolveOstreeRef(const LayerItem &item) const
    {
        const auto &info = item.info;
        return resolveOstreeRef(item.repo + ":" + info.channel + "/" + info.id + "/" + info.version
                                + "/" + info.arch.front() + "/" + info.packageInfoV2Module);
    }

    bool hasOstreeCommit(const std::string &commit) const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
        g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
        if (!ostree_repo_open(ostree, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return false;
        }

        gboolean exists = FALSE;
        if (!ostree_repo_has_object(ostree,
                                    OSTREE_OBJECT_TYPE_COMMIT,
                                    commit.c_str(),
                                    &exists,
                                    nullptr,
                                    &error)) {
            ADD_FAILURE() << error->message;
            return false;
        }
        return exists;
    }

    std::unique_ptr<TempDir> tempDir;
    fs::path repoRoot;
    std::unique_ptr<OSTreeRepo> repo;
    std::optional<Reference> appRef;
    std::optional<Reference> runtimeRef;
};

class ImportPackageManager : public service::PackageManager
{
public:
    ImportPackageManager(std::unique_ptr<OSTreeRepo> repo, fs::path lockPath)
        : PackageManager(std::move(repo), nullptr, nullptr)
        , lockPath(std::move(lockPath))
    {
    }

    std::vector<api::types::v1::ContainerProcessStateInfo> containers;
    bool failLock{ false };

protected:
    utils::error::Result<LockedRunningContainers> lockRunningContainers() noexcept override
    {
        LINGLONG_TRACE("lock test running containers");
        if (failLock) {
            return LINGLONG_ERR("cannot inspect running containers");
        }

        auto lock = utils::filelock::FileLock::create(lockPath, utils::filelock::LockType::Write);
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
    fs::path lockPath;
};

void uninstallOverPeer(service::PackageManager &manager,
                       const fs::path &socketPath,
                       const api::types::v1::PackageManager1UninstallParameters &params,
                       QVariantMap &result)
{
    auto waitUntil = [](auto predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        return predicate();
    };

    manager.initDaemonMode(true);
    new adaptors::package_manger::PackageManager1(&manager);
    QDBusServer server(QString::fromStdString("unix:path=" + socketPath.string()));
    ASSERT_TRUE(server.isConnected());
    const QString managerPath = "/org/deepin/linglong/PackageManager1";
    std::vector<QDBusConnection> connections;
    QObject::connect(&server, &QDBusServer::newConnection, [&](const auto &connection) {
        connections.push_back(connection);
        EXPECT_TRUE(connections.back().registerObject(managerPath,
                                                      &manager,
                                                      QDBusConnection::ExportAdaptors));
    });
    auto client = QDBusConnection::connectToPeer(server.address(), "pm-uninstall-test");
    ASSERT_TRUE(client.isConnected());
    auto disconnect = utils::finally::finally([] {
        QDBusConnection::disconnectFromPeer("pm-uninstall-test");
    });

    auto message = QDBusMessage::createMethodCall({},
                                                  managerPath,
                                                  "org.deepin.linglong.PackageManager1",
                                                  "Uninstall");
    message.setArguments({ common::serialize::toQVariantMap(params) });
    auto call = client.asyncCall(message, 5000);
    ASSERT_TRUE(waitUntil([&] {
        return call.isFinished();
    }));
    ASSERT_NE(call.reply().type(), QDBusMessage::ErrorMessage)
      << call.reply().errorMessage().toStdString();
    const auto response = qdbus_cast<QVariantMap>(call.reply().arguments().front());
    const auto taskPath = response.value("taskObjectPath").toString();
    ASSERT_FALSE(taskPath.isEmpty());
    ASSERT_FALSE(connections.empty());
    auto *task =
      qobject_cast<service::PackageTask *>(connections.front().objectRegisteredAt(taskPath));
    ASSERT_NE(task, nullptr);
    const auto finished =
      QObject::connect(task, &service::PackageTask::TaskFinished, [&](const auto &value) {
          result = value;
      });
    auto disconnectFinished = utils::finally::finally([&] {
        QObject::disconnect(finished);
    });
    task->Start();
    ASSERT_TRUE(waitUntil([&] {
        return !result.empty();
    }));
}

TEST_F(RealRepoTest, UninstallRequestRemovesEveryCommitOfTheSelectedReference)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto oldPrimary = repo->getLayerItem(*appRef).value();
    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" }), &replacement));
    const auto newPrimary =
      std::find_if(replacement.begin(), replacement.end(), [](const auto &item) {
          return item.info.packageInfoV2Module == "binary";
      });
    ASSERT_NE(newPrimary, replacement.end());
    EXPECT_NE(newPrimary->commit, oldPrimary.commit);
    const auto layers = repo->getRefItems(*appRef);
    ASSERT_EQ(layers.size(), 3);
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, oldPrimary.commit);
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    QVariantMap result;
    uninstallOverPeer(manager,
                      tempDir->path() / "bus",
                      { .options = { .noAutoPrune = true },
                        .package = { .id = appRef->id, .version = appRef->version.toString() } },
                      result);
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Success))
      << result.value("message").toString().toStdString();
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
    for (const auto &item : layers) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
        EXPECT_TRUE(resolveOstreeRef(item).empty());
    }
    EXPECT_FALSE(repository->getRefItems(*runtimeRef).empty());
}

TEST_F(RealRepoTest, UninstallAmbiguityListsEachReferenceOnceDespiteMultipleCommits)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    for (const auto &ref : { *appRef, newer }) {
        SCOPED_TRACE(ref.toString());
        if (ref == newer) {
            ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" })));
        }
        ASSERT_TRUE(repo->activateReference(ref));
        auto sources = moduleSources(ref, { "binary" });
        std::ofstream(sources.front().directory.path() / "files/replacement") << ref.toString();
        ASSERT_TRUE(repo->importLayerDirs(sources));
        ASSERT_EQ(repo->getRefItems(ref).size(), 2);
    }
    const auto olderItems = repo->getRefItems(*appRef);
    const auto newerItems = repo->getRefItems(newer);
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");

    QVariantMap result;
    uninstallOverPeer(manager,
                      tempDir->path() / "bus",
                      { .options = { .noAutoPrune = true }, .package = { .id = appRef->id } },
                      result);
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(),
              static_cast<int>(utils::error::ErrorCode::AppUninstallMultipleVersions));
    const auto message = result.value("message").toString().toStdString();
    for (const auto &ref : { *appRef, newer }) {
        const auto name = ref.toString();
        EXPECT_NE(message.find(name), std::string::npos);
        EXPECT_EQ(message.find(name), message.rfind(name));
    }
    EXPECT_EQ(repository->getRefItems(*appRef).size(), olderItems.size());
    EXPECT_EQ(repository->getRefItems(newer).size(), newerItems.size());
}

TEST_F(RealRepoTest, PackageManagerReimportsWhileKeepingBusyContentUntilUsersExit)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    auto sources = moduleSources(*appRef, { "binary" });
    auto *repository = repo.get();
    const auto lockPath = repoRoot / "running.lock";
    ImportPackageManager manager(std::move(repo), lockPath);

    // The reference can be used as the application or any kind of dependency.
    for (const auto &role : { "app", "base", "runtime", "extension" }) {
        SCOPED_TRACE(role);
        api::types::v1::ContainerProcessStateInfo container;
        if (std::string(role) == "app") {
            container.app = appRef->toString();
        } else if (std::string(role) == "base") {
            container.base = appRef->toString();
        } else if (std::string(role) == "runtime") {
            container.runtime = appRef->toString();
        } else {
            container.extensions = std::vector<std::string>{ appRef->toString() };
        }
        manager.containers = { container };

        ASSERT_TRUE(manager.importLayers(*appRef, sources));
        EXPECT_TRUE(isReady(*repository->getLayerItem(*appRef)));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    }

    manager.containers.clear();
    ASSERT_TRUE(repository->remove(original));
    EXPECT_TRUE(isReady(*repository->getLayerItem(*appRef)));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / original.commit));

    // The import releases its lock before the caller can switch application versions.
    EXPECT_TRUE(utils::filelock::FileLock::create(lockPath, utils::filelock::LockType::Write));
}

TEST_F(RealRepoTest, PackageManagerAllowsNewModulesOnBusyReferences)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "develop" });
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };

    ASSERT_TRUE(manager.importLayers(*appRef, sources));
    EXPECT_EQ(repository->getLayerItem(*appRef)->commit, original.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    EXPECT_TRUE(isReady(*repository->getLayerItem(*appRef, "develop")));
}

TEST_F(RealRepoTest, BusyReplacementPublishesNewViewAndDefersOldGenerationCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldView = repo->getMergedModuleDir(*appRef)->path();
    auto sources = moduleSources(*appRef, { "binary" });
    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };

    LayerView target;
    ASSERT_TRUE(manager.importLayers(*appRef, sources, &target));
    EXPECT_EQ(repository->getLayerItem(*appRef)->commit, old.commit);
    ASSERT_TRUE(repository->activateReference(*appRef, std::nullopt, target));
    EXPECT_TRUE(repository->isReferenceActive(*appRef));
    EXPECT_NE(repository->getMergedModuleDir(*appRef)->path(), oldView);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    ASSERT_TRUE(repository->collectMerged({ appRef->toString() }));
    EXPECT_TRUE(fs::exists(oldView));

    manager.containers.clear();
    LayerView retired;
    for (const auto &item : repository->getRefItems(*appRef)) {
        if (item.deleted.value_or(false)) {
            retired.push_back(item);
        }
    }
    ASSERT_TRUE(repository->remove(retired));
    ASSERT_TRUE(repository->collectMerged({}));
    EXPECT_FALSE(fs::exists(oldView));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / old.commit));
    EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + old.commit).empty());
    EXPECT_TRUE(repository->getMergedModuleDir(*appRef));
}

TEST_F(RealRepoTest, PackageManagerRetainsSupersededPendingModulesUntilCleanup)
{
    const std::vector<LayerState> states{ LayerState::CheckingOut,
                                          LayerState::Merging,
                                          LayerState::Removing };
    std::vector<std::pair<LayerItem, std::vector<OSTreeRepo::LayerImport>>> requests;
    for (std::size_t index = 0; index < states.size(); ++index) {
        const auto module = "pending-" + std::to_string(index);
        auto sources = moduleSources(*appRef, { module });
        ASSERT_TRUE(repo->importLayerDirs(sources));
        auto original = repo->getLayerItem(*appRef, module).value();
        std::ofstream(sources.front().directory.path() / "files/new-input") << "replacement";
        requests.emplace_back(std::move(original), std::move(sources));
    }
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };

    for (std::size_t index = 0; index < states.size(); ++index) {
        auto &[original, sources] = requests[index];
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        original.state = states[index];
        original.deleted = states[index] == LayerState::Removing;
        ASSERT_TRUE(cache.updateLayerItems({ original }));
        ASSERT_TRUE(cache.commit());

        EXPECT_TRUE(manager.importLayers(*appRef, sources));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    }
}

TEST_F(RealRepoTest, PackageManagerPreparationDoesNotInspectRunningContainers)
{
    auto sources = moduleSources(*appRef, { "binary" });
    const auto before = readCache();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    manager.failLock = true;

    EXPECT_TRUE(manager.importLayers(*appRef, sources));
    EXPECT_NE(readCache(), before);
}

TEST_F(RealRepoTest, ModuleBatchPublishesOnlyAfterEveryExportSucceeds)
{
    const auto ref = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(ref, { "binary", "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block batch export";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    auto pending = repo->getRefItems(ref);
    ASSERT_EQ(pending.size(), 2);
    for (const auto &item : pending) {
        EXPECT_EQ(item.state, LayerState::Merging);
        EXPECT_FALSE(isReady(item));
    }
    EXPECT_FALSE(repo->getMergedModuleDir(ref));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    // The first export succeeds, then the second module fails. Neither may become Ready.
    auto develop = repo->getLayerItem(ref, "develop");
    ASSERT_TRUE(develop);
    const auto layerPath = repoRoot / "layers" / develop->commit;
    fs::rename(layerPath, repoRoot / "develop-saved");
    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" }, .reference = ref };
    EXPECT_FALSE(repo->prepareModules(task,
                                      request.reference,
                                      { "binary", "develop" },
                                      { { "binary", request.repo }, { "develop", request.repo } }));
    for (const auto &item : repo->getRefItems(ref)) {
        EXPECT_EQ(item.state, LayerState::Merging);
    }
    fs::rename(repoRoot / "develop-saved", layerPath);
    const auto binary = repo->getLayerItem(ref, "binary").value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "binary", "develop" },
                                     { { "binary", request.repo }, { "develop", request.repo } }));
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
    for (const auto &item : repo->getRefItems(ref)) {
        EXPECT_TRUE(isReady(item));
        EXPECT_TRUE(std::any_of(pending.begin(), pending.end(), [&](const auto &previous) {
            return previous.commit == item.commit;
        }));
    }
    auto merged = repo->getMergedModuleDir(ref);
    ASSERT_TRUE(merged);
    EXPECT_TRUE(fs::exists(merged->path() / "files/binary"));
    EXPECT_TRUE(fs::exists(merged->path() / "files/develop"));
}

TEST_F(RealRepoTest, ReplacementKeepsOldReadyAndRefsUntilTheWholeBatchIsPrepared)
{
    auto sources = moduleSources(*appRef, { "binary", "develop", "locale" });
    LayerView initial;
    ASSERT_TRUE(repo->importLayerDirs(sources, &initial));
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, initial));
    const auto oldBinary = repo->getLayerItem(*appRef).value();
    const auto oldView = repo->getMergedModuleDir(*appRef)->path();
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    for (const auto &source : sources) {
        std::ofstream(source.directory.path() / "files/new-generation") << "new content";
    }
    fs::rename(repoRoot / "entries", repoRoot / "saved-entries");
    std::ofstream(repoRoot / "entries") << "fail sign preparation";

    EXPECT_FALSE(repo->importLayerDirs(sources));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, oldBinary.commit);
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), oldView);
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(fs::exists(oldView / "files/new-generation"));

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "saved-entries", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_EQ(resolveOstreeRef(oldBinary), oldBinary.commit);
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(sources, &target));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, oldBinary.commit);
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), oldView);
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    const auto preparedMain = std::find_if(target.begin(), target.end(), [](const auto &item) {
        return item.info.packageInfoV2Module == "binary";
    });
    ASSERT_NE(preparedMain, target.end());
    EXPECT_EQ(resolveOstreeRef(oldBinary), preparedMain->commit);
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, target));
    const auto current = repo->getLayerItem(*appRef).value();
    EXPECT_NE(current.commit, oldBinary.commit);
    EXPECT_EQ(resolveOstreeRef(current), current.commit);
    EXPECT_EQ(repo->getModuleList(*appRef).size(), 3);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_TRUE(fs::exists(repo->getMergedModuleDir(*appRef)->path() / "files/new-generation"));

    // Startup leaves legacy refs untouched. Prune uses the cache and module branches.
    const auto currentPin = "local:linglong/layers/" + current.commit;
    const auto orphanPin = "local:linglong/layers/" + std::string(64, 'f');
    setOstreeRef(currentPin, current.commit.c_str());
    setOstreeRef(orphanPin, oldBinary.commit.c_str());
    repo.reset();
    reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_EQ(resolveOstreeRef(current), current.commit);
    EXPECT_EQ(resolveOstreeRef(currentPin), current.commit);
    EXPECT_EQ(resolveOstreeRef(orphanPin), oldBinary.commit);
    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldBinary.commit));
    EXPECT_TRUE(resolveOstreeRef(currentPin).empty());
    EXPECT_TRUE(resolveOstreeRef(orphanPin).empty());
    EXPECT_TRUE(hasOstreeCommit(oldBinary.commit));
    EXPECT_TRUE(hasOstreeCommit(current.commit));
}

TEST_F(RealRepoTest, RetiredCleanupSkipsACommitReactivatedSinceItsSnapshot)
{
    const auto old = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    const auto retired = repo->getRefItems(*appRef);
    ASSERT_EQ(retired.size(), 1);
    service::Task task;
    LayerView target;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary" }, {}, &target));
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, target, false));
    auto removed = repo->remove(retired);
    ASSERT_TRUE(removed);
    EXPECT_TRUE(removed->empty());
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
}

TEST_F(RealRepoTest, FailedActivationKeepsBothReadyGenerationsAndCanRetryTheExplicitView)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldDirectory = repo->getMergedModuleDir(*appRef)->path();
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" }), &target));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), oldDirectory);
    EXPECT_FALSE(repo->activateReference(*appRef));
    EXPECT_TRUE(repo->hasActiveView(*appRef));

    fs::rename(repoRoot / "entries", repoRoot / "saved-entries");
    std::ofstream(repoRoot / "entries") << "fail publication";
    EXPECT_FALSE(repo->activateReference(*appRef, std::nullopt, target));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    const auto prepared = repo->getRefItems(*appRef);
    EXPECT_EQ(std::count_if(prepared.begin(), prepared.end(), isReady), 3);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    EXPECT_TRUE(fs::exists(oldDirectory));
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    const auto generations = cache.queryMergedItems();
    ASSERT_TRUE(generations);
    for (const auto &merged : *generations) {
        EXPECT_FALSE(merged.deleted.value_or(false));
        EXPECT_FALSE(merged.active.value_or(false));
    }

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "saved-entries", repoRoot / "entries");
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, target));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_NE(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    const auto current = repo->getRefItems(*appRef);
    EXPECT_EQ(std::count_if(current.begin(), current.end(), isReady), 2);
}

TEST_F(RealRepoTest, FailedEntriesRebuildDiscardsUncommittedMergedRecords)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getMergedModuleDir(*appRef)->path();
    const auto legacy = original.parent_path() / "legacy-generation";
    fs::rename(original, legacy);
    const auto broken =
      importLayer("org.example.broken", "0.1.0", "app", "binary", { "files/broken" });
    ASSERT_TRUE(broken);
    const auto brokenItem = repo->getLayerItem(*broken).value();
    auto document = readCache();
    for (auto &merged : document["merged"]) {
        if (merged.at("id") == original.filename().string()) {
            merged["id"] = legacy.filename().string();
        }
    }
    std::ofstream(repoRoot / "states.json") << document.dump();
    fs::rename(repoRoot / "layers" / brokenItem.commit, repoRoot / "missing-deployment");
    fs::remove(repoRoot / "entries/.version");
    repo.reset();
    auto reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened) << reopened.error().message();
    repo = std::move(*reopened);

    ASSERT_FALSE(repo->fixExportAllEntries());
    // The replacement merge was prepared before exporting the invalid later view failed.
    EXPECT_TRUE(fs::exists(original));
    const auto after = readCache();
    EXPECT_EQ(after.at("merged").size(), document.at("merged").size());
    auto selected = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(selected);
    EXPECT_EQ(selected->path(), legacy);
    EXPECT_FALSE(repo->hasActiveView(*appRef)); // Clearing ownership was already committed.
}

TEST_F(RealRepoTest, RebuildingEntriesPreservesAnUnactivatedReadyReplacement)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" }), &target));
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    const auto records = repo->getRefItems(*appRef);
    EXPECT_EQ(std::count_if(records.begin(), records.end(), isReady), 3);
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, target));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_NE(repo->getLayerItem(*appRef)->commit, old.commit);
}

TEST_F(RealRepoTest, BuilderActivationChangesViewsWithoutPublishingEntries)
{
    auto source = moduleSources(*appRef, { "binary" }).front().directory;
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, {}, false));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldEntry =
      repoRoot / "layers" / old.commit / "entries/share/applications/old.desktop";
    fs::create_directories(oldEntry.parent_path());
    std::ofstream(oldEntry) << "old published entry";
    const auto marker = repoRoot / "entries/share/applications/preserved.desktop";
    fs::create_directories(marker.parent_path());
    fs::create_symlink(oldEntry, marker);
    ASSERT_TRUE(builder::Builder::importLayer(*repo, source.path()));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_NE(repo->getLayerItem(*appRef)->commit, old.commit);
    EXPECT_TRUE(fs::is_symlink(marker));
    EXPECT_EQ(fs::read_symlink(marker), oldEntry);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
}

TEST_F(RealRepoTest, ReplacingOnlyMainModuleKeepsExistingExtraModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "binary" });
    LayerView target;
    ASSERT_TRUE(repo->importLayerDirs(sources, &target));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, original.commit);
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, target));
    EXPECT_NE(repo->getLayerItem(*appRef)->commit, original.commit);
    EXPECT_EQ(repo->getModuleList(*appRef).size(), 3);
    const auto view = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(view);
    EXPECT_TRUE(fs::exists(view->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(view->path() / "files/locale"));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
}

TEST_F(RealRepoTest, ImportBatchReplacesReadyModulesWithCurrentInput)
{
    const auto original = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "binary", "develop" });
    auto imported = repo->importLayerDirs(sources);
    ASSERT_TRUE(imported) << imported.error().message();
    const auto binary = repo->getLayerItem(*appRef).value();
    EXPECT_NE(binary.commit, original.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / binary.commit / "files/usr/bin/hello"));
    auto merged = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(merged);
    EXPECT_TRUE(fs::exists(merged->path() / "files/binary"));
    EXPECT_TRUE(fs::exists(merged->path() / "files/develop"));

    const auto previous = repo->getRefItems(*appRef);
    for (const auto &source : sources) {
        std::ofstream(source.directory.path() / "files/replacement") << "updated input";
    }
    auto replaced = repo->importLayerDirs(sources);
    ASSERT_TRUE(replaced) << replaced.error().message();
    EXPECT_EQ(repo->getModuleList(*appRef).size(), 2);
    for (const auto &old : previous) {
        if (!isReady(old)) {
            continue;
        }
        auto current = repo->getLayerItem(*appRef, old.info.packageInfoV2Module);
        ASSERT_TRUE(current);
        EXPECT_TRUE(isReady(*current));
        EXPECT_NE(current->commit, old.commit);
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / current->commit / "files/replacement"));
    }
}

TEST_F(RealRepoTest, DownloadedBranchRetainsCommitWhenRecordingTheLayerFails)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch =
      "stable/" + appRef->id + "/" + appRef->version.toString() + "/x86_64/binary";
    setOstreeRef(branch, original.commit.c_str());

    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();

    // Fail the cache write after downloading, before stageLayer can record the commit.
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    service::Task task;
    auto pulled = repo->prepareModules(task, *appRef, { "binary" }, { { "binary", remote } });
    EXPECT_FALSE(pulled);
    EXPECT_TRUE(repo->getRefItems(*appRef).empty());
    EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + original.commit).empty());
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(hasOstreeCommit(original.commit));

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    service::Task retry;
    LayerView view;
    auto installed =
      repo->prepareModules(retry, *appRef, { "binary" }, { { "binary", remote } }, &view);
    ASSERT_TRUE(installed) << installed.error().message();
    ASSERT_EQ(view.size(), 1);
    EXPECT_TRUE(isReady(view.front()));
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, view, false));
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + original.commit).empty());
    EXPECT_TRUE(resolveOstreeRef("stable:" + branch).empty());
    ASSERT_TRUE(repo->prune());
    EXPECT_FALSE(hasOstreeCommit(original.commit));
}

TEST_F(RealRepoTest, ModuleBatchUsesSeparateRemotesAndBecomesReadyTogether)
{
    const auto original = repo->getLayerItem(*appRef).value();
    setOstreeRef("stable/" + appRef->id + "/1.0.0/x86_64/binary", original.commit.c_str());
    const auto secondRoot = tempDir->path() / "second-source";
    ASSERT_TRUE(fs::create_directory(secondRoot));
    auto second = OSTreeRepo::loadOrCreate(secondRoot, makeRepoConfig());
    ASSERT_TRUE(second);
    ASSERT_TRUE((*second)->importLayerDirs(moduleSources(*appRef, { "binary", "develop" })));
    fs::copy(secondRoot / "repo/refs/remotes/local",
             secondRoot / "repo/refs/heads",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    const auto secondRemote = tempDir->path() / "second-remote";
    ASSERT_TRUE(fs::create_directories(secondRemote / "repos"));
    fs::create_directory_symlink(secondRoot / "repo", secondRemote / "repos/stable");

    openDownloadRepo();
    auto config = repo->getConfig();
    const auto firstRepo = config.repos.front();
    api::types::v1::Repo secondRepo{ .alias = "second",
                                     .name = "stable",
                                     .priority = 0,
                                     .url = "file://" + secondRemote.string() };
    config.repos.push_back(secondRepo);
    ASSERT_TRUE(repo->setConfig(config));

    service::Task task;
    // An incomplete batch retains its progress, without making the main module Ready.
    repo::ModuleSources incomplete{ { "binary", firstRepo } };
    EXPECT_FALSE(repo->prepareModules(task, *appRef, { "binary", "develop" }, incomplete));
    auto pending = repo->getRefItems(*appRef);
    ASSERT_EQ(pending.size(), 1);
    EXPECT_EQ(pending.front().state, LayerState::Merging);
    EXPECT_FALSE(repo->getLayerDir(*appRef));

    const repo::ModuleSources sources{ { "binary", firstRepo }, { "develop", secondRepo } };
    LayerView view;
    auto prepared = repo->prepareModules(task, *appRef, { "binary", "develop" }, sources, &view);
    ASSERT_TRUE(prepared) << prepared.error().message();
    ASSERT_EQ(view.size(), 2);
    EXPECT_TRUE(std::all_of(view.begin(), view.end(), isReady));
    EXPECT_EQ(repo->getLayerItem(*appRef, "binary")->repo, "stable");
    EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->repo, "second");
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, view));
    EXPECT_TRUE(repo->hasActiveView(*appRef, view));
}

TEST_F(RealRepoTest, DownloadRejectsMetadataThatDoesNotMatchTheRequestedBranchBeforeStaging)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const std::vector<std::pair<std::string, std::string>> requests{
        { "stable:org.example.other/1.0.0/x86_64", "binary" },
        { "stable:com.example.app/2.0.0/x86_64", "binary" },
        { "testing:com.example.app/1.0.0/x86_64", "binary" },
        { "stable:com.example.app/1.0.0/arm64", "binary" },
        { appRef->toString(), "develop" },
    };
    for (const auto &[rawRef, module] : requests) {
        const auto ref = Reference::parse(rawRef).value();
        const auto branch = ref.channel + "/" + ref.id + "/" + ref.version.toString() + "/"
          + ref.arch.toString() + "/" + module;
        setOstreeRef(branch, original.commit.c_str());
    }

    openDownloadRepo();
    const auto remote = repo->getConfig().repos.front();
    const auto before = readCache();
    for (const auto &[rawRef, module] : requests) {
        SCOPED_TRACE(rawRef + "/" + module);
        service::Task task;
        auto pulled = repo->prepareModules(task,
                                           Reference::parse(rawRef).value(),
                                           { module },
                                           { { module, remote } });
        ASSERT_FALSE(pulled);
        EXPECT_THAT(pulled.error().message(),
                    testing::HasSubstr("downloaded metadata does not match requested branch"));
        EXPECT_EQ(readCache(), before);
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / original.commit));
    }
}

TEST_F(RealRepoTest, DownloadedLegacyRuntimeRemainsUsableAsBinary)
{
    auto ref = importLayer("org.example.legacy", "1.0.0", "runtime", "runtime", { "files/legacy" });
    ASSERT_TRUE(ref);
    const auto original = repo->getLayerItem(*ref).value();
    const auto branch = "stable/" + ref->id + "/" + ref->version.toString() + "/x86_64/runtime";
    setOstreeRef(branch, original.commit.c_str());

    openDownloadRepo();
    const package::ReferenceWithRepo request{ .repo = repo->getConfig().repos.front(),
                                              .reference = *ref };
    service::Task task;
    auto pulled =
      repo->prepareModules(task, request.reference, { "runtime" }, { { "runtime", request.repo } });
    ASSERT_TRUE(pulled) << pulled.error().message();
    auto item = repo->getLayerItem(*ref, "binary");
    ASSERT_TRUE(item);
    EXPECT_EQ(item->commit, original.commit);
    EXPECT_EQ(item->info.packageInfoV2Module, "runtime");
    EXPECT_TRUE(isReady(*item));

    service::Task retry;
    ASSERT_TRUE(
      repo->prepareModules(retry, request.reference, { "binary" }, { { "binary", request.repo } }));
    EXPECT_EQ(repo->getLayerItem(*ref)->commit, original.commit);
}

TEST_F(RealRepoTest, PrepareSkipsEmptyModuleNamesAndKeepsReusedReadyModulesActive)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto binary = repo->getLayerItem(*appRef).value();
    auto sources = moduleSources(*appRef, { "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt preparation";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" }, .reference = *appRef };
    LayerView view;
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "", "binary", "binary", "", "develop", "develop", "" },
                                     { { "binary", request.repo }, { "develop", request.repo } },
                                     &view));
    EXPECT_EQ(view.size(), 2);
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, binary.commit);
    EXPECT_TRUE(repo->getLayerItem(*appRef)->active.value_or(false));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "develop")));

    const auto before = readCache();
    EXPECT_FALSE(repo->prepareModules(task, request.reference, {}, {}));
    EXPECT_FALSE(repo->prepareModules(task, request.reference, { "", "" }, {}));
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, LaterPullFailureDoesNotPublishEarlierModule)
{
    const auto ref = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    auto sources = moduleSources(ref, { "binary" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block publication of the pending binary";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    service::Task task;
    EXPECT_FALSE(repo->prepareModules(task, ref, { "binary", "develop" }, {}));
    auto binary = repo->getLayerItem(ref, "binary");
    ASSERT_TRUE(binary);
    EXPECT_EQ(binary->state, LayerState::Merging);
    EXPECT_FALSE(repo->getMergedModuleDir(ref));
    EXPECT_FALSE(repo->getLayerItem(ref, "develop"));
}

TEST_F(RealRepoTest, ExtraModuleBatchKeepsExistingReadyGenerationAndExcludesOtherPendingModules)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    auto binary = repo->getLayerItem(*appRef).value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    const auto previous = repo->getMergedModuleDir(*appRef)->path();
    auto unrelated = moduleSources(*appRef, { "unrequested" });
    auto sources = moduleSources(*appRef, { "develop", "doc" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block batch export";
    EXPECT_FALSE(repo->importLayerDirs(unrelated));
    EXPECT_FALSE(repo->importLayerDirs(sources));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "binary")));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "locale")));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), previous);
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    service::Task task;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "binary", "develop", "doc" }, {}));
    auto merged = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(merged);
    EXPECT_NE(merged->path(), previous);
    EXPECT_TRUE(fs::exists(merged->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(merged->path() / "files/doc"));
    EXPECT_FALSE(fs::exists(merged->path() / "files/unrequested"));
    EXPECT_EQ(repo->getLayerItem(*appRef, "unrequested")->state, LayerState::Merging);
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
}

TEST_F(RealRepoTest, DefaultViewPreservesRecordedCommitsWhileReadersUseAFallbackMerge)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale", "develop" })));
    const auto oldMain = repo->getLayerItem(*appRef).value();
    const auto oldDirectory = repo->getMergedModuleDir(*appRef)->path();

    ASSERT_TRUE(importLayer(appRef->id, "1.0.0", "app", "binary", { "files/new-main" }));
    const auto newMain = repo->getLayerItem(*appRef).value();
    ASSERT_NE(oldMain.commit, newMain.commit);
    const auto newDirectory = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_NE(oldDirectory, newDirectory);
    fs::rename(newDirectory, repoRoot / "saved-new-merge");
    ASSERT_FALSE(repo->hasActiveView(*appRef));

    const auto selected = repo->getDefaultView(*appRef);
    ASSERT_EQ(selected.size(), 3);
    EXPECT_THAT(selected, testing::Contains(testing::Field(&LayerItem::commit, newMain.commit)));
    EXPECT_THAT(
      selected,
      testing::Not(testing::Contains(testing::Field(&LayerItem::commit, oldMain.commit))));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), oldDirectory);

    auto request = runtime::UnresolvedLayer::create(*appRef, *repo);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->getPrimaryItem().commit, oldMain.commit);
    auto resolved = request->resolve(*repo);
    ASSERT_TRUE(resolved);
    EXPECT_EQ(resolved->getPrimaryItem().commit, oldMain.commit);
    EXPECT_EQ(resolved->getLayerDir().path(), oldDirectory);

    service::Task task;
    LayerView prepared;
    auto result = repo->prepareModules(task, *appRef, { "locale" }, {}, &prepared);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(prepared.size(), 3);
    EXPECT_THAT(prepared, testing::Contains(testing::Field(&LayerItem::commit, newMain.commit)));
    EXPECT_THAT(
      prepared,
      testing::Not(testing::Contains(testing::Field(&LayerItem::commit, oldMain.commit))));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), newDirectory);
}

TEST_F(RealRepoTest, ReimportRestoresContentWithoutChangingTheActiveState)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / original.commit;
    const auto source = repoRoot / ("layersrc-" + appRef->id);
    ASSERT_TRUE(fs::is_regular_file(directory / "files/usr/bin/hello"));
    ASSERT_TRUE(fs::is_regular_file(source / "files/usr/bin/hello"));
    ASSERT_GT(fs::remove_all(directory), 0);

    LayerView prepared;
    auto imported = repo->importLayerDir(LayerDir(source), {}, &prepared);
    ASSERT_TRUE(imported) << imported.error().message();
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_TRUE(isReady(prepared.front()));
    EXPECT_TRUE(
      fs::is_regular_file(repoRoot / "layers" / prepared.front().commit / "files/usr/bin/hello"));

    // OSTree commit timestamps can give the same content a new commit on reimport.
    // Preparing that generation must preserve the existing Active selection.
    const auto active = repo->getLayerItem(*appRef);
    ASSERT_TRUE(active);
    EXPECT_EQ(active->commit, original.commit);
    EXPECT_TRUE(repo->hasActiveView(*appRef));
}

TEST_F(RealRepoTest, PrepareWithoutRemoteReportsMissingModulesAndPreservesReadyContent)
{
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / binary.commit);
    const auto before = readCache();
    service::Task task;
    auto prepared = repo->prepareModules(task, *appRef, { "binary", "develop" }, {});
    ASSERT_FALSE(prepared);
    EXPECT_THAT(prepared.error().message(),
                testing::HasSubstr("no remote repository was provided"));
    EXPECT_THAT(prepared.error().message(), testing::HasSubstr("/develop"));
    EXPECT_EQ(readCache(), before);
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / binary.commit), deployedAt);
}

TEST_F(RealRepoTest, RequestedReadyModulesExtendOnlyTheActiveView)
{
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(repo->getActiveView(*appRef).empty());
    EXPECT_FALSE(repo->getDefaultView(*appRef).empty());
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_EQ(repo->getActiveView(*appRef).size(), 1);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "doc" })));

    const auto active = repo->getActiveView(*appRef);
    ASSERT_EQ(active.size(), 2);
    EXPECT_THAT(active, testing::Each(testing::Truly([](const auto &item) {
                    return item.info.packageInfoV2Module == "binary"
                      || item.info.packageInfoV2Module == "locale";
                })));

    service::Task task;
    LayerView view;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "develop" }, {}, &view));
    ASSERT_EQ(view.size(), 3);
    EXPECT_THAT(view, testing::Not(testing::Contains(testing::Truly([](const auto &item) {
                    return item.info.packageInfoV2Module == "doc";
                }))));
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 2);

    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, view, false));
    EXPECT_EQ(repo->getActiveView(*appRef).size(), 3);
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 3);
    auto directory = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(directory->path() / "files/locale"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/doc"));
}

TEST_F(RealRepoTest, ActiveViewKeepsItsCommitsWhenAnotherGenerationBecomesReady)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getActiveView(*appRef);
    ASSERT_EQ(original.size(), 1);

    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "binary" }), &prepared));
    ASSERT_EQ(prepared.size(), 1);
    ASSERT_NE(prepared.front().commit, original.front().commit);
    const auto active = repo->getActiveView(*appRef);
    ASSERT_EQ(active.size(), 1);
    EXPECT_EQ(active.front().commit, original.front().commit);

    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, prepared));
    const auto replaced = repo->getActiveView(*appRef);
    ASSERT_EQ(replaced.size(), 1);
    EXPECT_EQ(replaced.front().commit, prepared.front().commit);
}

TEST(LayerSelectionTest, FindsBinaryOrLegacyRuntimeAmongExtraModules)
{
    for (const auto *module : { "binary", "runtime" }) {
        SCOPED_TRACE(module);
        LayerView view(3);
        view[0].info.packageInfoV2Module = "develop";
        view[1].info.packageInfoV2Module = "doc";
        view[2].info.packageInfoV2Module = module;
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cbegin() + 2);

        std::reverse(view.begin(), view.end());
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cbegin());

        view.erase(view.begin());
        EXPECT_EQ(findPrimaryModule(view.cbegin(), view.cend()), view.cend());
    }
}

TEST_F(RealRepoTest, PendingMainCommitDoesNotDisplaceReadyContent)
{
    for (const auto state : { LayerState::CheckingOut, LayerState::Merging }) {
        SCOPED_TRACE(static_cast<int>(state));
        const auto ref =
          importLayer("org.example.pending-" + std::to_string(static_cast<int>(state)),
                      "1.0.0",
                      "app",
                      "runtime",
                      { "files/legacy" });
        ASSERT_TRUE(ref);
        const auto legacy = repo->getLayerItem(*ref).value();
        LayerView prepared;
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "runtime" }), &prepared));
        ASSERT_EQ(prepared.size(), 1);
        prepared.front().state = state;
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        ASSERT_TRUE(cache.updateLayerItems(prepared));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repo->reloadCache());

        const auto selected = repo->getDefaultView(*ref);
        ASSERT_EQ(selected.size(), 1);
        EXPECT_EQ(selected.front().commit, legacy.commit);
        ASSERT_TRUE(repo->activateReference(*ref));
        const auto active = repo->getActiveView(*ref);
        ASSERT_EQ(active.size(), 1);
        EXPECT_EQ(active.front().commit, legacy.commit);
    }
}

TEST_F(RealRepoTest, MultipleReadyMainCommitsRequireAnExplicitActivationView)
{
    const auto ref =
      importLayer("org.example.ambiguous-main", "1.0.0", "app", "binary", { "files/original" });
    ASSERT_TRUE(ref);
    const auto sources = moduleSources(*ref, { "binary" });
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto previous = repo->getLayerItem(*ref).value();
    std::ofstream(sources.front().directory.path() / "files/replacement") << "new main";
    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(sources, &prepared));
    ASSERT_EQ(prepared.size(), 1);
    ASSERT_NE(prepared.front().commit, previous.commit);
    const auto selected = repo->getDefaultView(*ref);
    ASSERT_EQ(selected.size(), 1);
    EXPECT_EQ(selected.front().commit, prepared.front().commit);

    auto ambiguous = repo->activateReference(*ref);
    ASSERT_FALSE(ambiguous);
    EXPECT_THAT(ambiguous.error().message(), testing::HasSubstr("multiple Ready commits"));
    EXPECT_TRUE(repo->getActiveView(*ref).empty());
    ASSERT_TRUE(repo->activateReference(*ref, std::nullopt, prepared));
    const auto active = repo->getActiveView(*ref);
    ASSERT_EQ(active.size(), 1);
    EXPECT_EQ(active.front().commit, prepared.front().commit);
}

TEST_F(RealRepoTest, RemovingExtraModulesPreservesTheActiveMainCommit)
{
    const auto ref =
      importLayer("org.example.active-legacy", "1.0.0", "app", "runtime", { "files/legacy" });
    ASSERT_TRUE(ref);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "locale", "doc" })));
    ASSERT_TRUE(repo->activateReference(*ref));
    const auto legacy = repo->getLayerItem(*ref).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "runtime" })));
    const auto before = repo->getDefaultView(*ref);
    const auto oldPrimary = findPrimaryModule(before.begin(), before.end());
    ASSERT_NE(oldPrimary, before.end());
    EXPECT_EQ(oldPrimary->commit, legacy.commit);

    auto removed = repo->remove(*ref, { "locale" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();
    const auto active = repo->getActiveView(*ref);
    ASSERT_EQ(active.size(), 2);
    const auto primary = findPrimaryModule(active.begin(), active.end());
    ASSERT_NE(primary, active.end());
    EXPECT_EQ(primary->commit, legacy.commit);
    auto directory = repo->getMergedModuleDir(*ref);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/legacy"));
    EXPECT_TRUE(fs::exists(directory->path() / "files/doc"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/runtime"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/locale"));
}

TEST_F(RealRepoTest, ImportReplacesLegacyMainCommitAndKeepsUnchangedExtras)
{
    auto ref = importLayer("org.example.legacy", "1.0.0", "app", "runtime", { "files/legacy" });
    ASSERT_TRUE(ref);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "develop" })));
    ASSERT_TRUE(repo->activateReference(*ref));
    const auto oldMain = repo->getLayerItem(*ref).value();
    const auto oldDevelop = repo->getLayerItem(*ref, "develop").value();

    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*ref, { "runtime" }), &prepared));
    ASSERT_EQ(prepared.size(), 2);
    EXPECT_THAT(prepared, testing::Contains(testing::Field(&LayerItem::commit, oldDevelop.commit)));
    EXPECT_THAT(
      prepared,
      testing::Not(testing::Contains(testing::Field(&LayerItem::commit, oldMain.commit))));
    EXPECT_THAT(repo->getActiveView(*ref),
                testing::Contains(testing::Field(&LayerItem::commit, oldMain.commit)));

    ASSERT_TRUE(repo->activateReference(*ref, std::nullopt, prepared));
    EXPECT_EQ(repo->getLayerItem(*ref)->info.packageInfoV2Module, "runtime");
    EXPECT_THAT(repo->getActiveView(*ref),
                testing::Contains(testing::Field(&LayerItem::commit, oldDevelop.commit)));
    EXPECT_FALSE(
      repo::isReady(repo->getLayerItemByCommit(*ref, "runtime", oldMain.commit).value()));
}

TEST_F(RealRepoTest, PullReusesReadyLayersIncludingLegacyMainModule)
{
    auto legacyRef =
      importLayer("org.example.legacy", "1.0.0", "runtime", "runtime", { "files/legacy" });
    ASSERT_TRUE(legacyRef);

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "Ready layers must not re-export";

    for (const auto &ref : { *appRef, *legacyRef }) {
        auto original = repo->getLayerItem(ref);
        ASSERT_TRUE(original);
        const auto layerPath = repoRoot / "layers" / original->commit;
        const auto timestamp = fs::last_write_time(layerPath);

        service::Task task;
        // This remote does not exist: success requires reusing the local Ready layer.
        package::ReferenceWithRepo requested{ .repo = { .name = "unconfigured" },
                                              .reference = ref };
        const std::vector<std::string> modules = ref == *legacyRef
          ? std::vector<std::string>{ "binary", "runtime", "binary" }
          : std::vector<std::string>{ "binary", "binary" };
        repo::ModuleSources remoteSources;
        for (const auto &module : modules) {
            remoteSources.emplace(module, requested.repo);
        }
        LayerView view;
        auto result =
          repo->prepareModules(task, requested.reference, modules, remoteSources, &view);
        ASSERT_TRUE(result) << result.error().message();
        ASSERT_EQ(view.size(), 1);
        EXPECT_EQ(view.front().commit, original->commit);
        auto reused = repo->getLayerItem(ref);
        ASSERT_TRUE(reused);
        EXPECT_EQ(reused->commit, original->commit);
        EXPECT_TRUE(isReady(*reused));
        EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
        EXPECT_EQ(repo->getRefItems(ref).size(), 1);
    }
}

TEST_F(RealRepoTest, RestoringDeletedReadyModulesReusesContentAndRequiresActivation)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    const auto layerPath = repoRoot / "layers" / original->commit;
    const auto timestamp = fs::last_write_time(layerPath);

    ASSERT_TRUE(repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred));
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block re-publication";
    service::Task task;
    package::ReferenceWithRepo requested{ .repo = { .name = "unconfigured" },
                                          .reference = *appRef };
    ASSERT_TRUE(
      repo->prepareModules(task,
                           requested.reference,
                           { "binary", "locale" },
                           { { "binary", requested.repo }, { "locale", requested.repo } }));
    auto reused = repo->getLayerItem(*appRef);
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused->commit, original->commit);
    EXPECT_TRUE(isReady(*reused));
    EXPECT_FALSE(reused->active.value_or(false));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(isReady(repo->getLayerItem(*appRef, "locale").value()));
    EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
    std::vector<std::string> modules;
    auto selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "locale"));
    EXPECT_TRUE(fs::exists(selected->path() / "files/locale"));

    EXPECT_FALSE(repo->activateReference(*appRef));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(isReady(repo->getLayerItem(*appRef).value()));

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->activateReference(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_EQ(fs::last_write_time(layerPath), timestamp);
}

class RealRepoInstallMock : public OSTreeRepo
{
public:
    explicit RealRepoInstallMock(const fs::path &path)
        : OSTreeRepo(path)
    {
    }

    using OSTreeRepo::openExisting;
    MOCK_METHOD(utils::error::Result<RemotePackages>,
                matchRemoteByPriority,
                (const FuzzyReference &, const std::optional<Repo> &),
                (override, const, noexcept));

    utils::error::Result<RemotePackages> matchRemoteReferenceByPriority(
      const Reference &ref, const std::optional<Repo> &remote) const noexcept override
    {
        LINGLONG_TRACE("match an exact test reference");
        auto fuzzy = FuzzyReference::parse(ref.toString());
        if (!fuzzy) {
            return LINGLONG_ERR(fuzzy);
        }
        return matchRemoteByPriority(*fuzzy, remote);
    }

protected:
    utils::error::Result<bool> shouldExportSignData() const noexcept override { return true; }
};

TEST_F(RealRepoTest, PreparingAnActiveViewRepairsItsDirectoryWithoutClearingOwnership)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto active = repo->getActiveView(*appRef);
    const auto directory = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_GT(fs::remove_all(directory), 0);

    service::Task task;
    LayerView prepared;
    auto result = repo->prepareModules(task, *appRef, { "binary" }, {}, &prepared);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(prepared.size(), 2);
    EXPECT_TRUE(repo->hasActiveView(*appRef, active));
    EXPECT_EQ(repo->getActiveView(*appRef).size(), 2);
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), directory);
    EXPECT_TRUE(repo->hasViewDirectory(*appRef, active));
}

TEST_F(RealRepoTest, ReinstallRepairsTheCompleteActiveViewWithoutAddingOtherReadyModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto active = repo->getActiveView(*appRef);
    const auto directory = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_EQ(active.size(), 2);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto records = readCache().at("merged");
    for (const auto &merged : records) {
        if (merged.at("name") == appRef->toString()) {
            fs::remove_all(repoRoot / "merged" / merged.at("id").get<std::string>());
        }
    }
    EXPECT_EQ(repo->getActiveView(*appRef).size(), 2);
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 2);
    EXPECT_FALSE(repo->hasViewDirectory(*appRef, active));
    EXPECT_EQ(repo->getUsableView(*appRef).size(), 1);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->hasViewDirectory(*appRef, active));
    EXPECT_EQ(repository->getActiveView(*appRef).size(), 2);
    EXPECT_EQ(repository->getMergedModuleDir(*appRef)->path(), directory);
    EXPECT_TRUE(fs::exists(directory / "files/locale"));
    EXPECT_FALSE(fs::exists(directory / "files/develop"));
}

TEST_F(RealRepoTest, ReinstallBuildsAReadyViewWithoutAnActiveOrMergedRecord)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    auto document = readCache();
    auto &merged = document["merged"];
    merged.erase(std::remove_if(merged.begin(),
                                merged.end(),
                                [&](const auto &record) {
                                    return record.at("name") == appRef->toString();
                                }),
                 merged.end());
    std::ofstream(repoRoot / "states.json") << document.dump();
    ASSERT_TRUE(repo->reloadCache());
    const auto view = repo->getDefaultView(*appRef);
    ASSERT_EQ(view.size(), 2);
    EXPECT_TRUE(repo->getActiveView(*appRef).empty());
    EXPECT_FALSE(repo->hasViewDirectory(*appRef, view));
    std::vector<std::string> modules;
    ASSERT_TRUE(repo->getMergedModuleDir(*appRef, &modules));
    EXPECT_THAT(modules, testing::ElementsAre("binary"));

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->hasViewDirectory(*appRef, view));
    EXPECT_EQ(repository->getActiveView(*appRef).size(), 2);
    auto directory = repository->getMergedModuleDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/locale"));
}

TEST_F(RealRepoTest, InstallingANewerVersionInheritsModulesFromAMissingActiveMerge)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto directory = repo->getMergedModuleDir(*appRef)->path();
    const auto newer = Reference::parse("stable:" + appRef->id + "/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary", "locale" })));
    ASSERT_GT(fs::remove_all(directory), 0);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(newer.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_EQ(repository->getActiveView(newer).size(), 2);
    auto selected = repository->getMergedModuleDir(newer);
    ASSERT_TRUE(selected);
    EXPECT_TRUE(fs::exists(selected->path() / "files/locale"));
}

TEST_F(RealRepoTest, SameVersionUpdateRepairsAMissingActiveMerge)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    const auto active = repo->getActiveView(*runtimeRef);
    const auto directory = repo->getMergedModuleDir(*runtimeRef)->path();
    const auto info = repo->getLayerItem(*runtimeRef)->info;
    ASSERT_GT(fs::remove_all(directory), 0);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .Times(2)
      .WillRepeatedly([&](auto &&...) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(), { info });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto fuzzy = FuzzyReference::parse(runtimeRef->toString()).value();
    std::optional<Reference> local = *runtimeRef;
    auto selected = manager.needToUpgrade(fuzzy, local, false);
    ASSERT_TRUE(selected) << selected.error().message();
    ASSERT_TRUE(selected->has_value());
    const auto &group = selected->value();
    EXPECT_THAT(group.modules, testing::UnorderedElementsAre("binary", "develop"));
    service::Task task;
    auto installed = manager.installRef(task, group.reference, group.modules, group.sources);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->hasViewDirectory(*runtimeRef, active));
    EXPECT_EQ(repository->getMergedModuleDir(*runtimeRef)->path(), directory);
    auto repeated = manager.needToUpgrade(fuzzy, local, false);
    ASSERT_TRUE(repeated);
    EXPECT_FALSE(repeated->has_value());
}

TEST_F(RealRepoTest, PublicationRetryCleansUpThePreviousVersionAndItsExclusiveEntries)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldEntry = repoRoot / "entries/share/applications/old-version-only.desktop";
    fs::create_directories(oldEntry.parent_path());
    fs::create_symlink(repoRoot / "layers" / old.commit
                         / "files/share/applications/com.example.app.desktop",
                       oldEntry);
    auto newer = importLayer(appRef->id, "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);
    ASSERT_TRUE(repo->hasActiveView(*appRef));

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto install = [&]() {
        auto action =
          service::RefInstallationAction::create(FuzzyReference::parse(newer->toString()).value(),
                                                 { "binary" },
                                                 manager,
                                                 *repository,
                                                 { .noAutoPrune = true, .skipInteraction = true },
                                                 std::nullopt);
        service::PackageTask task({});
        return action->doAction(task);
    };

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt publication after clearing Active";
    ASSERT_FALSE(install());
    EXPECT_FALSE(repository->hasActiveView(*appRef));
    EXPECT_FALSE(repository->hasActiveView(*newer));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(fs::is_symlink(oldEntry));
    auto installed = install();
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->hasActiveView(*newer));
    EXPECT_FALSE(fs::is_symlink(oldEntry));
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
}

TEST_F(RealRepoTest, OtherVersionCleanupPreservesRunningContentAndPendingVersions)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto old = repo->getLayerItem(*appRef).value();
    const auto oldEntry = repoRoot / "entries/share/applications/old-version-only.desktop";
    fs::create_directories(oldEntry.parent_path());
    fs::create_symlink(repoRoot / "layers" / old.commit
                         / "files/share/applications/com.example.app.desktop",
                       oldEntry);
    auto newer = importLayer(appRef->id, "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);
    ASSERT_TRUE(repo->activateReference(*newer, *appRef));

    auto pendingRef = importLayer(appRef->id, "3.0.0", "app", "binary", { "files/pending" });
    ASSERT_TRUE(pendingRef);
    auto pending = repo->getLayerItem(*pendingRef).value();
    pending.state = LayerState::Merging;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ pending }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(repo->reloadCache());

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    api::types::v1::ContainerProcessStateInfo container;
    container.app = appRef->toString();
    manager.containers = { container };

    auto cleaned = manager.cleanupOtherAppVersions(*newer);
    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_TRUE(*cleaned);
    EXPECT_TRUE(repository->hasActiveView(*newer));
    EXPECT_FALSE(repository->hasActiveView(*appRef));
    EXPECT_FALSE(fs::is_symlink(oldEntry));
    auto retired = repository->getLayerItem(*appRef);
    ASSERT_TRUE(retired);
    EXPECT_TRUE(retired->deleted.value_or(false));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / old.commit));
    auto retained = repository->getLayerItem(*pendingRef);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->state, LayerState::Merging);
    EXPECT_FALSE(retained->deleted.value_or(false));
}

TEST_F(RealRepoTest, MissingInheritedModulesDoNotRequireARemoteTargetForLocalContent)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto newer = importLayer(appRef->id, "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(testing::Return(RemotePackages{}));
    ImportPackageManager manager(std::move(mock), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(newer->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->isReferenceActive(*newer));
    EXPECT_FALSE(repository->getLayerItem(*newer, "locale"));
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
}

TEST_F(RealRepoTest, PendingLocalModulesResumeWithoutRemoteLookupAndRunHooks)
{
    class PackageManagerWithHooks : public service::PackageManager
    {
    public:
        using PackageManager::PackageManager;
        std::vector<std::string> hooks;

        utils::error::Result<void> executePostInstallHooks(const Reference &ref) noexcept override
        {
            hooks.push_back(ref.toString());
            return LINGLONG_OK;
        }
    };

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    const auto primary = repo->getLayerItem(*runtimeRef).value();
    const auto develop = repo->getLayerItem(*runtimeRef, "develop").value();
    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    PackageManagerWithHooks manager(std::move(mock), nullptr, nullptr);

    for (const auto state : { LayerState::CheckingOut, LayerState::Merging }) {
        SCOPED_TRACE(static_cast<int>(state));
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        auto pending = develop;
        pending.state = state;
        ASSERT_TRUE(cache.updateLayerItems({ pending }));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repository->reloadCache());

        auto action = service::RefInstallationAction::create(
          FuzzyReference::parse(runtimeRef->toString()).value(),
          { "develop" },
          manager,
          *repository,
          {},
          std::nullopt);
        service::PackageTask task({});
        auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        const auto restored = repository->getLayerItem(*runtimeRef, "develop");
        ASSERT_TRUE(restored);
        EXPECT_TRUE(isReady(*restored));
        EXPECT_EQ(restored->commit, develop.commit);
        EXPECT_EQ(repository->getLayerItem(*runtimeRef)->commit, primary.commit);
        EXPECT_TRUE(repository->isReferenceActive(*runtimeRef));
    }
    EXPECT_THAT(manager.hooks,
                testing::ElementsAre(runtimeRef->toString(), runtimeRef->toString()));
}

TEST_F(RealRepoTest, RepeatingActiveModulesDoesNotActivateUnrequestedReadyModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "doc" })));
    ASSERT_EQ(repo->getDefaultView(*appRef).size(), 2);
    ASSERT_FALSE(repo->isReferenceActive(*appRef));

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    const auto before = readCache();

    for (const auto &modules : std::vector<std::vector<std::string>>{ { "binary" },
                                                                      { "locale" },
                                                                      { "binary", "locale" } }) {
        SCOPED_TRACE(testing::PrintToString(modules));
        auto action =
          service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                                 modules,
                                                 manager,
                                                 *repository,
                                                 { .skipInteraction = true },
                                                 std::nullopt);
        service::PackageTask task({});
        auto installed = action->doAction(task);
        ASSERT_FALSE(installed);
        EXPECT_EQ(installed.error().code(),
                  static_cast<int>(modules.front() == "locale"
                                     ? utils::error::ErrorCode::AppInstallModuleAlreadyExists
                                     : utils::error::ErrorCode::AppInstallAlreadyInstalled));
        EXPECT_EQ(readCache(), before);
    }

    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "develop" },
                                             manager,
                                             *repository,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_EQ(repository->getDefaultView(*appRef).size(), 3);
    auto directory = repository->getMergedModuleDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/develop"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/doc"));
}

TEST_F(RealRepoTest, UpgradeInheritsOnlyActiveModulesAndSkipsUnavailableInheritedModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    LayerView oldView;
    for (const auto &module : { "binary", "develop", "locale" }) {
        auto item = repo->getLayerItem(*appRef, module);
        ASSERT_TRUE(item);
        oldView.push_back(*item);
    }
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, oldView));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "doc" })));
    ASSERT_TRUE(isReady(*repo->getLayerItem(*appRef, "doc")));

    const auto newer = importLayer("com.example.app", "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);
    // Only develop is already in the target's default view. The old Ready-only doc
    // must not be inherited even though the target repository offers it.
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*newer, { "develop" })));
    ASSERT_EQ(repo->getDefaultView(*newer).size(), 2);

    RemotePackages remote;
    auto binary = repo->getLayerItem(*newer)->info;
    auto doc = binary;
    doc.packageInfoV2Module = "doc";
    auto added = binary;
    added.packageInfoV2Module = "new-module";
    remote.addPackages(makeRepoConfig().repos.front(), { binary, doc, added });

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](const auto &query, const auto &) {
          EXPECT_EQ(query.toString(), newer->toString());
          return utils::error::Result<RemotePackages>{ std::move(remote) };
      });
    ImportPackageManager manager(std::move(mock), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(newer->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();

    EXPECT_FALSE(repository->hasActiveView(*appRef));
    const auto view = repository->getDefaultView(*newer);
    ASSERT_EQ(view.size(), 2);
    EXPECT_THAT(view,
                testing::Contains(
                  testing::Field(&LayerItem::info,
                                 testing::Field(&PackageInfoV2::packageInfoV2Module, "binary"))));
    EXPECT_THAT(view,
                testing::Contains(
                  testing::Field(&LayerItem::info,
                                 testing::Field(&PackageInfoV2::packageInfoV2Module, "develop"))));
    auto directory = repository->getMergedModuleDir(*newer);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/develop"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/doc"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/locale"));
    EXPECT_FALSE(fs::exists(directory->path() / "files/new-module"));
}

TEST_F(RealRepoTest, ReadyExtraModulesWithoutActiveExtendTheDefaultView)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "doc" })));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "develop")));

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "develop" },
                                             manager,
                                             *repository,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();

    EXPECT_TRUE(repository->hasActiveView(*appRef));
    EXPECT_EQ(repository->getDefaultView(*appRef).size(), 3);
    auto directory = repository->getMergedModuleDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(directory->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(directory->path() / "files/doc"));
}

TEST_F(RealRepoTest, ReadyDefaultViewWithoutActiveIsActivatedByInstallingTheMainModule)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_FALSE(repo->hasActiveView(*appRef));
    const auto previous = repo->getMergedModuleDir(*appRef)->path();

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();

    EXPECT_TRUE(repository->hasActiveView(*appRef));
    EXPECT_EQ(repository->getDefaultView(*appRef).size(), 2);
    EXPECT_EQ(repository->getMergedModuleDir(*appRef)->path(), previous);
    EXPECT_TRUE(fs::exists(previous / "files/locale"));
}

TEST_F(RealRepoTest, ReadyFallbackViewIsNotMistakenForTheActiveView)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto activeDirectory = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    fs::rename(activeDirectory, repoRoot / "saved-active-merge");
    const auto fallback = repo->getUsableView(*appRef);
    ASSERT_EQ(fallback.size(), 3);
    const auto active = repo->getActiveView(*appRef);
    ASSERT_EQ(active.size(), 2);
    EXPECT_FALSE(repo->hasViewDirectory(*appRef, active));
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->hasActiveView(*appRef, fallback));
    const auto fallbackDirectory = repo->getMergedModuleDir(*appRef)->path();

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(appRef->toString()).value(),
                                             { "develop" },
                                             manager,
                                             *repository,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();

    EXPECT_TRUE(repository->hasActiveView(*appRef, repository->getDefaultView(*appRef)));
    EXPECT_EQ(repository->getMergedModuleDir(*appRef)->path(), fallbackDirectory);
}

TEST_F(RealRepoTest, ExtraModulesRejectNonDefaultReadyVersionsWithAndWithoutActive)
{
    const auto newer = importLayer("com.example.app", "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);

    for (const bool active : { false, true }) {
        SCOPED_TRACE(active);
        if (active) {
            ASSERT_TRUE(repo->activateReference(*newer));
        }
        auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
        ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
        auto *repository = mock.get();
        EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_)).Times(0);
        service::PackageManager manager(std::move(mock), nullptr, nullptr);
        const auto before = readCache();

        for (const bool force : { false, true }) {
            SCOPED_TRACE(force);
            auto action = service::RefInstallationAction::create(
              FuzzyReference::parse(appRef->toString()).value(),
              { "develop" },
              manager,
              *repository,
              { .force = force, .skipInteraction = true },
              std::nullopt);
            service::PackageTask task({});
            auto installed = action->doAction(task);
            ASSERT_FALSE(installed);
            EXPECT_EQ(installed.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
            EXPECT_THAT(installed.error().message(), testing::HasSubstr("default main module"));
            EXPECT_EQ(readCache(), before);
        }
    }
}

TEST_F(RealRepoTest, EntriesRebuildPreservesSignaturesOfInactiveReadyVersions)
{
    const auto old = importLayer("org.example.signed",
                                 "1.0.0",
                                 "app",
                                 "binary",
                                 { "entries/share/deepin-elf-verify/.elfsign/signature" });
    const auto newer = importLayer("org.example.signed",
                                   "2.0.0",
                                   "app",
                                   "binary",
                                   { "entries/share/deepin-elf-verify/.elfsign/signature" });
    ASSERT_TRUE(old);
    ASSERT_TRUE(newer);
    repo.reset();
    auto reopened = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(reopened->openExisting(makeRepoConfig()));
    repo = std::move(reopened);

    ASSERT_TRUE(repo->activateReference(*old));
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_TRUE(repo->isReferenceActive(*old));
    EXPECT_FALSE(repo->isReferenceActive(*newer));
    for (const auto &ref : { *old, *newer }) {
        const auto item = repo->getLayerItem(ref);
        ASSERT_TRUE(item);
        EXPECT_TRUE(fs::exists(repoRoot / "entries/share/deepin-elf-verify" / item->commit
                               / ".elfsign/signature"));
    }
}

TEST_F(RealRepoTest, UpdateRetriesActivationAfterPublicationFailure)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto source = repoRoot / "new-app-source";
    fs::create_directories(source / "files");
    auto info = repo->getLayerItem(*appRef)->info;
    info.channel = "testing";
    info.version = "2.0.0";
    info.base = runtimeRef->toString();
    std::ofstream(source / "info.json") << nlohmann::json(info).dump();
    std::ofstream(source / "files/new-app") << "new app";
    ASSERT_TRUE(repo->importLayerDir(LayerDir(source)));
    const auto target = Reference::fromPackageInfo(info).value();
    const auto runtimeInfo = repo->getLayerItem(*runtimeRef)->info;

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "fail after clearing Active";
    ASSERT_FALSE(repo->activateReference(target, *appRef));
    ASSERT_FALSE(repo->hasActiveView(target));
    ASSERT_FALSE(repo->hasActiveView(*appRef));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_EQ(repo->listLocalApps()->front().version, "2.0.0");

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .Times(2)
      .WillRepeatedly([&](const FuzzyReference &query, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(),
                               { query.id == target.id ? info : runtimeInfo });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, false, true, manager, *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task({});
    auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_EQ(task.state(), api::types::v1::State::Succeed);
    EXPECT_TRUE(repository->hasActiveView(target))
      << "update reports success without retrying the failed publication";
}

TEST_F(RealRepoTest, UpgradeUpdatesDependenciesWhenTheAppIsOnlyInstalledLocally)
{
    const auto base = importLayer("org.example.base", "1.0.0", "base", "binary", { "files/base" });
    ASSERT_TRUE(base);
    ASSERT_TRUE(repo->activateReference(*base));
    const auto newerBase =
      importLayer("org.example.base", "2.0.0", "base", "binary", { "files/new-base" });
    ASSERT_TRUE(newerBase);
    ASSERT_FALSE(repo->hasActiveView(*newerBase));

    auto app = repo->getLayerItem(*appRef)->info;
    app.base = base->id;
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream{ source / "info.json" } << nlohmann::json(app).dump();
    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDir(LayerDir(source), {}, &prepared));
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, prepared));
    ASSERT_EQ(prepared.size(), 1);

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    const auto remoteBase = repo->getLayerItem(*newerBase)->info;
    EXPECT_CALL(*repository,
                matchRemoteByPriority(testing::Field(&FuzzyReference::id, app.id), testing::_))
      .WillOnce([](const auto &, const auto &) {
          return utils::error::Result<RemotePackages>{ RemotePackages{} };
      });
    EXPECT_CALL(*repository,
                matchRemoteByPriority(testing::Field(&FuzzyReference::id, base->id), testing::_))
      .WillOnce([&](const auto &, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(), { remoteBase });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, false, true, manager, *repository);
    ASSERT_TRUE(action->prepare());

    service::PackageTask task({});
    const auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_TRUE(repository->hasActiveView(*newerBase));
    EXPECT_TRUE(repository->hasActiveView(*appRef, prepared));
}

TEST_F(RealRepoTest, UpdateCompletesLocallyPendingModulesMissingFromRemote)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto target = Reference::parse("stable:" + appRef->id + "/2.0.0/x86_64").value();
    auto sources = moduleSources(target, { "binary" });
    auto binary = repo->getLayerItem(*appRef)->info;
    binary.version = target.version.toString();
    binary.base = runtimeRef->toString();
    std::ofstream(sources.front().directory.path() / "info.json") << nlohmann::json(binary).dump();
    ASSERT_TRUE(repo->importLayerDirs(sources));

    sources = moduleSources(target, { "locale" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt preparation";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_EQ(repo->getLayerItem(target, "locale")->state, LayerState::Merging);
    const auto runtimeInfo = repo->getLayerItem(*runtimeRef)->info;

    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .Times(2)
      .WillRepeatedly([&](const FuzzyReference &query, const auto &) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(),
                               { query.id == target.id ? binary : runtimeInfo });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    auto action = service::PackageUpdateAction::create({}, false, true, manager, *repository);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task({});
    auto updated = action->doAction(task);
    ASSERT_TRUE(updated) << updated.error().message();
    EXPECT_EQ(task.state(), api::types::v1::State::Succeed);
    EXPECT_EQ(repository->getLayerItem(target, "locale")->state, LayerState::Ready);
    const auto active = repository->getActiveView(target);
    ASSERT_EQ(active.size(), 2);
    EXPECT_TRUE(repository->hasActiveView(target, active));
    EXPECT_FALSE(repository->getLayerItem(*appRef));
}

TEST_F(RealRepoTest, UpgradeInheritsOnlyTheDefaultViewModules)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(isReady(*repo->getLayerItem(*appRef, "develop")));
    ASSERT_EQ(repo->getDefaultView(*appRef).size(), 2);
    auto binary = repo->getLayerItem(*appRef)->info;
    binary.version = "2.0.0";
    auto locale = binary;
    locale.packageInfoV2Module = "locale";
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    auto owner = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(owner->openExisting(makeRepoConfig()));
    auto *repository = owner.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce([&](auto &&...) {
          RemotePackages packages;
          packages.addPackages(makeRepoConfig().repos.front(), { binary, locale, develop });
          return utils::error::Result<RemotePackages>{ std::move(packages) };
      });
    ImportPackageManager manager(std::move(owner), repoRoot / "running.lock");
    std::optional<Reference> local = *appRef;
    auto selected = manager.needToUpgrade(
      FuzzyReference::create(appRef->channel, appRef->id, std::nullopt, appRef->arch).value(),
      local);
    ASSERT_TRUE(selected) << selected.error().message();
    ASSERT_TRUE(selected->has_value());
    EXPECT_THAT(selected->value().modules, testing::ElementsAre("binary", "locale"));
}

TEST_F(RealRepoTest, UpgradeOnlyInheritsReadyModules)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto binary = repo->getLayerItem(*appRef)->info;
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "info.json") << nlohmann::json(develop).dump();
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block new module export";
    EXPECT_FALSE(repo->importLayerDir(LayerDir(source)));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    auto newer = importLayer("com.example.app", "2.0.0", "app", "binary", { "files/binary" });
    ASSERT_TRUE(newer);
    const auto &newerRef = *newer;
    auto sources = moduleSources(newerRef, { "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block target module export";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    EXPECT_EQ(repo->getModuleList(*appRef), (std::vector<std::string>{ "binary" }));
    EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->state, LayerState::Merging);
    EXPECT_EQ(repo->getLayerItem(newerRef, "develop")->state, LayerState::Merging);

    auto mock = std::make_unique<RealRepoInstallMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    auto *repository = mock.get();
    EXPECT_CALL(*repository, matchRemoteByPriority(::testing::_, ::testing::_))
      .Times(2)
      .WillRepeatedly([&](const auto &, const auto &) {
          RemotePackages remote;
          remote.addPackages(makeRepoConfig().repos.front(), { binary, develop });
          return utils::error::Result<RemotePackages>{ std::move(remote) };
      });
    service::PackageManager manager(std::move(mock), nullptr, nullptr);
    auto fuzzy = FuzzyReference::parse("stable:com.example.app").value();
    std::optional<Reference> local{ *appRef };
    auto sameVersion = manager.needToUpgrade(fuzzy, local, true);
    ASSERT_TRUE(sameVersion);
    EXPECT_FALSE(sameVersion->has_value());

    binary.version = newerRef.version.toString();
    develop.version = binary.version;
    auto upgrade = manager.needToUpgrade(fuzzy, local, true);
    ASSERT_TRUE(upgrade);
    ASSERT_TRUE(upgrade->has_value());
    EXPECT_EQ(upgrade->value().reference, newerRef);
    EXPECT_THAT(upgrade->value().modules, ::testing::ElementsAre("binary"));
}

TEST_F(RealRepoTest, ActivationOnlyChangesTheCurrentAndExplicitlyReplacedReferences)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    for (const std::string kind : { "app", "runtime" }) {
        SCOPED_TRACE(kind);
        const auto id = "org.example.active." + kind;
        const auto first = Reference::parse("stable:" + id + "/1.0.0/x86_64").value();
        const auto second = Reference::parse("stable:" + id + "/2.0.0/x86_64").value();
        const auto channel = Reference::parse("other:" + id + "/1.0.0/x86_64").value();
        const auto arch = Reference::parse("stable:" + id + "/2.0.0/arm64").value();
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(first, { "binary", "locale" }, kind)));
        for (const auto &ref : { second, channel, arch }) {
            ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" }, kind)));
        }

        ASSERT_TRUE(repo->activateReference(first));
        const auto firstMerge = repo->getMergedModuleDir(first)->path().filename().string();
        ASSERT_TRUE(repo->activateReference(arch));
        ASSERT_TRUE(repo->activateReference(second));
        EXPECT_TRUE(repo->isReferenceActive(first));
        EXPECT_TRUE(repo->hasActiveView(first));
        EXPECT_TRUE(repo->isReferenceActive(second));
        EXPECT_TRUE(repo->isReferenceActive(arch));
        ASSERT_TRUE(repo->activateReference(second, first));
        EXPECT_FALSE(repo->hasActiveView(first));
        EXPECT_TRUE(isReady(*repo->getLayerItem(first)));
        EXPECT_TRUE(fs::exists(repoRoot / "merged" / firstMerge));
        ASSERT_TRUE(repo->activateReference(channel, second));
        EXPECT_FALSE(repo->isReferenceActive(first));
        EXPECT_FALSE(repo->isReferenceActive(second));
        EXPECT_TRUE(repo->isReferenceActive(channel));
        EXPECT_TRUE(repo->isReferenceActive(arch));
        EXPECT_TRUE(repo->isReferenceActive(*appRef));

        const auto generations = readCache().at("merged");
        auto previous = std::find_if(generations.begin(), generations.end(), [&](const auto &item) {
            return item.at("id") == firstMerge;
        });
        ASSERT_NE(previous, generations.end());
        EXPECT_FALSE(previous->value("deleted", false));
        EXPECT_FALSE(previous->value("active", false));

        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened);
        repo = std::move(*reopened);
        EXPECT_FALSE(repo->isReferenceActive(first));
        EXPECT_TRUE(repo->isReferenceActive(channel));
        EXPECT_TRUE(repo->isReferenceActive(arch));
        EXPECT_TRUE(repo->isReferenceActive(*appRef));
    }
}

TEST_F(RealRepoTest, ActivationCommitsOwnershipAndRetirementTogetherIncludingPendingViews)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "locale" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    const auto previousPath = repo->getMergedModuleDir(*runtimeRef)->path();
    const auto previousID = previousPath.filename().string();

    auto developSources = moduleSources(*runtimeRef, { "develop" }, "runtime");
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt before the new view is activated";
    EXPECT_FALSE(repo->importLayerDirs(developSources));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    auto develop = repo->getLayerItem(*runtimeRef, "develop").value();
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    // Simulate interruption after Ready was saved, before non-app activation.
    develop.state = LayerState::Ready;
    ASSERT_TRUE(cache.updateLayerItems({ develop }));
    ASSERT_TRUE(cache.commit());
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_TRUE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));

    auto docSources = moduleSources(*runtimeRef, { "doc" }, "runtime");
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "leave a larger view pending";
    EXPECT_FALSE(repo->importLayerDirs(docSources));
    service::Task prepare;
    EXPECT_FALSE(repo->prepareModules(prepare, *runtimeRef, { "develop", "doc" }, {}));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_EQ(repo->getLayerItem(*runtimeRef, "doc")->state, LayerState::Merging);

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto unrelatedID = repo->getMergedModuleDir(*appRef)->path().filename().string();
    const auto original = readCache();
    const auto blocker = repoRoot / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    EXPECT_FALSE(repo->activateReference(*runtimeRef));
    EXPECT_EQ(readCache(), original);
    EXPECT_TRUE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    const auto generations = readCache().at("merged");
    const auto docCommit = repo->getLayerItem(*runtimeRef, "doc")->commit;
    std::string pendingID;
    for (const auto &item : generations) {
        if (item.at("id") == previousID) {
            EXPECT_TRUE(item.value("deleted", false));
            EXPECT_FALSE(item.value("active", false));
        } else if (item.at("id") == unrelatedID) {
            const auto &before = original.at("merged");
            auto unchanged = std::find_if(before.begin(), before.end(), [&](const auto &candidate) {
                return candidate.at("id") == unrelatedID;
            });
            ASSERT_NE(unchanged, before.end());
            EXPECT_EQ(item, *unchanged);
        } else if (std::find(item.at("commits").begin(), item.at("commits").end(), docCommit)
                   != item.at("commits").end()) {
            if (item.at("commits").size() == 4) {
                pendingID = item.at("id").get<std::string>();
            }
            EXPECT_TRUE(item.value("deleted", false));
            EXPECT_FALSE(item.value("active", false));
        } else {
            EXPECT_EQ(item.at("commits").size(), 3);
            EXPECT_FALSE(item.value("deleted", false));
            EXPECT_TRUE(item.value("active", false));
        }
    }
    ASSERT_FALSE(pendingID.empty());
    const auto pendingPath = repoRoot / "merged" / pendingID;
    EXPECT_TRUE(fs::exists(previousPath));
    EXPECT_TRUE(fs::exists(pendingPath));
    ASSERT_TRUE(repo->collectMerged({ runtimeRef->toString() }));
    EXPECT_TRUE(fs::exists(previousPath));
    EXPECT_TRUE(fs::exists(pendingPath));
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(previousPath));
    EXPECT_FALSE(fs::exists(pendingPath));
    EXPECT_EQ(repo->getLayerItem(*runtimeRef, "doc")->state, LayerState::Merging);

    service::Task task;
    package::ReferenceWithRepo requested{ .repo = { .name = "unconfigured" },
                                          .reference = *runtimeRef };
    ASSERT_TRUE(
      repo->prepareModules(task, requested.reference, { "doc" }, { { "doc", requested.repo } }));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*runtimeRef, "doc")));
    EXPECT_TRUE(fs::exists(pendingPath));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), pendingPath);
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
}

TEST_F(RealRepoTest, CollectionRetiresPendingMergesAndRetryReusesUncollectedContent)
{
    auto sources = moduleSources(*runtimeRef, { "locale" }, "runtime");
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt module preparation";
    EXPECT_FALSE(repo->importLayerDirs(sources));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    EXPECT_EQ(repo->getLayerItem(*runtimeRef, "locale")->state, LayerState::Merging);
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    const auto generations = readCache().at("merged");
    ASSERT_EQ(generations.size(), 1);
    const auto pendingID = generations.front().at("id").get<std::string>();
    const auto pendingPath = repoRoot / "merged" / pendingID;
    const auto timestamp = fs::last_write_time(pendingPath);

    ASSERT_TRUE(repo->collectMerged({ runtimeRef->toString() }));
    EXPECT_TRUE(readCache().at("merged").front().value("deleted", false));
    EXPECT_TRUE(fs::exists(pendingPath));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));

    service::Task task;
    package::ReferenceWithRepo requested{ .repo = { .name = "unconfigured" },
                                          .reference = *runtimeRef };
    ASSERT_TRUE(repo->prepareModules(task,
                                     requested.reference,
                                     { "locale" },
                                     { { "locale", requested.repo } }));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*runtimeRef, "locale")));
    EXPECT_FALSE(readCache().at("merged").front().value("deleted", false));
    EXPECT_EQ(fs::last_write_time(pendingPath), timestamp);
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));

    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), pendingPath);
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_TRUE(fs::exists(pendingPath));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
}

TEST_F(RealRepoTest, ActiveModuleViewSurvivesPreparationAndFailedPublicationBecomesUnknown)
{
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    ASSERT_TRUE(repo->activateReference(*appRef));
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    const auto binary = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(binary.active.value_or(false));

    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), repoRoot / "layers" / binary.commit);
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto previous = repo->getMergedModuleDir(*appRef)->path();
    EXPECT_FALSE(repo->getLayerItem(*appRef)->active.value_or(false));

    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "develop")));
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), previous);
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_TRUE(fs::exists(previous));

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "fail after clearing active";
    EXPECT_FALSE(repo->activateReference(*appRef));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    const auto fallback = repo->getMergedModuleDir(*appRef)->path();
    EXPECT_NE(fallback, previous);
    EXPECT_TRUE(fs::exists(fallback / "files/develop"));
    std::ifstream input(repoRoot / "states.json");
    const auto unknown = nlohmann::json::parse(input);
    for (const auto &merged : unknown.at("merged")) {
        EXPECT_FALSE(merged.value("active", false));
    }

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->activateReference(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), fallback);
    ASSERT_TRUE(repo->collectMerged({ appRef->toString() }));
    EXPECT_TRUE(fs::exists(previous));
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(previous));
    EXPECT_TRUE(fs::exists(fallback));
}

TEST_F(RealRepoTest, ActiveOrderingUsesAllReadyModulesWhenQuerySelectsOnlyOneModule)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    // The Active main layer remains usable while a larger Ready view awaits publication.
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));

    auto newer = importLayer("com.example.app", "2.0.0", "app", "binary", { "files/newer" });
    ASSERT_TRUE(newer);
    auto binaryQuery = repoCacheQuery{ .id = appRef->id,
                                       .module = "binary",
                                       .deleted = false,
                                       .state = LayerState::Ready };
    auto ordered = repo->listLocalBy(binaryQuery, true);
    ASSERT_TRUE(ordered);
    ASSERT_EQ(ordered->size(), 2);
    EXPECT_EQ(ordered->front().info.version, appRef->version.toString());
    auto byVersion = repo->listLocalBy(binaryQuery);
    ASSERT_TRUE(byVersion);
    EXPECT_EQ(byVersion->front().info.version, newer->version.toString());

    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    ASSERT_TRUE(
      importLayer("com.example.app", "2.0.0", "app", "develop", { "files/newer-develop" }));
    // The Active {binary, locale} view is still valid; develop is Ready but unpublished.
    EXPECT_TRUE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    for (const auto &module : { "binary", "develop" }) {
        auto query = binaryQuery;
        query.module = module;
        ordered = repo->listLocalBy(query, true);
        ASSERT_TRUE(ordered);
        ASSERT_EQ(ordered->size(), 2);
        EXPECT_EQ(ordered->front().info.version, appRef->version.toString());
    }

    // An Active record referencing a layer that is no longer Ready is unusable.
    auto locale = repo->getLayerItem(*appRef, "locale").value();
    locale.deleted = true;
    locale.state = LayerState::Removing;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ locale }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.findActiveMerged(appRef->toString()));
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    ordered = repo->listLocalBy(binaryQuery, true);
    ASSERT_TRUE(ordered);
    EXPECT_EQ(ordered->front().info.version, newer->version.toString());
}

TEST_F(RealRepoTest, RuntimeModuleSelectionKeepsActiveViewUntilReadyModulesAreExplicitlyRequested)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto activeDir = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    EXPECT_THAT(repo->getModuleList(*appRef), testing::ElementsAre("binary", "develop", "locale"));
    std::vector<std::string> selectedModules{ "stale" };
    ASSERT_TRUE(repo->getMergedModuleDir(*appRef, &selectedModules));
    EXPECT_THAT(selectedModules, testing::ElementsAre("binary", "locale"));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));

    auto layer = runtime::UnresolvedLayer::create(*appRef, *repo);
    ASSERT_TRUE(layer);
    auto resolved = layer->resolve(*repo);
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->getLayerDir().path(), activeDir);

    resolved = layer->resolve(*repo, std::nullopt, std::vector<std::string>{ "develop" });
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->getLayerDir().path(), activeDir);
    resolved = layer->resolve(*repo, std::vector<std::string>{ "locale", "binary" });
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->getLayerDir().path(), activeDir);

    resolved = layer->resolve(*repo,
                              std::vector<std::string>{ "binary", "locale", "develop" },
                              std::nullopt,
                              true);
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_NE(resolved->getLayerDir().path(), activeDir);
    EXPECT_TRUE(fs::exists(resolved->getLayerDir().path() / "files/develop"));
    ASSERT_TRUE(repo->getMergedModuleDir(*appRef, &selectedModules));
    EXPECT_THAT(selectedModules, testing::ElementsAre("binary", "locale"));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), activeDir);
}

TEST_F(RealRepoTest, MergedDirectoryReportsTheModulesOfTheSelectedView)
{
    std::vector<std::string> modules{ "stale" };
    const auto main = repo->getLayerItem(*appRef).value();
    auto selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_EQ(selected->path(), repoRoot / "layers" / main.commit);
    EXPECT_THAT(modules, testing::ElementsAre("binary"));

    // An Active main layer takes precedence over a larger, unpublished candidate.
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_EQ(selected->path(), repoRoot / "layers" / main.commit);
    EXPECT_THAT(modules, testing::ElementsAre("binary"));

    ASSERT_TRUE(repo->activateReference(*appRef));
    selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_NE(selected->path(), repoRoot / "layers" / main.commit);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "locale"));
}

TEST_F(RealRepoTest, RuntimeExclusionsUseTheSelectedFallbackMergeInsteadOfAllReadyModules)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    const auto smaller = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    const auto larger = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_NE(smaller, larger);
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    fs::rename(larger, repoRoot / "saved-merge");

    std::vector<std::string> modules;
    const auto selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_EQ(selected->path(), smaller);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "locale"));
    EXPECT_THAT(repo->getModuleList(*appRef), testing::ElementsAre("binary", "develop", "locale"));
    const auto defaultView = repo->getDefaultView(*appRef);
    ASSERT_EQ(defaultView.size(), 3);
    EXPECT_THAT(defaultView,
                testing::Contains(
                  testing::Field(&LayerItem::info,
                                 testing::Field(&PackageInfoV2::packageInfoV2Module, "develop"))));
    EXPECT_EQ(repo->getUsableView(*appRef).size(), 2);

    auto layer = runtime::UnresolvedLayer::create(*appRef, *repo);
    ASSERT_TRUE(layer);
    auto resolved = layer->resolve(*repo);
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->getLayerDir().path(), smaller);
    resolved = layer->resolve(*repo, std::nullopt, std::vector<std::string>{ "develop" });
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->getLayerDir().path(), smaller);
    resolved = layer->resolve(*repo,
                              std::vector<std::string>{ "binary", "locale", "develop" },
                              std::nullopt,
                              true);
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_NE(resolved->getLayerDir().path(), smaller);
    EXPECT_TRUE(fs::exists(resolved->getLayerDir().path() / "files/develop"));

    fs::rename(repoRoot / "saved-merge", larger);
}

TEST_F(RealRepoTest, ReadOnlyResolutionReusesExactViewsAndRequiresPermissionToRecreateThem)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    const auto selected = repo->getDefaultView(*runtimeRef);
    const auto selectedDir = repo->getMergedModuleDir(*runtimeRef)->path();
    std::map<std::string, std::string> commits;
    for (const auto &item : selected) {
        commits.emplace(item.info.packageInfoV2Module, item.commit);
    }

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "locale" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    auto layer = runtime::UnresolvedLayer::create(*runtimeRef, *repo);
    ASSERT_TRUE(layer);
    const std::vector<std::string> modules{ "binary", "develop" };
    auto reused = layer->resolve(*repo, modules);
    ASSERT_TRUE(reused) << reused.error().message();
    EXPECT_EQ(reused->getLayerDir().path(), selectedDir);
    EXPECT_EQ(reused->getModules(), commits);

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = runtimeRef->toString();
    config.modules =
      std::map<std::string, std::map<std::string, std::string>>{ { *config.base, commits } };
    runtime::RunContext original(*repo);
    ASSERT_TRUE(original.resolve(config));

    ASSERT_GT(fs::remove_all(selectedDir), 0);
    const auto cacheBefore = readCache();
    const auto directoriesBefore =
      std::distance(fs::directory_iterator(repoRoot / "merged"), fs::directory_iterator{});
    EXPECT_FALSE(layer->resolve(*repo, modules));
    runtime::RunContext readOnly(*repo);
    EXPECT_FALSE(readOnly.resolve(config));
    runtime::ResolveOptions options;
    options.resolveRuntimeEnvironment = false;
    options.baseRef = runtimeRef->toString();
    options.baseModules = modules;
    runtime::RunContext readOnlyRequest(*repo);
    EXPECT_FALSE(readOnlyRequest.resolve(*appRef, options));
    EXPECT_EQ(readCache(), cacheBefore);
    EXPECT_EQ(std::distance(fs::directory_iterator(repoRoot / "merged"), fs::directory_iterator{}),
              directoriesBefore);

    fs::path temporary;
    {
        options.allowTemporaryMerge = true;
        runtime::RunContext builderRun(*repo);
        auto merged = builderRun.resolve(*appRef, options);
        ASSERT_TRUE(merged) << merged.error().message();
        temporary = *builderRun.getBaseLayerPath();
        EXPECT_EQ(builderRun.getBaseLayer()->getModules(), commits);
        EXPECT_TRUE(fs::exists(temporary / "files/develop"));
        EXPECT_FALSE(fs::exists(temporary / "files/locale"));
    }
    EXPECT_FALSE(fs::exists(temporary));

    EXPECT_EQ(readCache(), cacheBefore);
}

TEST_F(RealRepoTest, NonAppVersionsAreActiveTogetherWithoutExportingAppEntries)
{
    ASSERT_TRUE(repo->isReferenceActive(*runtimeRef));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto appEntries = repoRoot / "entries/share/applications/com.example.app.desktop";
    // Keep an existing published entry without depending on the host's export configuration.
    fs::create_directories(appEntries.parent_path());
    fs::create_symlink(repo->getLayerDir(*appRef)->path()
                         / "files/share/applications/com.example.app.desktop",
                       appEntries);
    ASSERT_TRUE(fs::exists(appEntries));
    const auto appTarget = fs::read_symlink(appEntries);
    const auto newer =
      importLayer("org.deepin.runtime",
                  "24",
                  "runtime",
                  "binary",
                  { "files/usr/lib/new.so", "entries/share/applications/nonapp.desktop" });
    ASSERT_TRUE(newer);
    EXPECT_FALSE(repo->isReferenceActive(*newer));
    ASSERT_TRUE(repo->activateReference(*newer));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*newer));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_FALSE(fs::exists(repoRoot / "entries/share/applications/nonapp.desktop"));
    EXPECT_EQ(fs::read_symlink(appEntries), appTarget);
    EXPECT_EQ(
      repo->clearReferenceLocal(FuzzyReference::parse("org.deepin.runtime").value())->toString(),
      newer->toString());

    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*newer));
    ASSERT_TRUE(repo->remove(*newer, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->isReferenceActive(*newer));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
}

TEST_F(RealRepoTest, NonAppExtraModulesCanBeInstalledOnAnyReadyVersion)
{
    std::vector<std::pair<Reference, Reference>> versions;
    for (const auto &kind : { "base", "runtime" }) {
        for (const bool active : { false, true }) {
            SCOPED_TRACE(kind);
            SCOPED_TRACE(active);
            const auto id = std::string("org.example.") + kind + (active ? ".active" : ".ready");
            const auto module = std::string(kind) == "runtime" ? "runtime" : "binary";
            const auto older = importLayer(id, "1.0.0", kind, module, { "files/older" });
            ASSERT_TRUE(older);
            if (active) {
                ASSERT_TRUE(repo->activateReference(*older));
            }
            const auto newer = importLayer(id, "2.0.0", kind, module, { "files/newer" });
            ASSERT_TRUE(newer);
            ASSERT_TRUE(repo->activateReference(*newer));
            ASSERT_EQ(repo->latestLocalReference(FuzzyReference::parse(id).value()).value(),
                      *newer);

            // Prepare the extra module without activating the older reference's new view.
            ASSERT_TRUE(repo->importLayerDirs(moduleSources(*older, { "develop" }, kind)));
            ASSERT_EQ(repo->hasActiveView(*older), active);
            ASSERT_FALSE(repo->isReferenceActive(*older));
            versions.emplace_back(*older, *newer);
        }
    }

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    for (const auto &[older, newer] : versions) {
        SCOPED_TRACE(older.toString());
        auto action =
          service::RefInstallationAction::create(FuzzyReference::parse(older.toString()).value(),
                                                 { "develop" },
                                                 manager,
                                                 *repository,
                                                 {},
                                                 std::nullopt);
        service::PackageTask task({});
        ASSERT_TRUE(action->prepare());
        auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        EXPECT_TRUE(repository->isReferenceActive(older));
        EXPECT_TRUE(repository->isReferenceActive(newer));
        EXPECT_TRUE(fs::exists(repository->getMergedModuleDir(older)->path() / "files/develop"));
    }
}

TEST_F(RealRepoTest, NonAppActivationSwitchesModuleViewsAndCollectionKeepsBusyGenerations)
{
    ASSERT_TRUE(repo->isReferenceActive(*runtimeRef));
    const auto main = repo->getLayerItem(*runtimeRef).value();
    EXPECT_TRUE(main.active.value_or(false));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "locale" }, "runtime")));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_FALSE(repo->getLayerItem(*runtimeRef)->active.value_or(false));
    const auto previous = repo->getMergedModuleDir(*runtimeRef)->path();
    const auto other =
      importLayer("org.deepin.runtime", "24", "runtime", "binary", { "files/new" });
    ASSERT_TRUE(other);
    ASSERT_TRUE(repo->activateReference(*other));

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    EXPECT_TRUE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), previous);
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    const auto current = repo->getMergedModuleDir(*runtimeRef)->path();
    EXPECT_NE(current, previous);
    EXPECT_TRUE(fs::exists(current / "files/develop"));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*other));
    ASSERT_TRUE(repo->collectMerged({ runtimeRef->toString() }));
    EXPECT_TRUE(fs::exists(previous));
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(previous));
    EXPECT_TRUE(fs::exists(current));

    ASSERT_TRUE(repo->remove(*runtimeRef, { "develop" }, RemoveMode::Immediate));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*other));
    EXPECT_FALSE(fs::exists(repo->getMergedModuleDir(*runtimeRef)->path() / "files/develop"));
    ASSERT_TRUE(repo->remove(*runtimeRef, { "locale" }, RemoveMode::Immediate));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->getLayerItem(*runtimeRef)->active.value_or(false));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), repoRoot / "layers" / main.commit);
}

TEST_F(RealRepoTest, NonAppPullAndImportPrepareReadyContentWithoutActivation)
{
    const auto newer =
      importLayer("org.deepin.runtime", "24", "runtime", "binary", { "files/new" });
    ASSERT_TRUE(newer);
    ASSERT_TRUE(repo->activateReference(*newer));
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    auto primary = repo->getLayerItem(*runtimeRef).value();
    primary.active = false;
    ASSERT_TRUE(cache.updateItems({ primary }, {}));
    ASSERT_TRUE(cache.commit());
    const auto deployedAt = fs::last_write_time(repoRoot / "layers" / primary.commit);
    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" },
                                        .reference = *runtimeRef };
    ASSERT_TRUE(
      repo->prepareModules(task, request.reference, { "binary" }, { { "binary", request.repo } }));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*newer));
    EXPECT_EQ(fs::last_write_time(repoRoot / "layers" / primary.commit), deployedAt);

    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateItems({ primary }, {}));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "binary" }, "runtime")));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*newer));
    EXPECT_NE(repo->getLayerItem(*runtimeRef)->commit, primary.commit);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / primary.commit));
}

TEST_F(RealRepoTest, ModuleInstallationLeavesActivationToTheCallerAndActivationCanBeRetried)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "locale" }, "runtime")));
    EXPECT_TRUE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    const auto previous = repo->getMergedModuleDir(*runtimeRef)->path();
    service::Task task;
    package::ReferenceWithRepo request{ .repo = { .name = "unconfigured" },
                                        .reference = *runtimeRef };

    const auto blocker = repoRoot / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "binary", "locale" },
                                     { { "binary", request.repo }, { "locale", request.repo } }));
    EXPECT_FALSE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*runtimeRef, "locale")));
    EXPECT_TRUE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), previous);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "binary", "locale" },
                                     { { "binary", request.repo }, { "locale", request.repo } }));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    const auto current = repo->getMergedModuleDir(*runtimeRef)->path();
    EXPECT_NE(current, previous);
    EXPECT_TRUE(fs::exists(current / "files/locale"));
    ASSERT_TRUE(repo->prepareModules(task,
                                     request.reference,
                                     { "binary", "locale" },
                                     { { "binary", request.repo }, { "locale", request.repo } }));
    EXPECT_EQ(repo->getMergedModuleDir(*runtimeRef)->path(), current);

    request.reference = *appRef;
    ASSERT_TRUE(
      repo->prepareModules(task, request.reference, { "binary" }, { { "binary", request.repo } }));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
}

TEST_F(RealRepoTest, DefaultVersionPrefersActiveAndUnknownFallsBackToHighestReady)
{
    const auto target = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(target, { "binary" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto fuzzy = FuzzyReference::parse("stable:com.example.app").value();
    EXPECT_EQ(repo->clearReferenceLocal(fuzzy)->toString(), appRef->toString());
    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps) << apps.error().message();
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), *appRef);
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(target));

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block target activation";
    EXPECT_FALSE(repo->activateReference(target, *appRef));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(target));
    EXPECT_TRUE(isReady(*repo->getLayerItem(target)));
    EXPECT_EQ(repo->clearReferenceLocal(fuzzy)->toString(), target.toString());
    apps = repo->listLocalApps();
    ASSERT_TRUE(apps) << apps.error().message();
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(Reference::fromPackageInfo(apps->front()).value(), target);

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->activateReference(target, *appRef));
    EXPECT_TRUE(repo->isReferenceActive(target));
    EXPECT_FALSE(repo->isReferenceActive(*appRef));
}

TEST_F(RealRepoTest, InstallPolicyDefaultPrefersActiveOverHigherReadyVersion)
{
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));

    auto *repository = repo.get();
    service::PackageManager manager(std::move(repo), nullptr, nullptr);
    auto fallback = manager.findDefaultAppRef(newer);
    ASSERT_TRUE(fallback);
    EXPECT_EQ(*fallback, newer);

    ASSERT_TRUE(repository->activateReference(*appRef));
    auto active = manager.findDefaultAppRef(newer);
    ASSERT_TRUE(active);
    EXPECT_EQ(*active, *appRef);
}

TEST_F(RealRepoTest, CrossChannelUpgradeReplacesActiveAndRemovesThePreviousVersion)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(target, { "binary", "locale" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto current = manager.findDefaultAppRef(target);
    ASSERT_TRUE(current) << current.error().message();
    EXPECT_EQ(*current, *appRef);

    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(target.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_TRUE(installed) << installed.error().message();
    EXPECT_TRUE(repository->hasActiveView(target));
    EXPECT_THAT(repository->getModuleList(target), testing::ElementsAre("binary", "locale"));
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
    EXPECT_TRUE(repository->hasActiveView(*runtimeRef));
}

TEST_F(RealRepoTest, CrossChannelDowngradeStillRequiresForce)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/0.9.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(target, { "binary" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto action =
      service::RefInstallationAction::create(FuzzyReference::parse(target.toString()).value(),
                                             { "binary" },
                                             manager,
                                             *repository,
                                             { .noAutoPrune = true, .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task({});
    auto installed = action->doAction(task);
    ASSERT_FALSE(installed);
    EXPECT_EQ(installed.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNeedDowngrade));
    EXPECT_TRUE(repository->hasActiveView(*appRef));
    EXPECT_FALSE(repository->hasActiveView(target));
    EXPECT_TRUE(isReady(*repository->getLayerItem(target)));
}

TEST_F(RealRepoTest, SameVersionChannelSwitchReplacesActiveAndPreservesOtherArchitectures)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto target = Reference::parse("testing:com.example.app/1.0.0/x86_64").value();
    const auto otherArch = Reference::parse("stable:com.example.app/1.0.0/arm64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(target, { "binary" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(otherArch, { "binary" })));

    auto *repository = repo.get();
    ImportPackageManager manager(std::move(repo), repoRoot / "running.lock");
    auto activated = manager.activateRef(target, repository->getDefaultView(target));
    ASSERT_TRUE(activated) << activated.error().message();
    EXPECT_TRUE(repository->hasActiveView(target));
    EXPECT_FALSE(repository->hasActiveView(*appRef));

    auto cleaned = manager.cleanupOtherAppVersions(target);
    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_TRUE(*cleaned);
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
    EXPECT_TRUE(repository->hasActiveView(target));
    EXPECT_TRUE(isReady(*repository->getLayerItem(otherArch)));
    EXPECT_TRUE(repository->hasActiveView(*runtimeRef));
}

TEST_F(RealRepoTest, ExplicitReplacementValidatesTargetBeforeClearingOldActivation)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto oldView = repo->getMergedModuleDir(*appRef)->path();
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    EXPECT_FALSE(repo->activateReference(newer, *appRef));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt target publication";
    EXPECT_FALSE(repo->activateReference(newer, *appRef));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->hasActiveView(newer));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(isReady(*repo->getLayerItem(newer)));
    EXPECT_TRUE(fs::exists(oldView));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->activateReference(newer, *appRef));
    EXPECT_TRUE(repo->isReferenceActive(newer));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    // Content removal is a separate step, owned by the caller.
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(fs::exists(oldView));
    ASSERT_TRUE(repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred));
    EXPECT_TRUE(repo->isReferenceActive(newer));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(fs::exists(oldView));
}

TEST_F(RealRepoTest, EntriesRebuildExplicitlyClearsNonSelectedAppReferences)
{
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(repo->activateReference(newer));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(newer));

    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(newer));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
}

TEST_F(RealRepoTest, InstallReadyRefWithoutRemotePreservesTargetBeforeAndAfterActivation)
{
    auto item = repo->getLayerItem(*appRef);
    ASSERT_TRUE(item);
    const auto layerPath = repoRoot / "layers" / item->commit;
    const auto savedPath = repoRoot / "saved-layer";
    auto *repository = repo.get();
    service::PackageManager manager(std::move(repo), nullptr, nullptr);

    service::Task task;
    for (const bool alreadyActive : { false, true }) {
        SCOPED_TRACE(alreadyActive);
        EXPECT_EQ(repository->hasActiveView(*appRef), alreadyActive);
        fs::rename(layerPath, savedPath);
        EXPECT_FALSE(manager.installRef(task, *appRef, { "binary" }, {}));

        fs::rename(savedPath, layerPath);
        ASSERT_TRUE(manager.installRef(task, *appRef, { "binary" }, {}));

        auto retained = repository->getLayerItem(*appRef);
        ASSERT_TRUE(retained);
        EXPECT_TRUE(isReady(*retained));
        EXPECT_EQ(retained->commit, item->commit);
        EXPECT_TRUE(fs::is_directory(layerPath));
    }
}

TEST_F(RealRepoTest, BuilderImportActivatesReadyModulesWithoutPublishing)
{
    for (const std::string kind : { "base", "runtime", "app" }) {
        const auto ref =
          Reference::parse("stable:org.example.import." + kind + "/1.0.0/x86_64").value();
        for (const auto &module : { "binary", "locale" }) {
            auto sources = moduleSources(ref, { module }, kind);
            ASSERT_TRUE(builder::Builder::importLayer(*repo, sources.front().directory.path()));
            EXPECT_TRUE(isReady(*repo->getLayerItem(ref, module)));
            EXPECT_TRUE(repo->hasActiveView(ref));
            EXPECT_TRUE(repo->isReferenceActive(ref));
        }
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
        auto layer = runtime::UnresolvedLayer::create(ref, *repo);
        ASSERT_TRUE(layer);
        auto resolved = layer->resolve(*repo, std::vector<std::string>{ "binary", "locale" });
        ASSERT_TRUE(resolved) << resolved.error().message();
        EXPECT_TRUE(fs::exists(resolved->getLayerDir().path() / "files/locale"));
    }
}

TEST_F(RealRepoTest, ImportCommitsAndQueries)
{
    // Both committed layers show up in the cache.
    auto all = repo->listLayerItem();
    ASSERT_TRUE(all.has_value()) << all.error().message();
    ASSERT_EQ(all->size(), 2);

    auto local = repo->listLocal();
    ASSERT_TRUE(local.has_value()) << local.error().message();
    EXPECT_EQ(local->size(), 2);

    // getLayerItem by reference works for the app.
    auto appItem = repo->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(appItem.has_value()) << appItem.error().message();
    EXPECT_EQ(appItem->info.id, "com.example.app");

    // getLayerDir by reference returns an existing directory.
    auto dir = repo->getLayerDir(*appRef, "binary");
    ASSERT_TRUE(dir.has_value()) << dir.error().message();
    EXPECT_TRUE(fs::exists(dir->path() / "info.json"));
    EXPECT_TRUE(fs::exists(dir->path() / "files" / "usr" / "bin" / "hello"));

    // getModuleList returns the binary module.
    auto modules = repo->getModuleList(*appRef);
    EXPECT_EQ(modules, std::vector<std::string>{ "binary" });

    // getLayerCreateTime works for a committed layer.
    auto createTime = repo->getLayerCreateTime(*appItem);
    EXPECT_TRUE(createTime.has_value());
}

TEST_F(RealRepoTest, InstallationResumesEachPersistedStageAfterReload)
{
    for (const auto &[blocker, expected] :
         std::vector<std::pair<std::string, LayerState>>{ { "layers", LayerState::CheckingOut },
                                                          { "merged", LayerState::Merging },
                                                          { "entries", LayerState::Merging } }) {
        SCOPED_TRACE(blocker);
        const auto source = repoRoot / "layersrc-com.example.app";
        std::ifstream infoInput(source / "info.json");
        auto info = nlohmann::json::parse(infoInput);
        const auto module = "test-" + blocker;
        info["module"] = module;
        std::ofstream(source / "info.json") << info.dump();

        const auto blocked = repoRoot / blocker;
        const auto saved = repoRoot / (blocker + "-saved");
        fs::rename(blocked, saved);
        std::ofstream(blocked) << "block stage without depending on permissions";
        EXPECT_FALSE(repo->importLayerDir(LayerDir(source)));
        auto pending = repo->listLocalBy({ .id = appRef->id, .module = module });
        ASSERT_TRUE(pending);
        ASSERT_EQ(pending->size(), 1);
        EXPECT_EQ(pending->front().state, expected);
        EXPECT_FALSE(isReady(pending->front()));
        fs::remove(blocked);
        fs::rename(saved, blocked);

        const auto commit = pending->front().commit;
        const auto layerPath = repoRoot / "layers" / commit;
        std::optional<fs::file_time_type> deployedAt;
        if (expected != LayerState::CheckingOut) {
            deployedAt = fs::last_write_time(layerPath);
        }
        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened);
        repo = std::move(*reopened);
        service::Task task;
        auto resumed = repo->prepareModules(task, *appRef, { module }, {});
        ASSERT_TRUE(resumed) << resumed.error().message();
        const auto ready = repo->getLayerItem(*appRef, module);
        ASSERT_TRUE(ready);
        EXPECT_EQ(ready->commit, commit);
        EXPECT_TRUE(isReady(*ready));
        if (deployedAt) {
            EXPECT_EQ(fs::last_write_time(layerPath), *deployedAt);
        }
    }
}

TEST_F(RealRepoTest, PendingExportKeepsOldMergeUntilReadyAndCollectionProtectsBusyReference)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" }));
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto previous = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(previous);
    const auto previousPath = previous->path();
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ifstream input(source / "info.json");
    auto info = nlohmann::json::parse(input);
    info["module"] = "develop";
    std::ofstream(source / "info.json") << info.dump();
    std::ofstream(source / "files/develop") << "develop";
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block export";
    EXPECT_FALSE(repo->importLayerDir(LayerDir(source)));
    auto pending = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(pending);
    EXPECT_EQ(pending->state, LayerState::Merging);
    auto selected = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(selected);
    EXPECT_EQ(selected->path(), previousPath);
    EXPECT_FALSE(fs::exists(selected->path() / "files/develop"));

    fs::remove(repoRoot / "entries");
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    service::Task task;
    LayerView view;
    ASSERT_TRUE(repo->prepareModules(task, *appRef, { "develop" }, {}, &view));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), previousPath);
    ASSERT_TRUE(repo->activateReference(*appRef, std::nullopt, view));
    auto current = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(current);
    EXPECT_NE(current->path(), previousPath);
    EXPECT_TRUE(fs::exists(current->path() / "files/develop"));

    // Simulate interruption after Ready was saved, before old generations were retired.
    std::ifstream stateInput(repoRoot / "states.json");
    auto document = nlohmann::json::parse(stateInput);
    for (auto &generation : document["merged"]) {
        generation["deleted"] = false;
    }
    std::ofstream(repoRoot / "states.json") << document.dump();
    ASSERT_TRUE(repo->collectMerged({ appRef->toString() }));
    EXPECT_TRUE(fs::exists(previousPath));

    fs::rename(repoRoot / "merged", repoRoot / "merged-saved");
    std::ofstream(repoRoot / "merged") << "block obsolete directory cleanup";
    EXPECT_FALSE(repo->collectMerged({}));
    fs::remove(repoRoot / "merged");
    fs::rename(repoRoot / "merged-saved", repoRoot / "merged");
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(previousPath));
    EXPECT_TRUE(fs::exists(current->path()));
}

TEST_F(RealRepoTest, UnsupportedCacheVersionOrStateDoesNotTriggerRecovery)
{
    std::ifstream input(repoRoot / "states.json");
    const auto original = nlohmann::json::parse(input);
    repo.reset();
    for (const bool futureVersion : { true, false }) {
        auto document = original;
        if (futureVersion) {
            document["version"] = "999";
        } else {
            document["layers"][0]["state"] = "future-state";
        }
        const auto contents = document.dump();
        std::ofstream(repoRoot / "states.json") << contents;
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        std::ifstream after(repoRoot / "states.json");
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), contents);
        EXPECT_FALSE(fs::exists(repoRoot / "temp-states.json"));
    }
}

TEST_F(RealRepoTest, VersionOneMigrationPreservesRecordedModulesAndUsesSelectedConfig)
{
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    auto document = readCache();
    auto &layers = document["layers"];
    layers.erase(std::remove_if(layers.begin(),
                                layers.end(),
                                [&](const auto &layer) {
                                    return layer.at("commit") == develop.commit;
                                }),
                 layers.end());
    setOstreeRef(runtime);
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
    writeLegacyCache(std::move(document), "1");
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    auto local = repo->listLocal();
    ASSERT_TRUE(local);
    EXPECT_EQ(local->size(), 2);
    EXPECT_EQ(repo->getRefItems(*appRef).size(), 1);
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    for (const auto &original : { binary, runtime }) {
        const auto ref = Reference::fromPackageInfo(original.info).value();
        auto restored = repo->getLayerItem(ref);
        ASSERT_TRUE(restored);
        EXPECT_EQ(restored->commit, original.commit);
        EXPECT_TRUE(isReady(*restored));
        EXPECT_FALSE(restored->deleted.value_or(false));
        auto directory = repo->getLayerDir(ref);
        ASSERT_TRUE(directory);
        EXPECT_TRUE(directory->valid());
    }
    EXPECT_EQ(repo->getDefaultView(*appRef).size(), 1);
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_FALSE(repo->isReferenceActive(*runtimeRef));
    EXPECT_EQ(nlohmann::json(repo->getConfig()), nlohmann::json(makeRepoConfig()));
    EXPECT_TRUE(fs::exists(repoRoot / "config.yaml"));
    EXPECT_EQ(readCache().at("version"), "3");
}

TEST_F(RealRepoTest, LegacyMigrationUsesSelectedConfigWithoutParsingCachedConfig)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        for (const bool missingConfig : { false, true }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(missingConfig);
            writeLegacyCache(original, version);
            auto document = readCache();
            if (missingConfig) {
                document.erase("config");
            } else {
                document["config"] = "obsolete-cache-config";
            }
            std::ofstream(repoRoot / "states.json") << document.dump();

            auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(loaded) << loaded.error().message();
            EXPECT_EQ(readCache().at("config"), nlohmann::json(makeRepoConfig()));
            EXPECT_EQ(nlohmann::json((*loaded)->getConfig()), nlohmann::json(makeRepoConfig()));
            EXPECT_TRUE(isReady(*(*loaded)->getLayerItem(*appRef)));
            EXPECT_FALSE((*loaded)->hasActiveView(*appRef));
        }
    }
}

TEST_F(RealRepoTest, VersionTwoLayersBecomeReadyDuringMigration)
{
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    writeLegacyCache(readCache());
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto ready = (*migrated)->getLayerItem(*appRef);
    ASSERT_TRUE(ready);
    EXPECT_EQ(ready->commit, original->commit);
    EXPECT_TRUE(isReady(*ready));
    std::ifstream after(repoRoot / "states.json");
    EXPECT_EQ(nlohmann::json::parse(after)["version"], "3");
}

TEST_F(RealRepoTest, LegacyMigrationUsesRecordedMetadataAndPreservesMergedDirectories)
{
    const auto ref = Reference::parse("stable:com.example.legacy/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary", "locale", "runtime" })));
    const auto binary = repo->getLayerItem(ref).value();
    const auto layers = repo->getRefItems(ref);
    const auto runtime = std::find_if(layers.begin(), layers.end(), [](const auto &layer) {
        return layer.info.packageInfoV2Module == "runtime";
    });
    ASSERT_NE(runtime, layers.end());
    const auto directory = repo->getMergedModuleDir(ref).value().path();
    std::ofstream(directory / "marker") << "unchanged";
    const auto original = readCache();
    ASSERT_EQ(original.at("merged").size(), 1);
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        auto document = original;
        for (auto &layer : document["layers"]) {
            layer["info"]["name"] = "recorded name";
        }
        auto &record = document["merged"][0];
        if (std::string_view(version) == "1") {
            record.erase("name");
            record.erase("binaryCommit");
        } else {
            record["binaryCommit"] = runtime->commit;
        }
        writeLegacyCache(std::move(document), version);

        auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(loaded) << loaded.error().message();
        EXPECT_EQ((*loaded)->getLayerItem(ref)->info.name, "recorded name");
        EXPECT_FALSE((*loaded)->hasActiveView(ref));
        EXPECT_EQ((*loaded)->getDefaultView(ref).size(), 3);
        ASSERT_TRUE((*loaded)->getMergedModuleDir(ref));
        EXPECT_EQ((*loaded)->getMergedModuleDir(ref)->path(), directory);
        EXPECT_TRUE(fs::exists(directory / "marker"));
        const auto merged = readCache().at("merged");
        ASSERT_EQ(merged.size(), 1);
        EXPECT_EQ(merged[0]["name"], ref.toString());
        EXPECT_EQ(merged[0]["binaryCommit"], binary.commit);
        EXPECT_EQ(merged[0]["commits"], original["merged"][0]["commits"]);
        EXPECT_EQ(merged[0]["modules"], original["merged"][0]["modules"]);
    }
}

TEST_F(RealRepoTest, MalformedLegacyStateIsPreservedAndCanBeRetried)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        for (const bool invalidVersionType : { false, true }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(invalidVersionType);
            writeLegacyCache(original, version);
            auto malformed = readCache();
            if (invalidVersionType) {
                malformed["version"] = 2;
            } else {
                malformed["layers"][0].erase("commit");
            }
            std::ofstream(repoRoot / "states.json") << malformed.dump();

            auto rejected = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_FALSE(rejected);
            EXPECT_EQ(readCache(), malformed);

            writeLegacyCache(original, version);
            auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(retried) << retried.error().message();
            EXPECT_FALSE((*retried)->hasActiveView(*appRef));
            EXPECT_FALSE((*retried)->hasActiveView(*runtimeRef));
            EXPECT_EQ(readCache()["version"], "3");
        }
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationLeavesUnrecordedModulesForRetryableCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    const auto oldMerge = repo->getMergedModuleDir(*appRef).value().path();
    auto document = readCache();
    auto &layers = document["layers"];
    const auto unrecorded = std::find_if(layers.begin(), layers.end(), [&](const auto &layer) {
        return layer.at("commit") == locale.commit;
    });
    ASSERT_NE(unrecorded, layers.end());
    layers.erase(unrecorded);
    writeLegacyCache(std::move(document));
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ((*migrated)->getRefItems(*appRef).size(), 1);
    EXPECT_TRUE(fs::exists(oldMerge));
    const auto current = (*migrated)->getMergedModuleDir(*appRef).value().path();
    ASSERT_NE(current, oldMerge);
    migrated->reset();

    auto reopened = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    const auto temporary = repoRoot / "merged" / "tmp_pending";
    ASSERT_TRUE(fs::create_directory(temporary));
    const auto orphan = repoRoot / "layers" / std::string(64, 'c');
    ASSERT_TRUE(fs::create_directory(orphan));
    fs::rename(repoRoot / "layers", repoRoot / "saved");
    std::ofstream(repoRoot / "layers") << "interrupt cleanup";
    EXPECT_FALSE(repo->cleanOrphans());
    EXPECT_FALSE(fs::exists(oldMerge));
    EXPECT_EQ(resolveOstreeRef(locale), locale.commit);
    ASSERT_TRUE(fs::remove(repoRoot / "layers"));
    fs::rename(repoRoot / "saved", repoRoot / "layers");
    ASSERT_TRUE(repo->cleanOrphans());
    EXPECT_FALSE(fs::exists(orphan));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / locale.commit));
    EXPECT_TRUE(resolveOstreeRef(locale).empty());
    EXPECT_FALSE(hasOstreeCommit(locale.commit));
    EXPECT_TRUE(fs::exists(temporary));
    EXPECT_TRUE(fs::exists(current / "files/usr/bin/hello"));
    EXPECT_EQ(resolveOstreeRef(main), main.commit);
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(repo->cleanOrphans());
}

TEST_F(RealRepoTest, VersionTwoMigrationRetainsDeletedLayersUntilNoLongerBusy)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    const auto directory = repoRoot / "layers" / locale.commit;
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == locale.commit) {
            layer["deleted"] = true;
        }
    }
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto *repository = migrated->get();
    auto deleted = repository->listLocalBy({ .id = appRef->id, .deleted = true });
    ASSERT_TRUE(deleted);
    ASSERT_EQ(deleted->size(), 1);
    EXPECT_EQ(deleted->front().commit, locale.commit);
    EXPECT_EQ(deleted->front().state, LayerState::Ready);
    EXPECT_FALSE(isReady(deleted->front()));
    EXPECT_FALSE(deleted->front().active.value_or(false));
    EXPECT_TRUE(fs::exists(directory / "files/locale"));
    EXPECT_THAT(repository->getModuleList(*appRef), testing::ElementsAre("binary"));
    ASSERT_TRUE(repository->cleanOrphans());
    EXPECT_TRUE(fs::exists(directory));

    ImportPackageManager manager(std::move(*migrated), repoRoot / "running.lock");
    manager.containers = { { .app = appRef->toString() } };
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_TRUE(fs::exists(directory));
    EXPECT_EQ(resolveOstreeRef(locale), locale.commit);
    EXPECT_EQ(repository->getRefItems(*appRef).size(), 2);
    manager.containers.clear();
    ASSERT_TRUE(manager.pruneUnused());
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_TRUE(resolveOstreeRef(locale).empty());
    EXPECT_EQ(repository->getRefItems(*appRef).size(), 1);
    EXPECT_FALSE(repository->hasActiveView(*appRef));
}

TEST_F(RealRepoTest, VersionTwoMigrationKeepsDeletedExtrasWhenMainCommitIsMissing)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale", "doc" })));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == main.commit) {
            layer["commit"] = std::string(64, 'f');
            layer["deleted"] = true;
        } else if (layer["commit"] == locale.commit) {
            layer["deleted"] = true;
        }
    }
    writeLegacyCache(std::move(document));
    repo.reset();
    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    const auto retained = (*migrated)->getRefItems(*appRef);
    ASSERT_EQ(retained.size(), 3);
    EXPECT_EQ(std::count_if(retained.begin(),
                            retained.end(),
                            [](const auto &item) {
                                return item.deleted.value_or(false);
                            }),
              2);
    EXPECT_TRUE((*migrated)->getDefaultView(*appRef).empty());
}

TEST_F(RealRepoTest, VersionTwoMigrationDoesNotImportUnrecordedModules)
{
    ASSERT_TRUE(importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" }));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    auto document = readCache();
    auto &layers = document["layers"];
    layers.erase(std::remove_if(layers.begin(),
                                layers.end(),
                                [&](const auto &layer) {
                                    return layer.at("commit") == develop.commit;
                                }),
                 layers.end());
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ((*migrated)->getRefItems(*appRef).size(), 1);
    EXPECT_FALSE((*migrated)->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
    auto directory = (*migrated)->getMergedModuleDir(*appRef);
    ASSERT_TRUE(directory) << directory.error().message();
    EXPECT_FALSE(fs::exists(directory->path() / "files/develop"));
}

TEST_F(RealRepoTest, VersionTwoMigrationRetainsUsableLayersWithoutOstreeRefs)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / original.commit;
    const auto modifiedAt = fs::last_write_time(directory);
    setOstreeRef(original);
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto retained = (*migrated)->getLayerItem(*appRef);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->commit, original.commit);
    EXPECT_TRUE(isReady(*retained));
    EXPECT_EQ(fs::last_write_time(directory), modifiedAt);
    EXPECT_TRUE(fs::exists(directory / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, LegacyMigrationAllowsUninstallAndReinstallWithMissingCommitAndDirectories)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    auto sources = moduleSources(*appRef, { "locale" });
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto binary = repo->getLayerItem(*appRef).value();
    const auto merged = repo->getMergedModuleDir(*appRef).value().path();
    const auto directory = repoRoot / "layers" / binary.commit;
    const auto object = repoRoot / "repo/objects" / binary.commit.substr(0, 2)
      / (binary.commit.substr(2) + ".commit");
    writeLegacyCache(readCache());
    repo.reset();
    ASSERT_TRUE(fs::remove(object));
    ASSERT_GT(fs::remove_all(directory), 0);
    ASSERT_GT(fs::remove_all(merged), 0);

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    auto *repository = migrated->get();
    EXPECT_EQ(repository->getDefaultView(*appRef).size(), 2);
    EXPECT_TRUE(repository->getUsableView(*appRef).empty());
    EXPECT_FALSE(repository->getMergedModuleDir(*appRef));
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_FALSE(fs::exists(merged));
    EXPECT_FALSE(fs::exists(object));
    EXPECT_TRUE(isReady(*repository->getLayerItem(*runtimeRef)));

    ImportPackageManager manager(std::move(*migrated), repoRoot / "running.lock");
    QVariantMap result;
    uninstallOverPeer(manager,
                      tempDir->path() / "bus",
                      { .options = { .noAutoPrune = true },
                        .package = { .id = appRef->id, .version = appRef->version.toString() } },
                      result);
    ASSERT_FALSE(result.empty());
    ASSERT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Success))
      << result.value("message").toString().toStdString();
    EXPECT_TRUE(repository->getRefItems(*appRef).empty());
    EXPECT_TRUE(resolveOstreeRef(binary).empty());

    sources.push_back({ LayerDir(repoRoot / "layersrc-com.example.app"), {} });
    auto installed = repository->importLayerDirs(sources);
    ASSERT_TRUE(installed) << installed.error().message();
    auto view = repository->getMergedModuleDir(*appRef);
    ASSERT_TRUE(view) << view.error().message();
    EXPECT_TRUE(fs::exists(view->path() / "files/usr/bin/hello"));
    EXPECT_TRUE(fs::exists(view->path() / "files/locale"));
}

TEST_F(RealRepoTest, LegacyMigrationPreservesEqualVersionChannelFallbackOrder)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto other = Reference::parse("beta:com.example.app/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(other, { "binary" })));
    const auto app = repo->getLayerItem(*appRef).value();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    const auto alternate = repo->getLayerItem(other).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    auto original = readCache();
    original["layers"] = nlohmann::json::array({ locale, alternate, app, runtime });
    for (auto &layer : original["layers"]) {
        layer["deleted"] = false;
    }
    repo.reset();

    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        writeLegacyCache(original, version);
        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        const auto snapshot = readCache();
        ASSERT_EQ(snapshot["layers"].size(), original["layers"].size());
        for (std::size_t index = 0; index < original["layers"].size(); ++index) {
            EXPECT_EQ(snapshot["layers"][index]["commit"], original["layers"][index]["commit"]);
        }
        EXPECT_FALSE((*migrated)->hasActiveView(*appRef));
        EXPECT_FALSE((*migrated)->hasActiveView(other));
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationDoesNotPublishModulesWithDeletedMain)
{
    const auto ref = Reference::parse("stable:com.example.legacy/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary", "locale", "runtime" })));
    const auto main = repo->getLayerItem(ref).value();
    const auto locale = repo->getLayerItem(ref, "locale").value();
    const auto directory = repoRoot / "layers" / locale.commit;
    ASSERT_GT(fs::remove_all(directory), 0);
    const auto legacy =
      importLayer("org.example.legacy", "1.0.0", "app", "runtime", { "files/legacy" });
    ASSERT_TRUE(legacy);
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == main.commit) {
            layer["deleted"] = true;
        }
    }
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    const auto retained = (*migrated)->getRefItems(ref);
    ASSERT_EQ(retained.size(), 3);
    for (const auto &item : retained) {
        EXPECT_EQ(item.deleted.value_or(false), item.commit == main.commit);
        EXPECT_EQ(item.state, item.commit == main.commit ? LayerState::Ready : LayerState::Merging);
        EXPECT_FALSE(item.active.value_or(false));
    }
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_TRUE((*migrated)->getDefaultView(ref).empty());
    EXPECT_FALSE((*migrated)->getMergedModuleDir(ref));
    EXPECT_FALSE((*migrated)->hasActiveView(ref));
    EXPECT_FALSE((*migrated)->hasActiveView(*legacy));
    EXPECT_EQ((*migrated)->getDefaultView(*legacy).size(), 1);
    EXPECT_TRUE(isReady(*(*migrated)->getLayerItem(*runtimeRef)));
}

TEST_F(RealRepoTest, LegacyMigrationKeepsLayersWithMissingOrInvalidInfo)
{
    const auto original = readCache();
    const auto app = repo->getLayerItem(*appRef).value();
    g_autoptr(GError) error = nullptr;
    g_autoptr(GFile) path = g_file_new_for_path((repoRoot / "repo").c_str());
    g_autoptr(OstreeRepo) ostree = ostree_repo_new(path);
    ASSERT_TRUE(ostree_repo_open(ostree, nullptr, &error)) << error->message;
    g_autoptr(GFile) root = nullptr;
    ASSERT_TRUE(
      ostree_repo_read_commit(ostree, app.commit.c_str(), &root, nullptr, nullptr, &error))
      << error->message;
    g_autoptr(GFile) info = g_file_resolve_relative_path(root, "info.json");
    ASSERT_TRUE(ostree_repo_file_ensure_resolved(OSTREE_REPO_FILE(info), &error)) << error->message;
    const std::string checksum = ostree_repo_file_get_checksum(OSTREE_REPO_FILE(info));
    const auto objectPath =
      repoRoot / "repo/objects" / checksum.substr(0, 2) / (checksum.substr(2) + ".file");
    const auto saved = repoRoot / "saved-info-object";
    repo.reset();

    for (const auto &version : { "1", "2" }) {
        for (const bool missing : { true, false }) {
            SCOPED_TRACE(version);
            SCOPED_TRACE(missing);
            fs::rename(objectPath, saved);
            if (!missing) {
                std::ofstream(objectPath) << "{invalid json";
            }
            writeLegacyCache(original, version);

            auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
            ASSERT_TRUE(migrated) << migrated.error().message();
            EXPECT_EQ((*migrated)->getLayerItem(*appRef)->commit, app.commit);
            EXPECT_FALSE((*migrated)->hasActiveView(*appRef));
            EXPECT_TRUE(isReady(*(*migrated)->getLayerItem(*runtimeRef)));
            EXPECT_EQ(readCache()["version"], "3");

            fs::remove(objectPath);
            fs::rename(saved, objectPath);
        }
    }
}

TEST_F(RealRepoTest, VersionTwoMigrationSkipsInvalidRecordedReferences)
{
    const auto original = readCache();
    const auto app = repo->getLayerItem(*appRef).value();
    repo.reset();
    for (const bool deleted : { false, true }) {
        SCOPED_TRACE(deleted);
        auto document = original;
        for (auto &layer : document["layers"]) {
            if (layer["commit"] == app.commit) {
                layer["info"]["arch"] = nlohmann::json::array();
                layer["deleted"] = deleted;
            }
        }
        writeLegacyCache(std::move(document));

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        EXPECT_TRUE((*migrated)->getRefItems(*appRef).empty());
        EXPECT_TRUE(isReady(*(*migrated)->getLayerItem(*runtimeRef)));
        EXPECT_EQ(readCache()["version"], "3");
    }
}

TEST_F(RealRepoTest, LegacyLayoutAndStateMigrateTogether)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    writeLegacyCache(readCache(), "1");
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    EXPECT_FALSE((*migrated)->hasActiveView(*appRef));
    std::ifstream marker(repoRoot / ".version");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(marker), {}), LINGLONG_VERSION);
}

TEST_F(RealRepoTest, LegacyLayoutCompatibilityIsIndependentOfStateFormat)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto document = readCache();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_EQ(readCache(), document);
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    auto directory = (*loaded)->getLayerDir(*appRef);
    ASSERT_TRUE(directory);
    EXPECT_TRUE(directory->valid());
}

TEST_F(RealRepoTest, LegacyLayoutIsPreparedBeforeCacheRecovery)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_TRUE(fs::is_symlink(repoRoot / "layers" / original.commit));
    EXPECT_TRUE((*recovered)->hasActiveView(*appRef));
    EXPECT_TRUE((*recovered)->hasActiveView(*runtimeRef));
    EXPECT_EQ(readCache().at("version"), "3");
}

TEST_F(RealRepoTest, LegacyStateWithoutProgramVersionRunsLayoutAndStateSteps)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));
    writeLegacyCache(readCache(), "2");
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_FALSE((*migrated)->hasActiveView(*appRef));
}

TEST_F(RealRepoTest, UnsupportedStateIsPreservedAfterLayoutCompatibility)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    auto document = readCache();
    document["version"] = "999";
    const auto contents = document.dump();
    std::ofstream(repoRoot / "states.json") << contents;
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
    EXPECT_EQ(resolveOstreeRef("stable:" + branch), original.commit);
    std::ifstream after(repoRoot / "states.json");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), contents);
    std::ifstream marker(repoRoot / ".version");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(marker), {}), "1.5.0");
}

TEST_F(RealRepoTest, InvalidLegacyProgramVersionPreservesStateAndAllowsRetry)
{
    const auto original = readCache();
    repo.reset();
    for (const auto &version : { "1", "2" }) {
        writeLegacyCache(original, version);
        const auto legacy = readCache();
        std::ofstream(repoRoot / ".version") << "invalid-version";
        EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
        EXPECT_EQ(readCache(), legacy);

        std::ofstream(repoRoot / ".version") << "1.9.0";
        auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(retried) << retried.error().message();
        EXPECT_FALSE((*retried)->hasActiveView(*appRef));
        EXPECT_EQ(readCache().at("version"), "3");
    }
}

TEST_F(RealRepoTest, CurrentStateLoadingDoesNotDependOnProgramVersion)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = original.info.channel + "/" + original.info.id + "/" + original.info.version
      + "/" + original.info.arch.front() + "/" + original.info.packageInfoV2Module;
    setOstreeRef(branch, original.commit.c_str());
    const auto document = readCache();
    repo.reset();
    for (const auto &version : { "1.5.0", "invalid-version" }) {
        std::ofstream(repoRoot / ".version") << version;
        auto loaded = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(loaded) << loaded.error().message();
        EXPECT_EQ(readCache(), document);
        EXPECT_EQ(resolveOstreeRef("stable:" + branch), "");
    }
    ASSERT_TRUE(fs::remove(repoRoot / ".version"));
    EXPECT_TRUE(OSTreeRepo::loadFromPath(repoRoot));
    EXPECT_EQ(readCache(), document);
}

TEST_F(RealRepoTest, CurrentStateLoadPreservesLayerStates)
{
    const auto original = readCache();
    repo.reset();
    for (const auto state : { LayerState::CheckingOut,
                              LayerState::Merging,
                              LayerState::Ready,
                              LayerState::Removing }) {
        auto document = original;
        auto &layer = document["layers"][0];
        layer["state"] = state;
        layer["active"] = false;
        layer["deleted"] = state == LayerState::Removing;
        std::ofstream(repoRoot / "states.json") << document.dump();
        std::ofstream(repoRoot / ".version") << LINGLONG_VERSION;
        std::ofstream(repoRoot / "entries/state-marker") << "preserve exports";

        auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(loaded) << loaded.error().message();
        EXPECT_EQ(readCache(), document);
        EXPECT_TRUE(fs::exists(repoRoot / "entries/state-marker"));
    }
}

TEST_F(RealRepoTest, LegacyLayoutRecoveryReadsOldPackageInfoAndRuntimeMainModule)
{
    const auto ref = Reference::parse("main:org.example.legacy/1.0.0/x86_64").value();
    const auto sources = moduleSources(ref, { "runtime" }, "runtime");
    auto info = sources.front().directory.info();
    ASSERT_TRUE(info);
    auto oldInfo = nlohmann::json(*info);
    oldInfo["appid"] = oldInfo.at("id");
    oldInfo.erase("id");
    oldInfo.erase("channel");
    std::ofstream(sources.front().directory.path() / "info.json") << oldInfo.dump();
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto original = repo->getLayerItem(ref).value();
    ASSERT_EQ(original.info.packageInfoV2Module, "runtime");
    const auto branch = "main/org.example.legacy/1.0.0/x86_64/runtime";
    setOstreeRef(original);
    setOstreeRef(branch, original.commit.c_str());
    const auto oldDirectory = repoRoot / "layers" / branch;
    fs::create_directories(oldDirectory.parent_path());
    fs::rename(repoRoot / "layers" / original.commit, oldDirectory);
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    std::ofstream(repoRoot / ".version") << "1.5.0";
    repo.reset();

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    const auto retained = (*recovered)->getLayerItem(ref);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->commit, original.commit);
    EXPECT_EQ(retained->info.id, ref.id);
    EXPECT_EQ(retained->info.channel, "main");
    EXPECT_EQ(retained->info.packageInfoV2Module, "runtime");
    EXPECT_TRUE(isReady(*retained));
    EXPECT_TRUE((*recovered)->hasActiveView(ref));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit / "files/runtime"));
}

TEST_F(RealRepoTest, LegacyMigrationDeduplicatesCommitAliasesAndKeepsFirstRecord)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto baseline = readCache();
    repo.reset();
    for (const bool firstDeleted : { false, true }) {
        SCOPED_TRACE(firstDeleted);
        auto document = baseline;
        auto alias = nlohmann::json(original);
        alias["repo"] = "another-source";
        alias["deleted"] = firstDeleted;
        document["layers"].insert(document["layers"].begin(), alias);
        writeLegacyCache(std::move(document));

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        const auto retained = (*migrated)->getRefItems(*appRef);
        ASSERT_EQ(retained.size(), 1);
        EXPECT_EQ(retained.front().commit, original.commit);
        EXPECT_EQ(retained.front().repo, "another-source");
        EXPECT_EQ(retained.front().deleted.value_or(false), firstDeleted);
        EXPECT_EQ(isReady(retained.front()), !firstDeleted);
    }
}

TEST_F(RealRepoTest, LegacyMigrationLeavesMissingPayloadForReinstall)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto executable = repoRoot / "layers" / original.commit / "files/usr/bin/hello";
    ASSERT_TRUE(fs::remove(executable));
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    EXPECT_FALSE(fs::exists(executable));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));

    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto installed = repo->getLayerDir(*appRef);
    ASSERT_TRUE(installed);
    EXPECT_TRUE(fs::exists(installed->path() / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, LegacyMigrationAcceptsMissingDeletionMarks)
{
    for (const auto &version : { "1", "2" }) {
        writeLegacyCache(readCache(), version);
        auto document = readCache();
        for (auto &layer : document["layers"]) {
            layer.erase("deleted");
        }
        std::ofstream(repoRoot / "states.json") << document.dump();
        repo.reset();
        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
        EXPECT_FALSE(repo->hasActiveView(*appRef));
    }
}

TEST_F(RealRepoTest, LegacyMigrationLeavesMissingLayerDirectories)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto main = repo->getLayerItem(*appRef).value();
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto existing = repoRoot / "layers" / main.commit;
    const auto missing = repoRoot / "layers" / develop.commit;
    const auto baseline = readCache();
    ASSERT_TRUE(fs::remove(existing / "info.json"));
    ASSERT_GT(fs::remove_all(missing), 0);
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        writeLegacyCache(baseline, version);
        repo.reset();

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        EXPECT_FALSE(fs::exists(existing / "info.json"));
        EXPECT_FALSE(fs::exists(missing));
        EXPECT_FALSE(repo->hasActiveView(*appRef));
        EXPECT_EQ(repo->getLayerItem(*appRef)->commit, main.commit);
        EXPECT_EQ(repo->getLayerItem(*appRef, "develop")->commit, develop.commit);
    }
}

TEST_F(RealRepoTest, LegacyMigrationIgnoresInvalidMergesWithoutDroppingLayers)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto merged = repo->getMergedModuleDir(*appRef).value().path();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    const auto original = readCache();
    auto document = original;
    auto &records = document["merged"];
    records[0]["commits"][1] = runtime.commit;
    records.push_back(nlohmann::json::object());
    auto missing = original["merged"][0];
    missing["commits"][1] = std::string(64, 'd');
    records.push_back(missing);
    writeLegacyCache(std::move(document));
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    EXPECT_TRUE(readCache().at("merged").empty());
    EXPECT_TRUE(fs::exists(merged));
    EXPECT_EQ((*migrated)->getRefItems(*appRef).size(), 2);
    EXPECT_EQ((*migrated)->getUsableView(*appRef).size(), 1);
    EXPECT_TRUE(isReady(*(*migrated)->getLayerItem(*runtimeRef)));
}

TEST_F(RealRepoTest, LegacyMigrationLeavesPublicationToTheExportVersionCheck)
{
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        std::ofstream(repoRoot / "entries/old-marker") << "old entries";
        std::ofstream(repoRoot / "entries/.version") << LINGLONG_EXPORT_VERSION;
        writeLegacyCache(readCache(), version);
        repo.reset();

        auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();
        repo = std::move(*migrated);
        for (const auto &ref : { *appRef, *runtimeRef }) {
            auto retained = repo->getLayerItem(ref);
            ASSERT_TRUE(retained);
            EXPECT_TRUE(isReady(*retained));
            EXPECT_FALSE(repo->hasActiveView(ref));
        }
        ASSERT_TRUE(repo->fixExportAllEntries());
        EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));
        EXPECT_FALSE(repo->hasActiveView(*appRef));

        std::ofstream(repoRoot / "entries/.version") << "outdated";
        ASSERT_TRUE(repo->fixExportAllEntries());
        EXPECT_FALSE(fs::exists(repoRoot / "entries/old-marker"));
        EXPECT_TRUE(repo->hasActiveView(*appRef));
        std::ifstream versionFile(repoRoot / "entries/.version");
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(versionFile), {}),
                  LINGLONG_EXPORT_VERSION);
        EXPECT_EQ(readCache().at("version"), "3");
    }
}

TEST_F(RealRepoTest, LegacyMigrationRetainsInstalledViewWhenMergedDirectoryIsMissing)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary", "locale" })));
    ASSERT_EQ(repo->getDefaultView(newer).size(), 2);
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "doc" })));
    const auto expected = repo->getDefaultView(newer);
    ASSERT_EQ(expected.size(), 3);
    const auto unpublished = repo->getMergedModuleDir(newer);
    ASSERT_TRUE(unpublished);
    fs::rename(unpublished->path(), repoRoot / "unavailable-merge");
    const auto anotherRuntime =
      importLayer("org.deepin.runtime", "24", "runtime", "binary", { "files/runtime24" });
    ASSERT_TRUE(anotherRuntime);
    writeLegacyCache(readCache());
    repo.reset();

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();
    repo = std::move(*migrated);
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    const auto selected = repo->getDefaultView(newer);
    ASSERT_EQ(selected.size(), expected.size());
    EXPECT_FALSE(fs::exists(unpublished->path()));
    EXPECT_EQ(repo->getUsableView(newer).size(), 2);
    EXPECT_FALSE(repo->hasViewDirectory(newer, selected));
    for (const auto &item : expected) {
        EXPECT_TRUE(std::any_of(selected.begin(), selected.end(), [&](const auto &other) {
            return other.commit == item.commit;
        }));
    }
    EXPECT_FALSE(repo->hasActiveView(newer, selected));
    EXPECT_FALSE(repo->hasActiveView(*runtimeRef));
    EXPECT_FALSE(repo->hasActiveView(*anotherRuntime));
    const auto doc = repo->getLayerItem(newer, "doc");
    ASSERT_TRUE(doc);
    EXPECT_TRUE(isReady(*doc));
    EXPECT_FALSE(doc->deleted.value_or(false));
    EXPECT_EQ(repo->getRefItems(*appRef).size(), 2);
}

TEST_F(RealRepoTest, LegacyMigrationPreservesEntriesAndRetriesAfterSaveFailure)
{
    std::ofstream(repoRoot / "entries/old-marker") << "old entries";
    auto document = readCache();
    auto missing = nlohmann::json(repo->getLayerItem(*appRef).value());
    missing["commit"] = std::string(64, 'f');
    missing["info"]["module"] = "locale";
    document["layers"].push_back(std::move(missing));
    writeLegacyCache(std::move(document));
    const auto legacy = readCache();
    repo.reset();
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));

    auto migrated = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_FALSE(migrated);
    EXPECT_NE(migrated.error().message().find("cannot save migrated repository"),
              std::string::npos);
    EXPECT_EQ(readCache(), legacy);
    EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_TRUE(fs::exists(repoRoot / "entries/old-marker"));
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_FALSE((*retried)->hasActiveView(*appRef));
    EXPECT_FALSE((*retried)->hasActiveView(*runtimeRef));
    EXPECT_EQ((*retried)->getRefItems(*appRef).size(), 2);
    EXPECT_TRUE((*retried)->getLayerItem(*appRef, "locale"));
}

TEST_F(RealRepoTest, CurrentCacheDoesNotPublishReadyViewsDuringLoad)
{
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        layer["active"] = false;
    }
    if (document.contains("merged") && document["merged"].is_array()) {
        for (auto &merged : document["merged"]) {
            merged["active"] = false;
        }
    }
    std::ofstream(repoRoot / "states.json") << document.dump();
    std::ofstream(repoRoot / "entries/marker") << "unchanged";
    repo.reset();

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_FALSE((*loaded)->hasActiveView(*appRef));
    EXPECT_FALSE((*loaded)->hasActiveView(*runtimeRef));
    EXPECT_EQ(readCache(), document);
    EXPECT_TRUE(fs::exists(repoRoot / "entries/marker"));
}

TEST_F(RealRepoTest, DeferredRemovalChangesQueryAndList)
{
    ASSERT_TRUE(repo->getLayerItem(*appRef, "binary").has_value());

    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Deferred);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();
    EXPECT_TRUE(removed->empty());
    auto deleted = repo->listLocalBy(repoCacheQuery{ .id = appRef->id, .deleted = true });
    ASSERT_TRUE(deleted.has_value());
    ASSERT_EQ(deleted->size(), 1);

    // deleted items are hidden from listLocal.
    auto local = repo->listLocal();
    ASSERT_TRUE(local.has_value()) << local.error().message();
    EXPECT_EQ(local->size(), 1);
    EXPECT_EQ(local->front().id, "org.deepin.runtime");

    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto restored = repo->getLayerItem(*appRef);
    ASSERT_TRUE(restored) << restored.error().message();
    EXPECT_EQ(restored->state, LayerState::Ready);
    EXPECT_FALSE(restored->deleted.value_or(false));
}

TEST_F(RealRepoTest, DeferredRemovalWithdrawsEntriesAndPreservesContentUntilCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto items = repo->getRefItems(*appRef);
    const auto main = repo->getLayerItem(*appRef).value();
    const auto mergedPath = repo->getMergedModuleDir(*appRef)->path();
    const auto entry = repoRoot / "entries/share/applications/old.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit
                         / "files/share/applications/com.example.app.desktop",
                       entry);
    const auto wrapper = repoRoot / "entries/bin/apps" / appRef->id / "bin" / appRef->id;
    fs::create_directories(wrapper.parent_path());
    std::ofstream(wrapper) << "old wrapper";
    const auto wrapperLink = repoRoot / "entries/bin" / appRef->id;
    fs::remove(wrapperLink);
    fs::create_symlink(fs::path("apps") / appRef->id / "bin" / appRef->id, wrapperLink);
    const auto signature =
      repoRoot / "entries/share/deepin-elf-verify" / main.commit / ".elfsign/signature";
    fs::create_directories(signature.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit / "files/usr/bin/hello", signature);
    const auto runtimeCache = repoRoot / "cache" / main.commit / "ld.so.cache";
    fs::create_directories(runtimeCache.parent_path());
    std::ofstream(runtimeCache) << "cache still used by the running version";

    auto deferred = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    EXPECT_FALSE(fs::exists(wrapper));
    EXPECT_FALSE(fs::is_symlink(wrapperLink));
    EXPECT_TRUE(fs::exists(signature));
    EXPECT_TRUE(fs::exists(runtimeCache));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    const auto retained = repo->getRefItems(*appRef);
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Ready);
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
    }
    const auto generations = readCache().at("merged");
    ASSERT_EQ(generations.size(), 1);
    EXPECT_TRUE(generations.front().value("deleted", false));
    EXPECT_FALSE(generations.front().value("active", false));
    ASSERT_TRUE(repo->collectMerged({ appRef->toString() }));
    EXPECT_TRUE(fs::exists(mergedPath));

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_EQ(removed->size(), items.size());
    EXPECT_TRUE(repo->getRefItems(*appRef).empty());
    EXPECT_FALSE(fs::exists(signature));
    for (const auto &item : items) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(mergedPath));
}

TEST_F(RealRepoTest, NonAppRemovalPreservesAppEntriesAndRetainsSignaturesUntilCleanup)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    const auto entry = repoRoot / "entries/share/applications/published.desktop";
    fs::create_directories(entry.parent_path());
    const auto target =
      repo->getLayerDir(*appRef)->path() / "files/share/applications/com.example.app.desktop";
    fs::create_symlink(target, entry);
    const auto iconsDir = repoRoot / "entries/share/icons";
    fs::create_directories(iconsDir);
    const auto signature =
      repoRoot / "entries/share/deepin-elf-verify" / runtime.commit / ".elfsign/signature";
    fs::create_directories(signature.parent_path());
    fs::create_symlink(repoRoot / "layers" / runtime.commit / "files/usr/lib/libruntime.so",
                       signature);

    auto deferred = repo->remove(*runtimeRef, { "binary" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_TRUE(fs::exists(signature));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / runtime.commit));
    EXPECT_TRUE(fs::is_directory(iconsDir));
    EXPECT_EQ(fs::read_symlink(entry), target);
    EXPECT_TRUE(repo->isReferenceActive(*appRef));

    auto removed = repo->remove(runtime);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_EQ(removed->size(), 1);
    EXPECT_FALSE(fs::exists(signature.parent_path().parent_path()));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / runtime.commit));
    EXPECT_TRUE(fs::is_directory(iconsDir));
    EXPECT_EQ(fs::read_symlink(entry), target);
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
}

TEST_F(RealRepoTest, DeferredModuleRemovalPublishesRemainingReadyViewBeforeCleanup)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale", "develop" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto oldView = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "doc" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto entry = repoRoot / "entries/share/applications/develop.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / develop.commit / "files/develop", entry);

    auto deferred = repo->remove(*appRef, { "develop" }, RemoveMode::Deferred);
    ASSERT_TRUE(deferred) << deferred.error().message();
    EXPECT_TRUE(deferred->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
    EXPECT_TRUE(fs::exists(oldView / "files/develop"));
    auto retained = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->state, LayerState::Ready);
    EXPECT_TRUE(retained->deleted.value_or(false));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    std::vector<std::string> modules;
    auto selected = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(selected);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "doc", "locale"));
    EXPECT_TRUE(fs::exists(selected->path() / "files/doc"));
    EXPECT_FALSE(fs::exists(selected->path() / "files/develop"));
    const auto publishedPath = selected->path();

    auto removed = repo->remove(develop);
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->size(), 1);
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), publishedPath);
}

TEST_F(RealRepoTest, DeferredRemovalOfOldVersionKeepsNewVersionPublished)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto oldMain = repo->getLayerItem(*appRef).value();
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" })));
    ASSERT_TRUE(repo->activateReference(newer, *appRef));
    const auto newMain = repo->getLayerItem(newer).value();
    const auto entries = repoRoot / "entries/share/applications";
    fs::create_directories(entries);
    fs::create_symlink(repoRoot / "layers" / oldMain.commit / "files/usr/bin/hello",
                       entries / "old.desktop");
    fs::create_symlink(repoRoot / "layers" / newMain.commit / "files/binary",
                       entries / "new.desktop");
    const auto wrapper = repoRoot / "entries/bin/apps" / appRef->id / "bin" / appRef->id;
    fs::create_directories(wrapper.parent_path());
    std::ofstream(wrapper) << "new wrapper";
    const auto wrapperLink = repoRoot / "entries/bin" / appRef->id;
    fs::remove(wrapperLink);
    fs::create_symlink(fs::path("apps") / appRef->id / "bin" / appRef->id, wrapperLink);

    auto removed = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(removed) << removed.error().message();
    EXPECT_TRUE(removed->empty());
    EXPECT_FALSE(fs::is_symlink(entries / "old.desktop"));
    EXPECT_TRUE(fs::exists(entries / "new.desktop"));
    EXPECT_TRUE(fs::exists(wrapper));
    EXPECT_TRUE(fs::is_symlink(wrapperLink));
    EXPECT_TRUE(repo->isReferenceActive(newer));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / oldMain.commit));
}

TEST_F(RealRepoTest, DeferredEntriesFailureRetainsDeletedRecordsAndCanBeRetried)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto items = repo->getRefItems(*appRef);
    const auto main = repo->getLayerItem(*appRef).value();
    const auto entry = repoRoot / "entries/share/applications/old.desktop";
    fs::create_directories(entry.parent_path());
    fs::create_symlink(repoRoot / "layers" / main.commit / "files/usr/bin/hello", entry);
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block withdrawal";

    EXPECT_FALSE(repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred));
    const auto retained = repo->getRefItems(*appRef);
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Ready);
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_FALSE(repo->hasActiveView(*appRef));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    auto retried = repo->remove(*appRef, { "binary", "locale" }, RemoveMode::Deferred);
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_TRUE(retried->empty());
    EXPECT_FALSE(fs::is_symlink(entry));
    auto removed = repo->remove(items);
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->size(), items.size());
    EXPECT_TRUE(repo->getRefItems(*appRef).empty());
}

TEST_F(RealRepoTest, RemoveDeletesLayerAndCacheEntry)
{
    auto appItem = repo->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(appItem.has_value()) << appItem.error().message();
    auto commit = appItem->commit;

    auto runCache = repoRoot / "cache" / commit;
    fs::create_directories(runCache);
    std::ofstream(runCache / "ld.so.cache") << "runtime cache owned by PM";

    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();

    ASSERT_EQ(removed->size(), 1);
    EXPECT_EQ(removed->front().commit, commit);

    EXPECT_FALSE(repo->getLayerItem(*appRef, "binary").has_value());
    // after removal the checkpoint layer directory is gone
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / commit));
    EXPECT_TRUE(fs::exists(runCache / "ld.so.cache"));
}

TEST_F(RealRepoTest, BuilderRemoveDeletesAllModulesOfTheReference)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto items = repo->getRefItems(*appRef);
    ASSERT_EQ(items.size(), 3);

    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { appRef->toString() }, false));
    EXPECT_TRUE(repo->getRefItems(*appRef).empty());
    for (const auto &item : items) {
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    const auto merged = readCache().at("merged");
    ASSERT_FALSE(merged.empty());
    for (const auto &generation : merged) {
        EXPECT_TRUE(generation.value("deleted", false));
        EXPECT_FALSE(generation.value("active", false));
        EXPECT_TRUE(fs::is_directory(repoRoot / "merged" / generation.at("id").get<std::string>()));
    }
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
    ASSERT_TRUE(builder::cmdRemoveApp(*repo, { appRef->toString() }, false));
}

TEST_F(RealRepoTest, BuilderRemoveKeepsEveryModuleRemovingAfterCleanupFailure)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block module cleanup";
    auto removed = builder::cmdRemoveApp(*repo, { appRef->toString() }, false);
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(removed);

    const auto items = repo->getRefItems(*appRef);
    ASSERT_EQ(items.size(), 3);
    for (const auto &item : items) {
        EXPECT_TRUE(item.deleted.value_or(false));
        EXPECT_EQ(item.state, LayerState::Removing);
    }
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, RemovalPreparesTheRemainingViewBeforeCleanupAndCanBeRetried)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const bool isApp = ref == *appRef;
        const auto kind = isApp ? "app" : "runtime";
        ASSERT_TRUE(
          repo->importLayerDirs(moduleSources(ref, { "locale", "develop", "doc" }, kind)));
        ASSERT_TRUE(repo->activateReference(ref));
        const auto previous = repo->getMergedModuleDir(ref)->path();
        fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
        std::ofstream(repoRoot / "entries") << "block physical layer cleanup";
        EXPECT_FALSE(repo->remove(ref, { "develop", "doc" }, RemoveMode::Immediate));
        ASSERT_TRUE(fs::remove(repoRoot / "entries"));
        fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

        std::vector<std::string> modules;
        auto remaining = repo->getMergedModuleDir(ref, &modules);
        ASSERT_TRUE(remaining);
        EXPECT_NE(remaining->path(), previous);
        EXPECT_THAT(modules, testing::ElementsAre("binary", "locale"));
        EXPECT_FALSE(repo->hasActiveView(ref));
        EXPECT_FALSE(repo->isReferenceActive(ref));
        std::vector<LayerItem> removing;
        for (const auto &item : repo->getRefItems(ref)) {
            if (item.info.packageInfoV2Module != "develop"
                && item.info.packageInfoV2Module != "doc") {
                continue;
            }
            EXPECT_EQ(item.state, LayerState::Removing);
            EXPECT_TRUE(item.deleted.value_or(false));
            EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
            removing.push_back(item);
        }
        ASSERT_EQ(removing.size(), 2);
        const auto prepared = remaining->path();
        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened);
        repo = std::move(*reopened);
        ASSERT_TRUE(repo->remove(removing));
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
        EXPECT_EQ(repo->getMergedModuleDir(ref)->path(), prepared);
        // Ownership may remain unknown after a failed deletion; the Ready merge is usable.
        EXPECT_FALSE(repo->hasActiveView(ref));
        for (const auto &item : removing) {
            EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
        }
    }
}

TEST_F(RealRepoTest, InterruptedBatchRemovalRetainsAllRecordsUntilRetryCompletes)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop", "locale" })));
    const auto items = repo->getRefItems(*appRef);
    ASSERT_EQ(items.size(), 3);

    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block physical layer cleanup";
    EXPECT_FALSE(repo->remove(items));

    // Simulate interruption after the main layer was physically removed.
    const auto removing = repo->getRefItems(*appRef);
    const auto mainIt = std::find_if(removing.begin(), removing.end(), [](const auto &item) {
        return item.info.packageInfoV2Module == "binary";
    });
    ASSERT_NE(mainIt, removing.end());
    const auto main = *mainIt;
    ASSERT_EQ(main.state, LayerState::Removing);
    fs::remove_all(repoRoot / "layers" / main.commit);
    setOstreeRef(main);
    EXPECT_FALSE(repo->remove(items));
    const auto retained = repo->getRefItems(*appRef);
    ASSERT_EQ(retained.size(), items.size());
    for (const auto &item : retained) {
        EXPECT_EQ(item.state, LayerState::Removing);
        EXPECT_TRUE(item.deleted.value_or(false));
    }

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    ASSERT_EQ(removed->size(), items.size());
    for (const auto &item : items) {
        EXPECT_THAT(*removed, testing::Contains(testing::Field(&LayerItem::commit, item.commit)));
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }
    EXPECT_TRUE(repo->getRefItems(*appRef).empty());
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, RemovalPublishesAllRemainingReadyModulesOfActiveReferences)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const bool isApp = ref == *appRef;
        const auto kind = isApp ? "app" : "runtime";
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "locale", "develop" }, kind)));
        ASSERT_TRUE(repo->activateReference(ref));
        const auto oldView = repo->getMergedModuleDir(ref)->path();
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "doc" }, kind)));
        if (isApp) {
            EXPECT_EQ(repo->getMergedModuleDir(ref)->path(), oldView);
            EXPECT_FALSE(repo->isReferenceActive(ref));
        }
        const auto develop = repo->getLayerItem(ref, "develop").value();

        auto removed = repo->remove(ref, { "develop" }, RemoveMode::Immediate);
        ASSERT_TRUE(removed) << removed.error().message();
        EXPECT_TRUE(repo->isReferenceActive(ref));
        std::vector<std::string> modules;
        auto selected = repo->getMergedModuleDir(ref, &modules);
        ASSERT_TRUE(selected);
        EXPECT_THAT(modules, testing::ElementsAre("binary", "doc", "locale"));
        EXPECT_TRUE(fs::exists(selected->path() / "files/doc"));
        EXPECT_FALSE(fs::exists(selected->path() / "files/develop"));
        EXPECT_TRUE(fs::exists(oldView));

        // Reject a repeated removal without changing the published view or cache records.
        const auto currentView = selected->path();
        const auto beforeRepeat = readCache();
        auto repeated = repo->remove(develop);
        ASSERT_FALSE(repeated);
        EXPECT_THAT(repeated.error().message(), testing::HasSubstr("layer no longer exists"));
        EXPECT_EQ(repo->getMergedModuleDir(ref)->path(), currentView);
        EXPECT_EQ(readCache(), beforeRepeat);
        EXPECT_TRUE(repo->isReferenceActive(ref));

        ASSERT_TRUE(repo->remove(ref, { "locale", "doc" }, RemoveMode::Immediate));
        EXPECT_TRUE(repo->isReferenceActive(ref));
        EXPECT_TRUE(repo->getLayerItem(ref)->active.value_or(false));
        EXPECT_EQ(repo->getMergedModuleDir(ref)->path(),
                  repoRoot / "layers" / repo->getLayerItem(ref)->commit);
    }
}

TEST_F(RealRepoTest, RemovalDoesNotPublishAnInactiveAppVersion)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto newer = importLayer("com.example.app", "2.0.0", "app", "binary", { "files/new" });
    ASSERT_TRUE(newer);
    ASSERT_TRUE(repo->activateReference(*newer));
    const auto entry = repoRoot / "entries/share/applications/current.desktop";
    fs::create_directories(entry.parent_path());
    const auto target = repo->getLayerDir(*newer)->path() / "files/new";
    fs::create_symlink(target, entry);

    ASSERT_TRUE(repo->remove(*appRef, { "develop" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(*newer));
    EXPECT_EQ(fs::read_symlink(entry), target);
}

TEST_F(RealRepoTest, RemovingUnpublishedModulesPreservesTheActiveView)
{
    for (const bool mergedView : { false, true }) {
        const auto ref = Reference::parse(mergedView ? "stable:com.example.merged/1.0.0/x86_64"
                                                     : "stable:com.example.single/1.0.0/x86_64")
                           .value();
        const std::vector<std::string> initial = mergedView
          ? std::vector<std::string>{ "binary", "locale" }
          : std::vector<std::string>{ "binary" };
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, initial)));
        ASSERT_TRUE(repo->activateReference(ref));
        const auto active = repo->getMergedModuleDir(ref)->path();
        ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "develop", "doc" })));

        // A command-less main module would remove this stale wrapper during republication.
        const auto wrapper = repoRoot / "entries/bin/apps" / ref.id / "keep";
        fs::create_directories(wrapper.parent_path());
        std::ofstream(wrapper) << "leave the existing publication untouched";

        ASSERT_TRUE(repo->remove(ref, { "develop" }, RemoveMode::Immediate));
        EXPECT_TRUE(repo->hasActiveView(ref));
        EXPECT_FALSE(repo->isReferenceActive(ref));
        EXPECT_TRUE(isReady(repo->getLayerItem(ref, "doc").value()));
        EXPECT_TRUE(fs::exists(wrapper));
        std::vector<std::string> selected;
        auto view = repo->getMergedModuleDir(ref, &selected);
        ASSERT_TRUE(view);
        EXPECT_EQ(view->path(), active);
        EXPECT_EQ(selected, initial);
    }
}

TEST_F(RealRepoTest, RemovalPublicationFailureLeavesAReadyFallbackWithUnknownOwnership)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale", "develop" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "doc" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto doc = repo->getLayerItem(*appRef, "doc").value();

    // The merge uses OSTree objects, but publication must export the newly Ready doc layer.
    const auto docPath = repoRoot / "layers" / doc.commit;
    fs::rename(docPath, repoRoot / "saved-doc");
    EXPECT_FALSE(repo->remove(*appRef, { "develop" }, RemoveMode::Immediate));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / develop.commit));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    const auto retained = repo->getRefItems(*appRef);
    const auto removing = std::find_if(retained.begin(), retained.end(), [&](const auto &item) {
        return item.commit == develop.commit;
    });
    ASSERT_NE(removing, retained.end());
    EXPECT_EQ(removing->state, LayerState::Removing);

    fs::rename(repoRoot / "saved-doc", docPath);
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    std::vector<std::string> modules;
    auto fallback = repo->getMergedModuleDir(*appRef, &modules);
    ASSERT_TRUE(fallback);
    EXPECT_THAT(modules, testing::ElementsAre("binary", "doc", "locale"));
    EXPECT_TRUE(fs::exists(fallback->path() / "files/doc"));
    EXPECT_FALSE(repo->hasActiveView(*appRef));

    // Retrying cleanup does not infer publication ownership from the absence of Active.
    ASSERT_TRUE(repo->remove(develop));
    EXPECT_FALSE(repo->hasActiveView(*appRef));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), fallback->path());
    EXPECT_EQ(repo->getRefItems(*appRef).size(), 3);
    ASSERT_TRUE(repo->activateReference(*appRef));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_EQ(repo->getMergedModuleDir(*appRef)->path(), fallback->path());
}

TEST_F(RealRepoTest, RemoveGroupsModulesByReference)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const auto kind = ref == *appRef ? "app" : "runtime";
        ASSERT_TRUE(
          repo->importLayerDirs(moduleSources(ref, { "locale", "develop", "doc" }, kind)));
        ASSERT_TRUE(repo->activateReference(ref));
    }
    const auto previous = readCache().at("merged").size();
    std::vector<LayerItem> items;
    for (const auto &module : { "develop", "doc" }) {
        for (const auto &ref : { *appRef, *runtimeRef }) {
            items.push_back(repo->getLayerItem(ref, module).value());
        }
    }

    auto removed = repo->remove(items);
    ASSERT_TRUE(removed) << removed.error().message();
    ASSERT_EQ(removed->size(), items.size());
    for (const auto &item : items) {
        EXPECT_EQ(std::count_if(removed->begin(),
                                removed->end(),
                                [&](const auto &removedItem) {
                                    return removedItem.commit == item.commit;
                                }),
                  1);
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    }

    const auto merged = readCache().at("merged");
    EXPECT_EQ(merged.size(), previous + 2);
    for (const auto &generation : merged) {
        EXPECT_NE(generation.at("commits").size(), 3);
    }
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
        EXPECT_TRUE(repo->isReferenceActive(ref));
    }
}

TEST_F(RealRepoTest, RemoveReferencesRetainsCompletedGroupsWhenALaterGroupFails)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    auto stale = runtime;
    stale.commit = "missing-commit";

    auto removed = repo->remove(std::vector<LayerItem>{ stale, app });
    ASSERT_FALSE(removed);
    EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer no longer exists"));
    auto remainingApp = repo->listLocalBy({ .id = appRef->id });
    ASSERT_TRUE(remainingApp);
    EXPECT_TRUE(remainingApp->empty());
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / app.commit));
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / runtime.commit));

    auto retried = repo->remove(runtime);
    ASSERT_TRUE(retried) << retried.error().message();
    ASSERT_EQ(retried->size(), 1);
    EXPECT_EQ(retried->front().commit, runtime.commit);
}

TEST_F(RealRepoTest, CleanCreatesOnlyTheFinalMergeForEachReference)
{
    for (const auto &ref : { *appRef, *runtimeRef }) {
        const auto kind = ref == *appRef ? "app" : "runtime";
        ASSERT_TRUE(
          repo->importLayerDirs(moduleSources(ref, { "locale", "develop", "doc" }, kind)));
        ASSERT_TRUE(repo->activateReference(ref));
    }
    const auto previous = readCache().at("merged").size();
    auto items = repo->listLocalBy({});
    ASSERT_TRUE(items);
    std::vector<LayerItem> reserved;
    for (const auto &item : *items) {
        if (item.info.packageInfoV2Module == "binary"
            || item.info.packageInfoV2Module == "locale") {
            reserved.push_back(item);
        }
    }
    ASSERT_EQ(reserved.size(), 4);
    ASSERT_TRUE(repo->clean(reserved));
    const auto merged = readCache().at("merged");
    EXPECT_EQ(merged.size(), previous + 2);
    for (const auto &generation : merged) {
        EXPECT_NE(generation.at("commits").size(), 3);
    }
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "locale"));
    }
    EXPECT_TRUE(repo->isReferenceActive(*runtimeRef));
}

TEST_F(RealRepoTest, CleanRemovesPendingLayersWithInvalidVersionMetadata)
{
    const auto ref = Reference::parse("stable:com.example.invalid/1.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" })));
    const auto item = repo->getLayerItem(ref).value();
    auto document = readCache();
    for (auto &layer : document["layers"]) {
        if (layer["commit"] == item.commit) {
            layer["info"]["version"] = "invalid";
            layer["state"] = "merging";
        }
    }
    std::ofstream(repoRoot / "states.json") << document.dump();
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    repo = std::move(*reopened);
    auto reserved = repo->listLocalBy({ .deleted = false, .state = LayerState::Ready });
    ASSERT_TRUE(reserved);
    ASSERT_EQ(reserved->size(), 2);

    ASSERT_TRUE(repo->clean(*reserved));
    auto remaining = repo->listLocalBy({ .id = ref.id });
    ASSERT_TRUE(remaining);
    EXPECT_TRUE(remaining->empty());
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / item.commit));
    EXPECT_TRUE(isReady(repo->getLayerItem(*appRef).value()));
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
}

TEST_F(RealRepoTest, ExactRemovalBatchRejectsStaleItemsWithoutDeletingCurrentLayers)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto develop = repo->getLayerItem(*appRef, "develop").value();
    const auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "files/replacement") << "updated content";
    ASSERT_TRUE(repo->importLayerDir(LayerDir(source)));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported) << imported.error().message();
    ASSERT_NE(imported->commit, original.commit);

    // A retained generation can be cleaned without unsetting the replacement's ref.
    ASSERT_EQ(resolveOstreeRef(*imported), imported->commit);
    ASSERT_TRUE(repo->remove(original));
    EXPECT_EQ(repo->getLayerItem(*appRef)->commit, imported->commit);
    EXPECT_EQ(resolveOstreeRef(*imported), imported->commit);
    const auto before = readCache();
    for (const auto &items :
         std::vector<std::vector<LayerItem>>{ { original, develop }, { develop, original } }) {
        auto removed = repo->remove(items);
        ASSERT_FALSE(removed);
        EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer no longer exists"));
        EXPECT_EQ(readCache(), before);
        auto current = repo->getLayerItem(*appRef);
        ASSERT_TRUE(current);
        EXPECT_EQ(current->commit, imported->commit);
        EXPECT_TRUE(isReady(*current));
        EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef, "develop")));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / develop.commit));
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / current->commit / "files/replacement"));
    }
}

TEST_F(RealRepoTest, PruneRetainsRecordedStatesAndCollectsCommitsKeptOnlyByObsoletePins)
{
    ASSERT_TRUE(repo->importLayerDirs(
      moduleSources(*appRef, { "locale", "develop", "doc", "retired", "removing" })));
    auto retained = repo->getRefItems(*appRef);
    for (auto &item : retained) {
        const auto &module = item.info.packageInfoV2Module;
        if (module == "develop") {
            item.state = LayerState::CheckingOut;
        } else if (module == "doc") {
            item.state = LayerState::Merging;
        } else if (module == "retired" || module == "removing") {
            item.deleted = true;
            item.active = false;
            if (module == "removing") {
                item.state = LayerState::Removing;
            }
        }
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
        setOstreeRef(item);
        EXPECT_TRUE(resolveOstreeRef("local:linglong/layers/" + item.commit).empty());
    }

    auto orphanRef =
      importLayer("org.example.orphan", "1.0.0", "runtime", "binary", { "files/orphan" });
    ASSERT_TRUE(orphanRef);
    const auto orphan = repo->getLayerItem(*orphanRef).value();
    setOstreeRef(orphan);
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems(retained));
    ASSERT_TRUE(cache.commit());
    auto removing = orphan;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(orphan));
    ASSERT_TRUE(cache.commit());
    const auto obsoletePin = "local:linglong/layers/" + orphan.commit;
    setOstreeRef(obsoletePin, orphan.commit.c_str());

    ASSERT_TRUE(repo->prune());
    for (const auto &item : retained) {
        EXPECT_TRUE(hasOstreeCommit(item.commit)) << item.info.packageInfoV2Module;
    }
    EXPECT_FALSE(hasOstreeCommit(orphan.commit));
    EXPECT_TRUE(resolveOstreeRef(obsoletePin).empty());

    // Rebuilding a different module view still needs the retained trees and files.
    auto merged = repo->createTempMergedModuleDir(*appRef, { "binary", "locale" });
    ASSERT_TRUE(merged) << merged.error().message();
    EXPECT_TRUE(fs::exists(merged->path() / "files/locale"));
    EXPECT_TRUE(fs::exists(merged->path() / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, OrphanCleanupKeepsPendingLayersDeferredViewsAndUnrelatedRefs)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto merged = repo->getMergedModuleDir(*appRef).value().path();
    const auto locale = repo->getLayerItem(*appRef, "locale").value();
    ASSERT_TRUE(repo->remove(*appRef, { "locale" }, RemoveMode::Deferred));
    ASSERT_TRUE(repo->collectMerged({ appRef->toString() }));
    ASSERT_TRUE(fs::exists(merged));
    auto pending = repo->getLayerItem(*runtimeRef).value();
    pending.active = false;
    pending.state = LayerState::CheckingOut;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ pending }));
    ASSERT_TRUE(cache.commit());
    setOstreeRef("local:custom/backup", pending.commit.c_str());
    const auto stale = repoRoot / "merged" / std::string(64, 'e');
    ASSERT_TRUE(fs::create_directory(stale));

    ASSERT_TRUE(repo->cleanOrphans());
    EXPECT_FALSE(fs::exists(stale));
    EXPECT_TRUE(fs::exists(merged));
    EXPECT_EQ(resolveOstreeRef("local:custom/backup"), pending.commit);
    for (const auto &item : { pending, locale }) {
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / item.commit));
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
        EXPECT_TRUE(hasOstreeCommit(item.commit));
    }
}

TEST_F(RealRepoTest, PruneRetainsUnrecordedModuleRefsUntilTheyAreRemoved)
{
    auto legacyRef =
      importLayer("org.example.legacy", "1.0.0", "runtime", "binary", { "files/legacy" });
    ASSERT_TRUE(legacyRef);
    const auto legacy = repo->getLayerItem(*legacyRef).value();
    setOstreeRef(legacy, legacy.commit.c_str());
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    auto removing = legacy;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(legacy));
    ASSERT_TRUE(cache.commit());

    ASSERT_TRUE(repo->prune());
    EXPECT_TRUE(repo->getRefItems(*legacyRef).empty());
    EXPECT_EQ(resolveOstreeRef(legacy), legacy.commit);
    EXPECT_TRUE(hasOstreeCommit(legacy.commit));

    setOstreeRef(legacy);
    ASSERT_TRUE(repo->prune());
    EXPECT_FALSE(hasOstreeCommit(legacy.commit));
}

TEST_F(RealRepoTest, PruneDoesNotDeleteObjectsWhenARecordedCommitCannotBeTraversed)
{
    auto orphanRef =
      importLayer("org.example.orphan", "1.0.0", "runtime", "binary", { "files/orphan" });
    ASSERT_TRUE(orphanRef);
    const auto orphan = repo->getLayerItem(*orphanRef).value();
    setOstreeRef(orphan);
    auto missing = repo->getLayerItem(*appRef).value();
    missing.commit = std::string(64, 'f');
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    auto removing = orphan;
    removing.state = LayerState::Removing;
    removing.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ removing }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.deleteLayerItem(orphan));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.addLayerItem(missing));
    ASSERT_TRUE(cache.commit());

    auto pruned = repo->prune();
    ASSERT_FALSE(pruned);
    EXPECT_THAT(pruned.error().message(), testing::HasSubstr(missing.commit));
    EXPECT_TRUE(hasOstreeCommit(orphan.commit));
}

TEST_F(RealRepoTest, PruneAfterRemovalSucceeds)
{
    auto removed = repo->remove(*appRef, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();

    auto pruned = repo->prune();
    EXPECT_TRUE(pruned.has_value()) << pruned.error().message();
}

TEST_F(RealRepoTest, PruneWaitsForTheRepositoryWriter)
{
    using namespace std::chrono_literals;
    auto writer = std::make_unique<RepositoryWriteLock>(repoRoot);
    ASSERT_TRUE(*writer);
    std::promise<void> started;
    auto pruning = std::async(std::launch::async, [&] {
        started.set_value();
        return repo->prune();
    });
    started.get_future().wait();
    EXPECT_EQ(pruning.wait_for(50ms), std::future_status::timeout);

    writer.reset();
    auto pruned = pruning.get();
    ASSERT_TRUE(pruned) << pruned.error().message();
}

TEST_F(RealRepoTest, ConcurrentRepositoryInstancesPreserveBothImports)
{
    auto second = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(second);
    const auto firstRef = Reference::parse("stable:com.example.first/1.0.0/x86_64").value();
    const auto secondRef = Reference::parse("stable:com.example.second/1.0.0/x86_64").value();
    auto firstSources = moduleSources(firstRef, { "binary" });
    auto secondSources = moduleSources(secondRef, { "binary" });
    std::promise<void> start;
    auto ready = start.get_future().share();
    auto firstImport = std::async(std::launch::async, [&] {
        ready.wait();
        return repo->importLayerDirs(firstSources);
    });
    auto secondImport = std::async(std::launch::async, [&] {
        ready.wait();
        return (*second)->importLayerDirs(secondSources);
    });
    start.set_value();
    auto firstResult = firstImport.get();
    auto secondResult = secondImport.get();
    ASSERT_TRUE(firstResult) << firstResult.error().message();
    ASSERT_TRUE(secondResult) << secondResult.error().message();

    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    for (const auto &ref : { firstRef, secondRef }) {
        auto item = (*reopened)->getLayerItem(ref);
        ASSERT_TRUE(item);
        EXPECT_TRUE(isReady(*item));
    }
}

TEST_F(RealRepoTest, CleanPreservesReservedLayersAndDeletesAllOthers)
{
    auto reserved = repo->getLayerItem(*appRef);
    ASSERT_TRUE(reserved.has_value()) << reserved.error().message();

    auto runtimeItem = repo->getLayerItem(*runtimeRef);
    ASSERT_TRUE(runtimeItem);
    auto runCache = repoRoot / "cache" / runtimeItem->commit;
    fs::create_directories(runCache);
    std::ofstream(runCache / "ld.so.cache") << "runtime cache owned by PM";

    auto cleaned = repo->clean({ *reserved });
    ASSERT_TRUE(cleaned.has_value()) << cleaned.error().message();

    EXPECT_TRUE(repo->getLayerItem(*appRef));
    EXPECT_FALSE(repo->getLayerItem(*runtimeRef));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / reserved->commit));
    EXPECT_TRUE(fs::exists(runCache / "ld.so.cache"));
}

TEST_F(RealRepoTest, CheckoutRetryReusesAnAlreadyCompleteDirectory)
{
    auto pending = repo->getLayerItem(*appRef).value();
    const auto directory = repoRoot / "layers" / pending.commit;
    const auto modifiedAt = fs::last_write_time(directory);
    pending.state = LayerState::CheckingOut;
    pending.active = false;
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(cache.updateLayerItems({ pending }));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(repo->reloadCache());

    service::Task task;
    LayerView prepared;
    auto retried = repo->prepareModules(task, *appRef, { "binary" }, {}, &prepared);
    ASSERT_TRUE(retried) << retried.error().message();
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_EQ(prepared.front().commit, pending.commit);
    EXPECT_TRUE(isReady(prepared.front()));
    EXPECT_EQ(fs::last_write_time(directory), modifiedAt);
    EXPECT_TRUE(fs::exists(directory / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, CheckoutRetryRemovesLeftoverContentAndFileTypeConflicts)
{
    for (const bool directoryConflict : { false, true }) {
        SCOPED_TRACE(directoryConflict);
        const auto ref =
          Reference::parse(directoryConflict ? "stable:com.example.retry.directory/1.0.0/x86_64"
                                             : "stable:com.example.retry.file/1.0.0/x86_64")
            .value();
        auto sources = moduleSources(ref, { "binary" });
        fs::rename(repoRoot / "layers", repoRoot / "layers-saved");
        std::ofstream(repoRoot / "layers") << "interrupt module checkout";
        EXPECT_FALSE(repo->importLayerDirs(sources));
        ASSERT_TRUE(fs::remove(repoRoot / "layers"));
        fs::rename(repoRoot / "layers-saved", repoRoot / "layers");

        auto pending = repo->getLayerItem(ref);
        ASSERT_TRUE(pending);
        EXPECT_EQ(pending->state, LayerState::CheckingOut);
        const auto layerDir = repoRoot / "layers" / pending->commit;
        // An interrupted checkout may have already written metadata in the staging directory.
        const auto staging = repoRoot / "layers/.checkout";
        ASSERT_TRUE(fs::create_directories(staging / "files"));
        fs::copy_file(sources.front().directory.path() / "info.json", staging / "info.json");
        std::ofstream(staging / "extra") << "leftover root file";
        std::ofstream(staging / "files/stale") << "leftover nested file";
        if (directoryConflict) {
            fs::create_directories(staging / "files/binary");
            std::ofstream(staging / "files/binary/extra") << "directory in place of a file";
        } else {
            std::ofstream(staging / "files/binary") << "old file content";
        }

        service::Task task;
        auto retried = repo->prepareModules(task, ref, { "binary" }, {});
        ASSERT_TRUE(retried) << retried.error().message();
        EXPECT_FALSE(fs::exists(staging));
        EXPECT_TRUE(isReady(repo->getLayerItem(ref).value()));
        auto current = repo->getLayerDir(ref);
        ASSERT_TRUE(current);
        EXPECT_EQ(current->path(), layerDir);
        EXPECT_FALSE(fs::exists(current->path() / "extra"));
        EXPECT_FALSE(fs::exists(current->path() / "files/stale"));
        EXPECT_TRUE(fs::is_regular_file(current->path() / "files/binary"));
        std::ifstream binary(current->path() / "files/binary");
        std::string content;
        std::getline(binary, content);
        EXPECT_EQ(content, "binary");
    }
}

TEST_F(RealRepoTest, CleanRemovesIncompleteInstallationsAndPreservesReadyModules)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto developSources = moduleSources(*appRef, { "develop" });
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "interrupt module preparation";
    EXPECT_FALSE(repo->importLayerDirs(developSources));
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");

    const auto pendingRef = Reference::parse("stable:com.example.pending/1.0.0/x86_64").value();
    auto pendingSources = moduleSources(pendingRef, { "binary" });
    fs::rename(repoRoot / "layers", repoRoot / "layers-saved");
    std::ofstream(repoRoot / "layers") << "interrupt module checkout";
    EXPECT_FALSE(repo->importLayerDirs(pendingSources));
    ASSERT_TRUE(fs::remove(repoRoot / "layers"));
    fs::rename(repoRoot / "layers-saved", repoRoot / "layers");

    auto merging = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(merging);
    EXPECT_EQ(merging->state, LayerState::Merging);
    EXPECT_FALSE(merging->deleted.value_or(false));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / merging->commit));
    auto checkingOut = repo->getLayerItem(pendingRef);
    ASSERT_TRUE(checkingOut);
    EXPECT_EQ(checkingOut->state, LayerState::CheckingOut);
    EXPECT_FALSE(checkingOut->deleted.value_or(false));

    auto reserved = repo->listLocalBy({ .deleted = false, .state = LayerState::Ready });
    ASSERT_TRUE(reserved);
    ASSERT_EQ(reserved->size(), 2);
    auto cleaned = repo->clean(*reserved);
    ASSERT_TRUE(cleaned) << cleaned.error().message();

    EXPECT_EQ(repo->getModuleList(*appRef), (std::vector<std::string>{ "binary" }));
    EXPECT_TRUE(repo->isReferenceActive(*appRef));
    EXPECT_TRUE(isReady(repo->getLayerItem(*runtimeRef).value()));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_FALSE(fs::exists(repoRoot / "layers" / merging->commit));
    EXPECT_TRUE(repo->getRefItems(pendingRef).empty());
    auto merged = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(merged);
    EXPECT_TRUE(fs::exists(merged->path() / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, ClearReferenceAndLatestLocal)
{
    auto fuzzy = FuzzyReference::parse("com.example.app");
    ASSERT_TRUE(fuzzy.has_value());

    auto cleared = repo->clearReferenceLocal(*fuzzy, true);
    ASSERT_TRUE(cleared.has_value()) << cleared.error().message();
    EXPECT_EQ(cleared->id, "com.example.app");

    auto latest = repo->latestLocalReference(*fuzzy);
    ASSERT_TRUE(latest.has_value()) << latest.error().message();
    EXPECT_EQ(latest->version.toString(), "1.0.0");
}

TEST_F(RealRepoTest, ClearReferenceTreatsUnavailableLayersAsNotInstalled)
{
    auto item = repo->getLayerItem(*appRef);
    ASSERT_TRUE(item);
    const auto fuzzy = FuzzyReference::parse(appRef->toString()).value();
    RepoCache cache(repoRoot / "states.json");
    ASSERT_TRUE(cache.load());

    for (const auto &[state, deleted] :
         std::vector<std::pair<LayerState, bool>>{ { LayerState::CheckingOut, false },
                                                   { LayerState::Merging, false },
                                                   { LayerState::Ready, true },
                                                   { LayerState::Removing, true } }) {
        SCOPED_TRACE(nlohmann::json(state).dump() + (deleted ? ":deleted" : ":undeleted"));
        item->state = state;
        item->deleted = deleted;
        ASSERT_TRUE(cache.updateLayerItems({ *item }));
        ASSERT_TRUE(cache.commit());

        repo.reset();
        auto reopened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(reopened) << reopened.error().message();
        repo = std::move(*reopened);

        for (const bool semanticMatching : { false, true }) {
            auto result = repo->clearReferenceLocal(fuzzy, semanticMatching);
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppNotFoundFromLocal));
        }
    }
}

TEST_F(RealRepoTest, ClearReferencePreservesFuzzyVersionSemantics)
{
    auto imported =
      importLayer("com.example.semantic", "1.2.3", "app", "binary", { "files/usr/bin/semantic" });
    ASSERT_TRUE(imported.has_value());

    auto fuzzy = FuzzyReference::parse("com.example.semantic/1.2");
    ASSERT_TRUE(fuzzy.has_value()) << fuzzy.error().message();

    auto cleared = repo->clearReferenceLocal(*fuzzy, true);
    ASSERT_TRUE(cleared.has_value()) << cleared.error().message();
    EXPECT_EQ(cleared->version.toString(), "1.2.3");

    auto unmatched = repo->clearReferenceLocal(*fuzzy, false);
    ASSERT_FALSE(unmatched);
    EXPECT_EQ(unmatched.error().code(),
              static_cast<int>(utils::error::ErrorCode::LayerCompatibilityError));
}

TEST_F(RealRepoTest, ListLocalAppsReturnsLatestVersionPerApp)
{
    importLayer("com.example.app", "2.0.0", "app", "binary", { "files/usr/bin/hello2" });

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps.has_value()) << apps.error().message();
    // Only the latest version of com.example.app remains; runtime layers are
    // filtered out by kind.
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->at(0).id, "com.example.app");
    EXPECT_EQ(apps->at(0).version, "2.0.0");
}

TEST_F(RealRepoTest, ListLocalAppsKeepsArchitecturesSeparateAcrossChannels)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto prepared = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    const auto otherArch = Reference::parse("testing:com.example.app/2.0.0/arm64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(prepared, { "binary", "develop" })));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(otherArch, { "binary" })));

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps) << apps.error().message();
    ASSERT_EQ(apps->size(), 2);
    std::vector<Reference> defaults;
    for (const auto &info : *apps) {
        defaults.push_back(Reference::fromPackageInfo(info).value());
    }
    EXPECT_THAT(defaults, testing::UnorderedElementsAre(*appRef, otherArch));

    auto sources = repo->listLocalBy(
      { .id = appRef->id, .deleted = false, .architecture = "x86_64", .state = LayerState::Ready });
    ASSERT_TRUE(sources);
    EXPECT_THAT(
      *sources,
      testing::Contains(
        testing::Field(&LayerItem::info, testing::Field(&PackageInfoV2::channel, "testing"))));
    EXPECT_TRUE(isReady(*repo->getLayerItem(prepared)));
    EXPECT_FALSE(repo->hasActiveView(prepared));
}

TEST_F(RealRepoTest, ListLocalAppsUsesDefaultViewMainModuleMetadata)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    const auto oldInfo = repo->getLayerItem(*appRef)->info;
    const auto oldDirectory = repo->getMergedModuleDir(*appRef)->path();

    const auto sources = moduleSources(*appRef, { "binary" });
    const auto source = sources.front().directory.path();
    auto newInfo = oldInfo;
    newInfo.base = "stable:org.example.base/2.0.0/x86_64";
    newInfo.command = std::vector<std::string>{ "new-command" };
    std::ofstream(source / "info.json") << nlohmann::json(newInfo).dump();
    ASSERT_TRUE(repo->importLayerDirs(sources));
    ASSERT_FALSE(repo->hasActiveView(*appRef));

    auto apps = repo->listLocalApps();
    ASSERT_TRUE(apps);
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->front().base, newInfo.base);
    EXPECT_EQ(apps->front().command, newInfo.command);
    EXPECT_EQ(apps->front().packageInfoV2Module, "binary");

    const auto newDirectory = repo->getMergedModuleDir(*appRef)->path();
    ASSERT_NE(newDirectory, oldDirectory);
    fs::rename(newDirectory, repoRoot / "saved-new-merge");
    ASSERT_EQ(repo->getMergedModuleDir(*appRef)->path(), oldDirectory);

    apps = repo->listLocalApps();
    ASSERT_TRUE(apps);
    ASSERT_EQ(apps->size(), 1);
    EXPECT_EQ(apps->front().base, newInfo.base);
    EXPECT_EQ(apps->front().command, newInfo.command);
    auto request = runtime::UnresolvedLayer::create(*appRef, *repo);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->getPrimaryItem().info.base, oldInfo.base);
    EXPECT_EQ(request->getPrimaryItem().info.command, oldInfo.command);
}

TEST_F(RealRepoTest, ConfigHelpersAndSetConfig)
{
    EXPECT_EQ(repo->getConfig().defaultRepo, "stable");
    EXPECT_EQ(repo->getOrderedConfig().repos.size(), 1);

    auto byAlias = repo->getRepoByAlias("stable");
    ASSERT_TRUE(byAlias.has_value()) << byAlias.error().message();
    EXPECT_EQ(byAlias->url, "https://example.com/repo");
    EXPECT_FALSE(repo->getRepoByAlias("missing").has_value());

    RepoConfigV2 newCfg{
        .defaultRepo = "a",
        .repos = { Repo{ .name = "a", .priority = 2, .url = "http://a" },
                   Repo{ .name = "b", .priority = 1, .url = "http://b" } },
        .version = 2,
    };
    auto set = repo->setConfig(newCfg);
    ASSERT_TRUE(set.has_value()) << set.error().message();
    EXPECT_EQ(repo->getConfig().repos.size(), 2);
}

TEST_F(RealRepoTest, CreateWritesRuntimeHttp2Option)
{
    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, curlRuntimeSupportsHttp2());
}

TEST_F(RealRepoTest, SetConfigRefreshesRuntimeHttp2Option)
{
    auto updated = repo->getConfig();
    updated.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(repo->setConfig(updated).has_value());

    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, curlRuntimeSupportsHttp2());
}

TEST_F(RealRepoTest, ReloadReconcilesStaleHttp2Option)
{
    // Simulate an existing install that persisted http2=false before
    // automatic http2 switching was introduced.
    ASSERT_TRUE(setRemoteHttp2(repoRoot, "stable", false));

    auto expected = curlRuntimeSupportsHttp2();
    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened.has_value()) << reopened.error().message();
    repo = std::move(*reopened);

    auto http2 = readRemoteHttp2(repoRoot, "stable");
    ASSERT_TRUE(http2.has_value()) << "failed to read http2 option";
    EXPECT_EQ(*http2, expected);

    // The other persisted options must survive the reconciliation.
    const auto configPath = repoRoot / "repo" / "config";
    g_autoptr(GKeyFile) keyFile = g_key_file_new();
    g_autoptr(GError) loadErr = nullptr;
    ASSERT_TRUE(g_key_file_load_from_file(keyFile, configPath.c_str(), G_KEY_FILE_NONE, &loadErr))
      << "failed to load ostree config";
    const auto group = std::string("remote \"stable\"");
    g_autoptr(GError) gpgErr = nullptr;
    // gpg-verify is written as false on create and must survive reconciliation.
    EXPECT_FALSE(g_key_file_get_boolean(keyFile, group.c_str(), "gpg-verify", &gpgErr));
    g_autoptr(GError) spaceErr = nullptr;
    const auto minFreeSpace =
      g_key_file_get_string(keyFile, "core", "min-free-space-size", &spaceErr);
    EXPECT_STREQ(minFreeSpace, "600MB");
}

TEST_F(RealRepoTest, SetConfigPreservesDeletedLayersAcrossReload)
{
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred).has_value());
    auto before = repo->listLocalBy({});
    ASSERT_TRUE(before.has_value());
    auto expected = nlohmann::json(*before);

    auto config = repo->getConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(repo->setConfig(config).has_value());

    auto checkLayers = [&]() {
        auto items = repo->listLocalBy({});
        ASSERT_TRUE(items.has_value());
        EXPECT_EQ(nlohmann::json(*items), expected);
        auto deleted = repo->listLocalBy(repoCacheQuery{ .id = appRef->id, .deleted = true });
        ASSERT_TRUE(deleted.has_value());
        EXPECT_EQ(deleted->size(), 1);
        auto visible = repo->listLocalBy(repoCacheQuery{ .deleted = false });
        ASSERT_TRUE(visible.has_value());
        ASSERT_EQ(visible->size(), 1);
        EXPECT_EQ(visible->front().info.id, runtimeRef->id);
        EXPECT_EQ(nlohmann::json(repo->getConfig()), nlohmann::json(config));
    };
    checkLayers();

    repo.reset();
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened.has_value());
    repo = std::move(*reopened);
    checkLayers();
}

TEST_F(RealRepoTest, ReimportRepairsMissingModuleRef)
{
    const auto original = repo->getLayerItem(*appRef).value();
    ASSERT_EQ(resolveOstreeRef(original), original.commit);
    setOstreeRef(original);
    ASSERT_TRUE(resolveOstreeRef(original).empty());

    LayerView prepared;
    ASSERT_TRUE(
      repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app"), {}, &prepared));
    ASSERT_EQ(prepared.size(), 1);
    EXPECT_TRUE(isReady(prepared.front()));
    EXPECT_EQ(resolveOstreeRef(prepared.front()), prepared.front().commit);
}

TEST_F(RealRepoTest, ImportReportsRefWriteFailureAndCanRetryReadyModules)
{
    const auto ref = Reference::parse("stable:org.example.refwrite/1.0.0/x86_64").value();
    const auto sources = moduleSources(ref, { "binary", "develop" });
    const auto blocker = repoRoot / "repo/refs/remotes/local/stable" / ref.id;
    fs::create_directories(blocker.parent_path());
    std::ofstream(blocker) << "block module ref publication";

    EXPECT_FALSE(repo->importLayerDirs(sources));
    const auto prepared = repo->getRefItems(ref);
    ASSERT_EQ(prepared.size(), 2);
    for (const auto &item : prepared) {
        EXPECT_TRUE(isReady(item));
    }

    ASSERT_TRUE(fs::remove(blocker));
    LayerView retried;
    auto result = repo->importLayerDirs(sources, &retried);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_EQ(retried.size(), 2);
    for (const auto &item : retried) {
        EXPECT_TRUE(isReady(item));
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
    }
}

TEST_F(RealRepoTest, ExistingRepositoryWithoutCacheIsRebuiltWithDefaultLayerState)
{
    const auto app = repo->getLayerItem(*appRef).value();
    const auto runtime = repo->getLayerItem(*runtimeRef).value();
    EXPECT_EQ(resolveOstreeRef(app), app.commit);
    EXPECT_EQ(resolveOstreeRef(runtime), runtime.commit);
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered.has_value()) << recovered.error().message();
    auto layers = (*recovered)->listLocalBy({});
    ASSERT_TRUE(layers.has_value()) << layers.error().message();
    ASSERT_EQ(layers->size(), 2);
    EXPECT_EQ((*recovered)->getLayerItem(*appRef)->commit, app.commit);
    EXPECT_EQ((*recovered)->getLayerItem(*runtimeRef)->commit, runtime.commit);
    for (const auto &layer : *layers) {
        EXPECT_EQ(layer.state, LayerState::Ready);
        EXPECT_FALSE(layer.deleted.value_or(false));
    }
}

TEST_F(RealRepoTest, CacheRecoveryDeduplicatesCommitsAndSelectsFirstModuleRefspec)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto branch = appRef->channel + "/" + appRef->id + "/" + appRef->version.toString() + "/"
      + appRef->arch.toString() + "/binary";
    // Create the lexically last source first, and keep the original local ref as well.
    const std::vector<std::string> aliases{ "z-source:" + branch, "a-source:" + branch };
    for (const auto &refspec : aliases) {
        setOstreeRef(refspec, original.commit.c_str());
    }
    const auto pin = "a-pin:linglong/layers/" + original.commit;
    setOstreeRef(pin, original.commit.c_str());

    for (int recovery = 0; recovery < 2; ++recovery) {
        SCOPED_TRACE(recovery);
        repo.reset();
        ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
        auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
        ASSERT_TRUE(recovered) << recovered.error().message();
        repo = std::move(*recovered);

        const auto items = repo->getRefItems(*appRef);
        ASSERT_EQ(items.size(), 1);
        EXPECT_EQ(items.front().commit, original.commit);
        EXPECT_EQ(items.front().repo, "a-source");
        EXPECT_TRUE(isReady(items.front()));
        const auto directory = repo->getLayerDir(items.front());
        ASSERT_TRUE(directory);
        EXPECT_TRUE(fs::exists(directory->path() / "files/usr/bin/hello"));
        const auto all = repo->listLocalBy({});
        ASSERT_TRUE(all);
        EXPECT_EQ(all->size(), 2);

        for (const auto &refspec : aliases) {
            EXPECT_EQ(resolveOstreeRef(refspec), original.commit);
        }
        EXPECT_EQ(resolveOstreeRef(original), original.commit);
        EXPECT_EQ(resolveOstreeRef(pin), original.commit);
    }
}

TEST_F(RealRepoTest, CacheRecoveryKeepsDifferentCommitsOfDifferentPackageVersions)
{
    const auto original = repo->getLayerItem(*appRef).value();
    const auto newer = Reference::parse("stable:com.example.app/2.0.0/x86_64").value();
    LayerView prepared;
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(newer, { "binary" }), &prepared));
    ASSERT_EQ(prepared.size(), 1);
    ASSERT_NE(prepared.front().commit, original.commit);
    const LayerView expected{ original, prepared.front() };

    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    repo = std::move(*recovered);

    for (const auto &item : expected) {
        const auto ref = Reference::fromPackageInfo(item.info);
        ASSERT_TRUE(ref);
        const auto restored = repo->getRefItems(*ref);
        ASSERT_EQ(restored.size(), 1);
        EXPECT_EQ(restored.front().commit, item.commit);
        EXPECT_EQ(restored.front().repo, item.repo);
        EXPECT_TRUE(isReady(restored.front()));
    }
    const auto all = repo->listLocalBy({});
    ASSERT_TRUE(all);
    EXPECT_EQ(all->size(), 3);
}

TEST_F(RealRepoTest, CacheRecoveryRebuildsMergedModules)
{
    LayerView prepared;
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*appRef, { "binary", "develop", "locale" }), &prepared));
    for (const auto &item : prepared) {
        EXPECT_EQ(resolveOstreeRef(item), item.commit);
    }
    const auto previousMerged = repo->getMergedModuleDir(*appRef).value().path();
    const auto modifiedAt = fs::last_write_time(previousMerged);
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();

    EXPECT_THAT((*recovered)->getModuleList(*appRef),
                testing::ElementsAre("binary", "develop", "locale"));
    for (const auto &item : prepared) {
        auto restored = (*recovered)->getLayerItem(*appRef, item.info.packageInfoV2Module);
        ASSERT_TRUE(restored);
        EXPECT_EQ(restored->commit, item.commit);
        EXPECT_TRUE(isReady(*restored));
        EXPECT_EQ(restored->repo, "local");
    }
    auto merged = (*recovered)->getMergedModuleDir(*appRef);
    ASSERT_TRUE(merged) << merged.error().message();
    EXPECT_EQ(merged->path(), previousMerged);
    EXPECT_EQ(fs::last_write_time(merged->path()), modifiedAt);
    for (const auto &module : { "binary", "develop", "locale" }) {
        EXPECT_TRUE(fs::exists(merged->path() / "files" / module));
    }
}

TEST_F(RealRepoTest, CacheRecoveryStopsWhenContentPreparationFails)
{
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block recovered content preparation";
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));

    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));

    EXPECT_FALSE(fs::exists(repoRoot / "states.json"));
    EXPECT_FALSE(OSTreeRepo::loadFromPath(repoRoot));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    for (const auto &ref : { *appRef, *runtimeRef }) {
        EXPECT_TRUE(isReady(*(*retried)->getLayerItem(ref)));
        EXPECT_TRUE((*retried)->hasActiveView(ref));
    }
}

TEST_F(RealRepoTest, EmptyLegacyRepositoryCanRecoverWithoutLayerDirectories)
{
    const auto root = tempDir->path() / "empty-legacy-repo";
    ASSERT_TRUE(fs::create_directory(root));
    auto created = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    created->reset();
    ASSERT_TRUE(fs::remove(root / "states.json"));
    std::ofstream(root / ".version") << "1.0.0";

    auto recovered = OSTreeRepo::loadOrCreate(root, makeRepoConfig());
    ASSERT_TRUE(recovered) << recovered.error().message();
    auto local = (*recovered)->listLocal();
    ASSERT_TRUE(local);
    EXPECT_TRUE(local->empty());
    EXPECT_TRUE(fs::exists(root / "states.json"));
}

TEST_F(RealRepoTest, CacheRecoveryRetriesAfterFinalCommitFailure)
{
    repo.reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    ASSERT_TRUE(fs::create_directory(repoRoot / "temp-states.json"));
    std::ofstream(repoRoot / "entries/old-marker") << "old export";
    std::ofstream(repoRoot / ".version") << "1.9.0";

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_FALSE(recovered);
    EXPECT_FALSE(fs::exists(repoRoot / "states.json"));
    EXPECT_FALSE(fs::exists(repoRoot / "entries/old-marker"));
    std::ifstream marker(repoRoot / ".version");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(marker), {}), "1.9.0");

    ASSERT_TRUE(fs::remove(repoRoot / "temp-states.json"));
    auto retried = OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig());
    ASSERT_TRUE(retried) << retried.error().message();
    EXPECT_EQ(readCache().at("version"), "3");
    EXPECT_TRUE((*retried)->hasActiveView(*appRef));
    EXPECT_TRUE((*retried)->hasActiveView(*runtimeRef));
}

TEST_F(RealRepoTest, CorruptCacheIsPreservedWithoutRebuilding)
{
    repo.reset();
    std::ofstream(repoRoot / "states.json") << "broken cache";
    EXPECT_FALSE(OSTreeRepo::loadOrCreate(repoRoot, makeRepoConfig()));
    std::ifstream input(repoRoot / "states.json");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), "broken cache");
}

TEST_F(RealRepoTest, ImportRejectsOverlayIdentityChangesBeforeRecordingOrRetiringLayers)
{
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto original = repo->getLayerItem(*appRef).value();
    const auto source = LayerDir(repoRoot / "layersrc-com.example.app");
    const auto overlay = repoRoot / "metadata-overlay";
    ASSERT_TRUE(fs::create_directory(overlay));
    const auto before = readCache();
    const nlohmann::json originalInfo = original.info;
    const nlohmann::json changes = { { "id", "org.example.other" },
                                     { "version", "2.0.0" },
                                     { "channel", "testing" },
                                     { "arch", { "aarch64" } },
                                     { "module", "develop" } };

    for (auto it = changes.begin(); it != changes.end(); ++it) {
        SCOPED_TRACE(it.key());
        auto info = originalInfo;
        info[it.key()] = it.value();
        std::ofstream(overlay / "info.json") << info.dump();

        auto imported = repo->importLayerDir(source, { overlay });
        ASSERT_FALSE(imported);
        EXPECT_THAT(imported.error().message(),
                    testing::HasSubstr("imported metadata does not match the source module"));
        EXPECT_EQ(readCache(), before);
        EXPECT_EQ(repo->getLayerItem(*appRef)->commit, original.commit);
        EXPECT_TRUE(repo->isReferenceActive(*appRef));
    }

    std::ofstream(overlay / "info.json") << "invalid metadata";
    EXPECT_FALSE(repo->importLayerDir(source, { overlay }));
    EXPECT_EQ(readCache(), before);
}

TEST_F(RealRepoTest, ImportRecordsFinalMetadataAndContentFromOverlays)
{
    const auto source = LayerDir(repoRoot / "layersrc-com.example.app");
    const auto overlay = repoRoot / "metadata-overlay";
    ASSERT_TRUE(fs::create_directories(overlay / "files"));
    auto info = source.info().value();
    info.command = std::vector<std::string>{ "overlay-command" };
    std::ofstream(overlay / "info.json") << nlohmann::json(info).dump();
    std::ofstream(overlay / "files/overlay-only") << "overlay content";

    ASSERT_TRUE(repo->importLayerDir(source, { overlay }));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported);
    EXPECT_TRUE(isReady(*imported));
    EXPECT_EQ(nlohmann::json(imported->info), nlohmann::json(info));
    auto directory = repo->getLayerDir(*imported);
    ASSERT_TRUE(directory);
    EXPECT_EQ(nlohmann::json(directory->info().value()), nlohmann::json(imported->info));
    EXPECT_TRUE(fs::exists(directory->path() / "files/overlay-only"));
}

TEST_F(RealRepoTest, ImportReplacesPendingLayersWithCurrentInput)
{
    for (const auto state : { LayerState::CheckingOut, LayerState::Merging }) {
        const std::string module =
          state == LayerState::CheckingOut ? "retry-checkout" : "retry-merge";
        SCOPED_TRACE(module);
        auto sources = moduleSources(*appRef, { module });
        ASSERT_TRUE(repo->importLayerDirs(sources));
        auto original = repo->getLayerItem(*appRef, module).value();
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        original.state = state;
        ASSERT_TRUE(cache.updateLayerItems({ original }));
        ASSERT_TRUE(cache.commit());

        repo.reset();
        auto opened = OSTreeRepo::loadFromPath(repoRoot);
        ASSERT_TRUE(opened);
        repo = std::move(*opened);
        if (state == LayerState::CheckingOut) {
            ASSERT_TRUE(fs::remove_all(repoRoot / "layers" / original.commit));
        }
        const auto source = sources.front().directory.path();
        ASSERT_TRUE(fs::remove(source / "files" / module));
        std::ofstream(source / "files/current-input") << "new content";

        if (state == LayerState::CheckingOut) {
            auto imported = repo->importLayerDir(sources.front().directory);
            ASSERT_TRUE(imported) << imported.error().message();
        } else {
            auto imported = repo->importLayerDirs(sources);
            ASSERT_TRUE(imported) << imported.error().message();
        }
        auto current = repo->getLayerItem(*appRef, module);
        ASSERT_TRUE(current);
        EXPECT_TRUE(isReady(*current));
        EXPECT_NE(current->commit, original.commit);
        EXPECT_EQ(fs::exists(repoRoot / "layers" / original.commit), state == LayerState::Merging);
        EXPECT_TRUE(fs::exists(repoRoot / "layers" / current->commit / "files/current-input"));
        EXPECT_FALSE(fs::exists(repoRoot / "layers" / current->commit / "files" / module));
    }
}

TEST_F(RealRepoTest, ImportExtraModulesWithoutPrimaryRemainsPendingUntilRetried)
{
    const auto ref = Reference::parse("stable:org.example.needsprimary/1.0.0/x86_64").value();
    for (const auto &modules : { std::vector<std::string>{ "develop" },
                                 std::vector<std::string>{ "develop", "locale" } }) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        auto result = repo->importLayerDirs(moduleSources(ref, modules));
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), testing::HasSubstr("main module"));

        const auto pending = repo->getRefItems(ref);
        ASSERT_FALSE(pending.empty());
        for (const auto &item : pending) {
            EXPECT_NE(item.state, LayerState::Ready);
            EXPECT_TRUE(resolveOstreeRef(item).empty());
        }
        EXPECT_TRUE(repo->getModuleList(ref).empty());
        EXPECT_FALSE(repo->getLayerItem(ref));
        EXPECT_FALSE(repo->getMergedModuleDir(ref));
    }

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "binary" })));
    EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary"));
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(ref, { "develop", "locale" })));
    EXPECT_THAT(repo->getModuleList(ref), testing::ElementsAre("binary", "develop", "locale"));
    for (const auto &module : { "binary", "develop", "locale" }) {
        auto item = repo->getLayerItem(ref, module);
        ASSERT_TRUE(item);
        EXPECT_TRUE(isReady(*item));
        EXPECT_EQ(resolveOstreeRef(*item), item->commit);
    }
}

TEST_F(RealRepoTest, ImportedModuleIsMergedBeforeReturn)
{
    auto source = repoRoot / "layersrc-com.example.app";
    std::ifstream input(source / "info.json");
    auto info = nlohmann::json::parse(input);
    info["module"] = "develop";
    std::ofstream(source / "info.json") << info.dump();
    fs::create_directories(source / "files/usr/include");
    std::ofstream(source / "files/usr/include/hello.h") << "header";

    ASSERT_TRUE(repo->importLayerDir(LayerDir(source)));
    auto imported = repo->getLayerItem(*appRef, "develop");
    ASSERT_TRUE(imported) << imported.error().message();
    EXPECT_EQ(imported->state, LayerState::Ready);
    EXPECT_EQ(repo->getModuleList(*appRef), (std::vector<std::string>{ "binary", "develop" }));
    auto after = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(after) << after.error().message();
    EXPECT_TRUE(fs::exists(after->path() / "files/usr/include/hello.h"));
}

TEST_F(RealRepoTest, ImportReplacesExistingReferenceModule)
{
    const auto original = repo->getLayerItem(*appRef).value();
    auto source = repoRoot / "layersrc-com.example.app";
    std::ofstream(source / "files/replacement") << "updated";

    auto imported = repo->importLayerDir(LayerDir(source));
    ASSERT_TRUE(imported) << imported.error().message();

    auto items = repo->getRefItems(*appRef);
    ASSERT_EQ(items.size(), 2);
    auto current = repo->getLayerItem(*appRef);
    ASSERT_TRUE(current);
    EXPECT_NE(current->commit, original.commit);
    EXPECT_TRUE(isReady(*current));
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / original.commit));
    auto layer = repo->getLayerDir(*appRef);
    ASSERT_TRUE(layer) << layer.error().message();
    EXPECT_TRUE(fs::exists(layer->path() / "files/replacement"));
}

TEST_F(RealRepoTest, ImportReinstallsUnchangedDirectory)
{
    auto original = repo->getLayerItem(*appRef);
    ASSERT_TRUE(original);
    ASSERT_TRUE(fs::remove_all(repoRoot / "layers" / original->commit));

    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));
    auto imported = repo->getLayerItem(*appRef);
    ASSERT_TRUE(imported) << imported.error().message();
    EXPECT_EQ(imported->state, LayerState::Ready);
    EXPECT_TRUE(fs::exists(repoRoot / "layers" / imported->commit / "files/usr/bin/hello"));
}

TEST_F(RealRepoTest, RemovalFailureRetainsIntentAndResumesAfterReload)
{
    auto item = repo->getLayerItem(*appRef);
    ASSERT_TRUE(item);
    // ENOTDIR while unexporting sign data, without relying on permissions or uid.
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block sign data cleanup";
    EXPECT_FALSE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->getLayerItem(*appRef));
    auto removing = repo->listLocalBy(repoCacheQuery{ .id = appRef->id });
    ASSERT_TRUE(removing);
    ASSERT_EQ(removing->size(), 1);
    EXPECT_EQ(removing->front().state, LayerState::Removing);
    EXPECT_TRUE(removing->front().deleted.value_or(false));
    repo.reset();
    auto opened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(opened);
    repo = std::move(*opened);
    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    ASSERT_TRUE(repo->remove(*item));
    EXPECT_FALSE(repo->getLayerItem(*appRef));
    const auto afterRemoval = readCache();
    auto repeated = repo->remove(*item);
    ASSERT_FALSE(repeated);
    EXPECT_THAT(repeated.error().message(), testing::HasSubstr("layer no longer exists"));
    EXPECT_EQ(readCache(), afterRemoval);
}

TEST_F(RealRepoTest, ImportRetainsInterruptedRemovalWhileStagingDifferentContent)
{
    fs::rename(repoRoot / "entries", repoRoot / "entries-saved");
    std::ofstream(repoRoot / "entries") << "block sign data cleanup";
    EXPECT_FALSE(repo->remove(*appRef, { "binary" }, RemoveMode::Immediate));
    EXPECT_FALSE(repo->getLayerItem(*appRef));

    ASSERT_TRUE(fs::remove(repoRoot / "entries"));
    fs::rename(repoRoot / "entries-saved", repoRoot / "entries");
    std::ofstream(repoRoot / "layersrc-com.example.app/files/new-content") << "new input";
    ASSERT_TRUE(repo->importLayerDir(LayerDir(repoRoot / "layersrc-com.example.app")));

    auto items = repo->getRefItems(*appRef);
    ASSERT_EQ(items.size(), 2);
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
    EXPECT_TRUE(repo->getLayerDir(*appRef));
}

TEST_F(RealRepoTest, SequentialWritersRefreshCacheBeforeUpdatingConfig)
{
    auto second = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(second);
    ASSERT_TRUE(repo->remove(*appRef, { "binary" }, RemoveMode::Deferred));
    auto config = (*second)->getConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE((*second)->setConfig(config));
    auto reopened = OSTreeRepo::loadFromPath(repoRoot);
    ASSERT_TRUE(reopened);
    const auto items = (*reopened)->getRefItems(*appRef);
    ASSERT_FALSE(items.empty());
    for (const auto &item : items) {
        EXPECT_TRUE(item.deleted.value_or(false));
    }
}

TEST_F(RealRepoTest, GetMergedModuleDirFallsBackToLayerDir)
{
    auto merged = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(merged.has_value()) << merged.error().message();
    EXPECT_TRUE(fs::exists(merged->path() / "info.json"));
}

TEST_F(RealRepoTest, QueriesForMissingReferencesFail)
{
    auto missingRef = Reference::parse("stable:com.example.nope/1.0.0/x86_64");
    ASSERT_TRUE(missingRef.has_value());
    EXPECT_FALSE(repo->getLayerItem(*missingRef, "binary").has_value());
    EXPECT_FALSE(repo->getLayerDir(*missingRef, "binary").has_value());

    auto fuzzy = FuzzyReference::parse("com.example.nope");
    ASSERT_TRUE(fuzzy.has_value());
    EXPECT_FALSE(repo->clearReferenceLocal(*fuzzy, true).has_value());
}

TEST_F(RealRepoTest, ImportMergesMultipleModules)
{
    // Add a second (develop) module for the same app id/version/arch.
    auto developRef =
      importLayer("com.example.app", "1.0.0", "app", "develop", { "files/usr/include/hello.h" });
    ASSERT_TRUE(developRef.has_value());

    auto modules = repo->getModuleList(*appRef);
    EXPECT_EQ(modules, (std::vector<std::string>{ "binary", "develop" }));

    // getMergedModuleDir must now resolve the merged directory.
    auto resolved = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(resolved.has_value()) << resolved.error().message();
    EXPECT_TRUE(fs::is_directory(resolved->path()));
}

TEST_F(RealRepoTest, RemoveSkipsEmptyModuleNamesAndRejectsMissingTargets)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "develop" })));
    const auto original = readCache();
    const auto developPath = repo->getLayerDir(*appRef, "develop")->path();
    for (const auto mode : { RemoveMode::Immediate, RemoveMode::Deferred }) {
        for (const auto &modules : std::vector<std::vector<std::string>>{ {}, { "", "" } }) {
            auto removed = repo->remove(*appRef, modules, mode);
            ASSERT_TRUE(removed);
            EXPECT_TRUE(removed->empty());
            EXPECT_EQ(readCache(), original);
            EXPECT_TRUE(fs::exists(developPath));
        }
        for (const auto &modules :
             std::vector<std::vector<std::string>>{ { "missing" }, { "", "missing" } }) {
            auto removed = repo->remove(*appRef, modules, mode);
            ASSERT_FALSE(removed);
            EXPECT_THAT(removed.error().message(), testing::HasSubstr("layer not found"));
            EXPECT_EQ(readCache(), original);
        }
    }

    auto removed = repo->remove(*appRef, { "", "develop", "" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed);
    ASSERT_EQ(removed->size(), 1);
    EXPECT_EQ(removed->front().info.packageInfoV2Module, "develop");
    EXPECT_FALSE(fs::exists(developPath));
    EXPECT_FALSE(repo->getLayerItem(*appRef, "develop"));
    EXPECT_TRUE(isReady(*repo->getLayerItem(*appRef)));
}

TEST_F(RealRepoTest, RemoveRebuildsMergedModulesForReference)
{
    auto developRef =
      importLayer("com.example.app", "1.0.0", "app", "develop", { "files/develop" });
    ASSERT_TRUE(developRef.has_value());
    ASSERT_TRUE(repo->activateReference(*appRef));
    auto localeRef = importLayer("com.example.app", "1.0.0", "app", "locale", { "files/locale" });
    ASSERT_TRUE(localeRef.has_value());
    ASSERT_TRUE(repo->activateReference(*appRef));

    auto before = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(before.has_value()) << before.error().message();
    const auto previousMergedDir = before->path();
    EXPECT_TRUE(fs::exists(previousMergedDir / "files/develop"));
    EXPECT_TRUE(fs::exists(previousMergedDir / "files/locale"));

    auto removed = repo->remove(*appRef, { "develop" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed.has_value()) << removed.error().message();

    auto after = repo->getMergedModuleDir(*appRef);
    ASSERT_TRUE(after.has_value()) << after.error().message();
    EXPECT_FALSE(fs::exists(after->path() / "files/develop"));
    EXPECT_TRUE(fs::exists(after->path() / "files/locale"));
    EXPECT_TRUE(fs::exists(previousMergedDir));
    ASSERT_TRUE(repo->collectMerged({}));
    EXPECT_FALSE(fs::exists(previousMergedDir));
}

TEST_F(RealRepoTest, BuilderProjectRecordsModuleCommitsWithoutPersistingTemporaryView)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    api::types::v1::BuilderProject project;
    project.version = "1";
    project.package.id = "org.test.Build";
    project.package.kind = "app";
    project.package.version = "1.0.0";
    project.base = runtimeRef->toString();
    api::types::v1::BuilderProjectLock lock{
        .dependencies = { { *project.base,
                            { { "binary", "develop" }, runtimeRef->toString() },
                            "base" } },
        .sources = {},
        .version = 1
    };
    runtime::RunContext context(*repo);
    auto resolved = context.resolve(project, repoRoot / "build-output", lock);
    ASSERT_TRUE(resolved) << resolved.error().message();
    const auto config = context.getConfig();
    ASSERT_TRUE(config.modules);
    const std::map<std::string, std::string> expected{
        { "binary", repo->getLayerItem(*runtimeRef, "binary")->commit },
        { "develop", repo->getLayerItem(*runtimeRef, "develop")->commit }
    };
    EXPECT_EQ(config.modules->at(runtimeRef->toString()), expected);
    const auto directory = context.getBaseLayerPath();
    ASSERT_TRUE(directory);
    EXPECT_TRUE(fs::exists(*directory / "files/develop"));
    EXPECT_FALSE(fs::exists(*directory / "files/locale"));

    const auto serialized = nlohmann::json(config).dump();
    const auto restoredConfig =
      nlohmann::json::parse(serialized).get<api::types::v1::RunContextConfig>();
    runtime::RunContext restored(*repo);
    EXPECT_FALSE(restored.resolve(restoredConfig));
}

TEST_F(RealRepoTest, RunContextRestoresRetiredExactCommitsButRejectsMissingMerge)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    const auto oldView = repo->getDefaultView(*runtimeRef);
    const auto oldDirectory = repo->getMergedModuleDir(*runtimeRef)->path();
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = runtimeRef->toString();
    config.extensions = std::map<std::string, std::vector<std::string>>{};
    config.modules = std::map<std::string, std::map<std::string, std::string>>{};
    for (const auto &item : oldView) {
        (*config.modules)[*config.base][item.info.packageInfoV2Module] = item.commit;
    }
    runtime::RunContext original(*repo);
    ASSERT_TRUE(original.resolve(config));

    auto sources = moduleSources(*runtimeRef, { "binary" }, "runtime");
    std::ofstream(sources.front().directory.path() / "files/replacement") << "new generation";
    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDirs(sources, &replacement));
    ASSERT_TRUE(repo->activateReference(*runtimeRef, std::nullopt, replacement));
    const auto oldPrimary =
      repo->getLayerItemByCommit(*runtimeRef,
                                 "binary",
                                 config.modules->at(*config.base).at("binary"));
    ASSERT_TRUE(oldPrimary);
    EXPECT_TRUE(oldPrimary->deleted.value_or(false));
    EXPECT_EQ(oldPrimary->state, LayerState::Ready);

    runtime::RunContext restored(*repo);
    ASSERT_TRUE(restored.resolve(config));
    EXPECT_EQ(restored.getContainerId(), original.getContainerId());
    EXPECT_EQ(*restored.getBaseLayerPath(), oldDirectory);
    EXPECT_EQ(restored.getBaseLayer()->getPrimaryItem().commit, oldPrimary->commit);
    EXPECT_FALSE(fs::exists(*restored.getBaseLayerPath() / "files/replacement"));

    fs::remove_all(oldDirectory);
    const auto cacheBefore = readCache();
    runtime::RunContext missing(*repo);
    EXPECT_FALSE(missing.resolve(config));
    EXPECT_FALSE(fs::exists(oldDirectory));
    EXPECT_EQ(readCache(), cacheBefore);
}

TEST_F(RealRepoTest, TemporaryLegacyMainModulePreservesMergePrecedence)
{
    auto reference =
      importLayer("org.test.LegacyBase", "1.0.0", "base", "runtime", { "files/main" });
    ASSERT_TRUE(reference);
    auto sources = moduleSources(*reference, { "develop", "locale" }, "base");
    for (const auto &source : sources) {
        const auto module = source.directory.path().filename().string();
        std::ofstream(source.directory.path() / "files/shared") << module;
    }
    ASSERT_TRUE(repo->importLayerDirs(sources));
    const auto merged = repo->getMergedModuleDir(*reference);
    ASSERT_TRUE(merged);
    std::ifstream originalFile(merged->path() / "files/shared");
    const std::string expected{ std::istreambuf_iterator<char>(originalFile), {} };
    ASSERT_FALSE(expected.empty());

    std::map<std::string, std::string> modules;
    for (const auto &item : repo->getDefaultView(*reference)) {
        modules[item.info.packageInfoV2Module] = item.commit;
    }
    fs::remove_all(merged->path());
    auto resolved = repo->createTempMergedModuleDirForView(*reference, modules);
    ASSERT_TRUE(resolved) << resolved.error().message();
    std::ifstream recreatedFile(resolved->path() / "files/shared");
    const std::string actual{ std::istreambuf_iterator<char>(recreatedFile), {} };
    EXPECT_EQ(actual, expected);
}

TEST_F(RealRepoTest, ResolvedLayerOwnsTemporaryViewAfterRequestDestruction)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    fs::path temporary;
    {
        std::optional<runtime::ResolvedLayer> resolved;
        {
            auto request = runtime::UnresolvedLayer::create(*runtimeRef, *repo);
            ASSERT_TRUE(request) << request.error().message();
            auto result = request->resolve(*repo,
                                           std::vector<std::string>{ "binary", "develop" },
                                           std::nullopt,
                                           true);
            ASSERT_TRUE(result) << result.error().message();
            resolved = std::move(*result);
        }
        auto moved = std::move(*resolved);
        resolved.reset();
        temporary = moved.getLayerDir().path();
        EXPECT_TRUE(fs::exists(temporary / "files/develop"));
        EXPECT_FALSE(fs::exists(temporary / "files/locale"));
        EXPECT_EQ(moved.getModules().size(), 2);
        EXPECT_EQ(moved.getModules().at("binary"), moved.getPrimaryItem().commit);
    }
    EXPECT_FALSE(fs::exists(temporary));
}

TEST_F(RealRepoTest, RuntimeLayerRequiresPrimaryInRecordedView)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    const auto develop = repo->getLayerItem(*runtimeRef, "develop")->commit;
    const auto locale = repo->getLayerItem(*runtimeRef, "locale")->commit;
    const std::vector<std::map<std::string, std::string>> viewsWithoutPrimary{
        {},
        { { "develop", develop } },
        { { "develop", develop }, { "locale", locale } }
    };

    for (const auto &modules : viewsWithoutPrimary) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        EXPECT_FALSE(runtime::UnresolvedLayer::create(*runtimeRef, *repo, modules));
    }
}

TEST_F(RealRepoTest, RuntimeLayerRequiresPrimaryAfterModuleSelection)
{
    ASSERT_TRUE(
      repo->importLayerDirs(moduleSources(*runtimeRef, { "develop", "locale" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    auto layer = runtime::UnresolvedLayer::create(*runtimeRef, *repo);
    ASSERT_TRUE(layer) << layer.error().message();

    for (const auto &modules : { std::vector<std::string>{ "develop" },
                                 std::vector<std::string>{ "develop", "locale" } }) {
        SCOPED_TRACE(nlohmann::json(modules).dump());
        EXPECT_FALSE(layer->resolve(*repo, modules));
    }

    EXPECT_FALSE(layer->resolve(*repo, std::nullopt, std::vector<std::string>{ "binary" }));
}

TEST_F(RealRepoTest, RuntimeLayerDefersExtraModuleValidationUntilResolution)
{
    const auto primary = repo->getLayerItem(*runtimeRef).value();
    const std::map<std::string, std::string> modules{ { "binary", primary.commit },
                                                      { "develop", std::string(64, '0') } };
    auto layer = runtime::UnresolvedLayer::create(*runtimeRef, *repo, modules);
    ASSERT_TRUE(layer) << layer.error().message();
    EXPECT_EQ(layer->getPrimaryItem().commit, primary.commit);
    EXPECT_FALSE(layer->resolve(*repo));
}

TEST_F(RealRepoTest, RunContextRejectsMissingOrMismatchedRecordedCommits)
{
    const auto binary = repo->getLayerItem(*runtimeRef).value();
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = runtimeRef->toString();
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", binary.commit } } }
    };
    runtime::RunContext valid(*repo);
    ASSERT_TRUE(valid.resolve(config));

    std::vector<api::types::v1::RunContextConfig> invalid;
    auto changed = config;
    changed.modules.reset();
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base)["binary"] = std::string(64, '0');
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base)["binary"] = repo->getLayerItem(*appRef)->commit;
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base) = { { "develop", binary.commit } };
    invalid.push_back(changed);
    changed = config;
    changed.modules->at(*config.base).clear();
    invalid.push_back(changed);
    changed = config;
    changed.modules->clear();
    invalid.push_back(changed);
    for (const auto &candidate : invalid) {
        SCOPED_TRACE(nlohmann::json(candidate).dump());
        runtime::RunContext context(*repo);
        EXPECT_FALSE(context.resolve(candidate));
    }

    for (const auto state :
         { LayerState::CheckingOut, LayerState::Merging, LayerState::Removing }) {
        auto pending = binary;
        pending.state = state;
        pending.deleted = state == LayerState::Removing;
        RepoCache cache(repoRoot / "states.json");
        ASSERT_TRUE(cache.load());
        ASSERT_TRUE(cache.updateLayerItems({ pending }));
        ASSERT_TRUE(cache.commit());
        ASSERT_TRUE(repo->reloadCache());
        runtime::RunContext context(*repo);
        EXPECT_FALSE(context.resolve(config));
    }
}

TEST_F(RealRepoTest, RunContextModuleChangesUseNewIdentity)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = runtimeRef->toString();
    config.extensions = std::map<std::string, std::vector<std::string>>{};
    config.modules = std::map<std::string, std::map<std::string, std::string>>{
        { *config.base, { { "binary", repo->getLayerItem(*runtimeRef)->commit } } }
    };
    runtime::RunContext original(*repo);
    ASSERT_TRUE(original.resolve(config));
    EXPECT_EQ(original.getContainerId(), runtime::genContainerID(config));

    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*runtimeRef, { "develop" }, "runtime")));
    ASSERT_TRUE(repo->activateReference(*runtimeRef));
    auto updatedConfig = config;
    for (const auto &item : repo->getDefaultView(*runtimeRef)) {
        (*updatedConfig.modules)[*config.base][item.info.packageInfoV2Module] = item.commit;
    }
    runtime::RunContext updated(*repo);
    ASSERT_TRUE(updated.resolve(updatedConfig));
    EXPECT_NE(updated.getContainerId(), original.getContainerId());

    runtime::RunContext restored(*repo);
    ASSERT_TRUE(restored.resolve(config));
    EXPECT_EQ(restored.getContainerId(), original.getContainerId());
    EXPECT_FALSE(fs::exists(*restored.getBaseLayerPath() / "files/develop"));
}

TEST_F(RealRepoTest, CreateTempMergedModuleDirWorks)
{
    auto developRef =
      importLayer("com.example.app", "1.0.0", "app", "develop", { "files/usr/include/hello.h" });
    ASSERT_TRUE(developRef.has_value());

    ASSERT_TRUE(fs::is_directory(repoRoot / "merged"));

    auto tmp = repo->createTempMergedModuleDir(*appRef, { "binary", "develop" });
    ASSERT_TRUE(tmp.has_value()) << tmp.error().message();
    EXPECT_TRUE(fs::is_directory(tmp->path()));

    // missing module reports an error
    auto missing = repo->createTempMergedModuleDir(*appRef, { "binary", "develop", "nope" });
    EXPECT_FALSE(missing.has_value());
    // unknown ref reports an error
    auto missingRef = Reference::parse("stable:com.example.gone/1.0.0/x86_64");
    ASSERT_TRUE(missingRef.has_value());
    EXPECT_FALSE(repo->createTempMergedModuleDir(*missingRef, { "binary" }).has_value());

    std::error_code ec;
    fs::remove_all(tmp->path(), ec);
}

TEST_F(RealRepoTest, ListLocalByQuery)
{
    auto all = repo->listLocalBy(repoCacheQuery{ .id = "com.example.app" });
    ASSERT_TRUE(all.has_value()) << all.error().message();
    ASSERT_EQ(all->size(), 1);
    EXPECT_EQ(all->front().info.id, "com.example.app");

    auto runtime = repo->listLocalBy(repoCacheQuery{ .id = "org.deepin.runtime" });
    ASSERT_TRUE(runtime.has_value()) << runtime.error().message();
    ASSERT_EQ(runtime->size(), 1);
    EXPECT_EQ(runtime->front().info.id, "org.deepin.runtime");
}

// Understandable: upgradableApps needs the remote side, which is mocked while
// the local side runs against a real repo containing a committed app layer.
class RealRepoUpgradeMock : public linglong::repo::OSTreeRepo
{
public:
    explicit RealRepoUpgradeMock(const fs::path &path)
        : OSTreeRepo(path)
    {
    }

    using linglong::repo::OSTreeRepo::openExisting;

    MOCK_METHOD(utils::error::Result<linglong::package::ReferenceWithRepo>,
                latestRemoteReference,
                (const FuzzyReference &fuzzyRef, const std::string &module),
                (override, const, noexcept));
};

TEST_F(RealRepoTest, UpgradableAppsUsesOnlyTheDefaultAppAcrossChannels)
{
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(*appRef, { "locale" })));
    ASSERT_TRUE(repo->activateReference(*appRef));
    const auto prepared = Reference::parse("testing:com.example.app/2.0.0/x86_64").value();
    ASSERT_TRUE(repo->importLayerDirs(moduleSources(prepared, { "binary" })));

    auto mock = std::make_unique<RealRepoUpgradeMock>(repoRoot);
    ASSERT_TRUE(mock->openExisting(makeRepoConfig()));
    const auto remote = Reference::parse("stable:com.example.app/1.1.0/x86_64").value();
    EXPECT_CALL(*mock, latestRemoteReference(testing::_, "binary"))
      .WillOnce([&](const FuzzyReference &query, const std::string &) {
          EXPECT_EQ(query.id, appRef->id);
          EXPECT_EQ(query.channel, appRef->channel);
          return utils::error::Result<package::ReferenceWithRepo>{
              package::ReferenceWithRepo{ makeRepoConfig().repos.front(), remote }
          };
      });

    auto upgrades = mock->upgradableApps();
    ASSERT_TRUE(upgrades) << upgrades.error().message();
    ASSERT_EQ(upgrades->size(), 1);
    EXPECT_EQ(upgrades->front().first, *appRef);
    EXPECT_EQ(upgrades->front().second.reference, remote);
}

TEST_F(RealRepoTest, UpgradableAppsDetectsNewerRemote)
{
    // The repo already contains com.example.app/1.0.0 from SetUp. Re-open it
    // through the mock subclass so the remote lookup can be stubbed.
    auto mock = std::make_unique<RealRepoUpgradeMock>(repoRoot);
    auto init = mock->openExisting(makeRepoConfig());
    ASSERT_TRUE(init.has_value()) << init.error().message();

    auto remoteRef = Reference::parse("stable:com.example.app/2.0.0/x86_64");
    ASSERT_TRUE(remoteRef.has_value());
    EXPECT_CALL(*mock, latestRemoteReference(testing::_, testing::_))
      .WillOnce(::testing::Return(linglong::package::ReferenceWithRepo{
        .repo = linglong::api::types::v1::Repo{ .name = "stable",
                                                .priority = 0,
                                                .url = "https://example.com/repo" },
        .reference = *remoteRef,
      }));

    auto upgradeList = mock->upgradableApps();
    ASSERT_TRUE(upgradeList.has_value()) << upgradeList.error().message();
    ASSERT_EQ(upgradeList->size(), 1);
    EXPECT_EQ(upgradeList->at(0).first.version.toString(), "1.0.0");
    EXPECT_EQ(upgradeList->at(0).second.reference.version.toString(), "2.0.0");
}

class LocalRemoteRepoTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        sourceRoot = tempDir->path() / "source";
        remoteRoot = tempDir->path() / "remote";
        consumerRoot = tempDir->path() / "consumer";
        ASSERT_TRUE(fs::create_directories(sourceRoot));

        auto sourceConfig = makeRepoConfig();
        auto created = OSTreeRepo::loadOrCreate(sourceRoot, sourceConfig);
        ASSERT_TRUE(created.has_value()) << created.error().message();
        source = std::move(*created);

        appRef =
          importLayer("org.example.remote",
                      "2.0.0",
                      "app",
                      "binary",
                      { "files/usr/bin/remote-app", "files/share/applications/remote.desktop" });
        ASSERT_TRUE(appRef.has_value());
        legacyRuntimeRef =
          importLayer("org.example.remote",
                      "2.0.0",
                      "app",
                      "runtime",
                      { "files/usr/bin/remote-app", "files/share/applications/remote.desktop" });
        ASSERT_TRUE(legacyRuntimeRef.has_value());
    }

    std::optional<Reference> importLayer(const std::string &id,
                                         const std::string &version,
                                         const std::string &kind,
                                         const std::string &module,
                                         const std::vector<std::string> &relFiles)
    {
        auto layerDir = sourceRoot / ("layersrc-" + id + "-" + module);
        std::error_code ec;
        fs::remove_all(layerDir, ec);
        ec.clear();
        for (const auto &rel : relFiles) {
            auto path = layerDir / rel;
            fs::create_directories(path.parent_path(), ec);
            if (ec) {
                ADD_FAILURE() << "create dirs failed: " << ec.message();
                return std::nullopt;
            }
            std::ofstream{ path } << "remote content";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = version;
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();

        auto imported = source->importLayerDir(LayerDir{ layerDir });
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }

        auto ref = Reference::parse("stable:" + id + "/" + version + "/x86_64");
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        return *ref;
    }

    void publishRemote(const std::vector<std::pair<std::string, std::string>> &refs = {})
    {
        const auto remoteRepo = remoteRoot / "repos" / "stable";
        std::error_code ec;
        fs::create_directories(remoteRepo.parent_path(), ec);
        ASSERT_FALSE(ec) << ec.message();
        fs::copy(sourceRoot / "repo", remoteRepo, fs::copy_options::recursive, ec);
        ASSERT_FALSE(ec) << ec.message();

        const auto localRefs = remoteRepo / "refs" / "remotes" / "local";
        ASSERT_TRUE(fs::exists(localRefs));
        fs::copy(localRefs,
                 remoteRepo / "refs" / "heads",
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing,
                 ec);
        ASSERT_FALSE(ec) << ec.message();

        for (const auto &[from, to] : refs) {
            const auto sourceRef = remoteRepo / "refs" / "heads" / from;
            ASSERT_TRUE(fs::exists(sourceRef)) << sourceRef;
            fs::create_directories((remoteRepo / "refs" / "heads" / to).parent_path(), ec);
            ASSERT_FALSE(ec) << ec.message();
            fs::copy_file(sourceRef, remoteRepo / "refs" / "heads" / to, ec);
            ASSERT_FALSE(ec) << ec.message();
        }

        regenerateRemoteSummary(remoteRepo);

        auto consumerConfig = makeRepoConfig();
        consumerConfig.repos.front().url = "file://" + remoteRoot.string();
        fs::create_directories(consumerRoot, ec);
        ASSERT_FALSE(ec) << ec.message();
        auto loaded = OSTreeRepo::loadOrCreate(consumerRoot, consumerConfig);
        ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
        consumer = std::move(*loaded);
        remoteRepoConfig = consumerConfig.repos.front();
    }

    void regenerateRemoteSummary(const fs::path &repoPath)
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) repoFile = g_file_new_for_path(repoPath.c_str());
        g_autoptr(OstreeRepo) repo = ostree_repo_new(repoFile);
        ASSERT_TRUE(ostree_repo_open(repo, nullptr, &error))
          << (error != nullptr ? error->message : "failed to open remote ostree repo");
        ASSERT_TRUE(ostree_repo_regenerate_summary(repo, nullptr, nullptr, &error))
          << (error != nullptr ? error->message : "failed to regenerate remote summary");
    }

    package::ReferenceWithRepo remoteReference() const
    {
        return package::ReferenceWithRepo{ .repo = remoteRepoConfig, .reference = *appRef };
    }

    std::map<std::string, std::string> consumerRefs() const
    {
        g_autoptr(GError) error = nullptr;
        g_autoptr(GFile) path = g_file_new_for_path((consumerRoot / "repo").c_str());
        g_autoptr(OstreeRepo) repo = ostree_repo_new(path);
        if (!ostree_repo_open(repo, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }
        g_autoptr(GHashTable) refs = nullptr;
        if (!ostree_repo_list_refs(repo, nullptr, &refs, nullptr, &error)) {
            ADD_FAILURE() << error->message;
            return {};
        }

        std::map<std::string, std::string> result;
        GHashTableIter iter;
        gpointer key = nullptr;
        gpointer value = nullptr;
        g_hash_table_iter_init(&iter, refs);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            result.emplace(static_cast<const char *>(key), static_cast<const char *>(value));
        }
        return result;
    }

    std::optional<std::string> replaceRemoteBinary(const std::string &command)
    {
        const auto directory = sourceRoot / ("layersrc-" + appRef->id + "-binary");
        auto info = source->getLayerItem(*appRef)->info;
        info.command = std::vector<std::string>{ command };
        std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
        LayerView view;
        auto imported = source->importLayerDir(LayerDir(directory), {}, &view);
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }
        auto binary = std::find_if(view.begin(), view.end(), [](const auto &item) {
            return item.info.packageInfoV2Module == "binary";
        });
        if (binary == view.end()) {
            ADD_FAILURE() << "missing imported binary";
            return std::nullopt;
        }

        const auto remote = remoteRoot / "repos" / "stable";
        std::error_code ec;
        fs::copy(sourceRoot / "repo/objects",
                 remote / "objects",
                 fs::copy_options::recursive | fs::copy_options::skip_existing,
                 ec);
        if (ec) {
            ADD_FAILURE() << ec.message();
            return std::nullopt;
        }
        const auto branch = "stable/" + appRef->id + "/2.0.0/x86_64/binary";
        std::ofstream(remote / "refs/heads" / branch) << binary->commit << '\n';
        regenerateRemoteSummary(remote);
        return binary->commit;
    }

    std::unique_ptr<TempDir> tempDir;
    fs::path sourceRoot;
    fs::path remoteRoot;
    fs::path consumerRoot;
    std::unique_ptr<OSTreeRepo> source;
    std::unique_ptr<OSTreeRepo> consumer;
    std::optional<Reference> appRef;
    std::optional<Reference> legacyRuntimeRef;
    Repo remoteRepoConfig;
};

TEST_F(LocalRemoteRepoTest, PullImportsLayerAndFetchesMetadata)
{
    publishRemote();
    const auto refRepo = remoteReference();

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           refRepo.reference,
                                           { "binary" },
                                           { { "binary", refRepo.repo } });
    ASSERT_TRUE(pulled) << pulled.error().message();

    auto local = consumer->listLocal();
    ASSERT_TRUE(local) << local.error().message();
    ASSERT_EQ(local->size(), 1);
    EXPECT_EQ(local->front().id, "org.example.remote");

    auto item = consumer->getLayerItem(*appRef, "binary");
    ASSERT_TRUE(item) << item.error().message();
    EXPECT_EQ(item->info.version, "2.0.0");
    EXPECT_TRUE(
      fs::exists(consumerRoot / "layers" / item->commit / "files" / "usr" / "bin" / "remote-app"));

    auto metadata = consumer->fetchRefMetaData(refRepo, "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();
    EXPECT_FALSE(metadata->getRev().empty());
    auto metadataInfo = metadata->getPackageInfo();
    ASSERT_TRUE(metadataInfo) << metadataInfo.error().message();
    EXPECT_EQ(metadataInfo->id, "org.example.remote");

    auto remoteInfo = consumer->fetchRemotePackageInfo(refRepo, "binary");
    ASSERT_TRUE(remoteInfo) << remoteInfo.error().message();
    EXPECT_EQ(remoteInfo->packageInfoV2Module, "binary");
}

TEST_F(LocalRemoteRepoTest, MetadataFetchDoesNotCreateRefs)
{
    publishRemote();
    for (const bool fetchInfo : { false, true }) {
        SCOPED_TRACE(fetchInfo);
        auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", fetchInfo);
        ASSERT_TRUE(metadata) << metadata.error().message();
        EXPECT_EQ(metadata->getRev(), source->getLayerItem(*appRef)->commit);
        if (fetchInfo) {
            auto info = metadata->getPackageInfo();
            ASSERT_TRUE(info) << info.error().message();
            EXPECT_EQ(info->id, appRef->id);
        }
        EXPECT_TRUE(consumerRefs().empty());
        EXPECT_TRUE(consumer->getRefItems(*appRef).empty());
    }
}

TEST_F(LocalRemoteRepoTest, MetadataFetchFailsWhenTheRemoteSummaryIsMissing)
{
    publishRemote();
    ASSERT_TRUE(fs::remove(remoteRoot / "repos/stable/summary"));
    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_FALSE(metadata);
    EXPECT_THAT(metadata.error().message(), testing::HasSubstr("summary"));
    EXPECT_TRUE(consumerRefs().empty());
}

TEST_F(LocalRemoteRepoTest, MetadataFetchPreservesInstalledRefsWhenTheRemoteCommitChanges)
{
    publishRemote();
    service::Task task;
    ASSERT_TRUE(
      consumer->prepareModules(task, *appRef, { "binary" }, { { "binary", remoteRepoConfig } }));
    const auto original = consumer->getLayerItem(*appRef).value();
    const auto refs = consumerRefs();
    ASSERT_FALSE(refs.empty());

    auto replacement = replaceRemoteBinary("replacement-command");
    ASSERT_TRUE(replacement);
    ASSERT_NE(*replacement, original.commit);
    for (const bool fetchInfo : { false, true }) {
        auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", fetchInfo);
        ASSERT_TRUE(metadata) << metadata.error().message();
        EXPECT_EQ(metadata->getRev(), *replacement);
        if (fetchInfo) {
            auto info = metadata->getPackageInfo();
            ASSERT_TRUE(info) << info.error().message();
            EXPECT_EQ(info->command, std::vector<std::string>{ "replacement-command" });
        }
        EXPECT_EQ(consumerRefs(), refs);
        EXPECT_EQ(consumer->getLayerItem(*appRef)->commit, original.commit);
    }
}

TEST_F(LocalRemoteRepoTest, FailedMetadataFetchPreservesInstalledRefs)
{
    publishRemote();
    service::Task task;
    ASSERT_TRUE(
      consumer->prepareModules(task, *appRef, { "binary" }, { { "binary", remoteRepoConfig } }));
    const auto refs = consumerRefs();
    auto replacement = replaceRemoteBinary("unavailable-command");
    ASSERT_TRUE(replacement);
    ASSERT_TRUE(fs::remove(remoteRoot / "repos/stable/objects" / replacement->substr(0, 2)
                           / (replacement->substr(2) + ".commit")));

    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_FALSE(metadata);
    EXPECT_EQ(consumerRefs(), refs);
}

TEST_F(LocalRemoteRepoTest, MetadataFetchFallsBackToLegacyRuntimeWithoutCreatingRefs)
{
    publishRemote();
    ASSERT_TRUE(fs::remove(
      remoteRoot / "repos/stable/refs/heads/stable/org.example.remote/2.0.0/x86_64/binary"));
    regenerateRemoteSummary(remoteRoot / "repos/stable");

    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();
    auto info = metadata->getPackageInfo();
    ASSERT_TRUE(info) << info.error().message();
    EXPECT_EQ(info->packageInfoV2Module, "runtime");
    EXPECT_TRUE(consumerRefs().empty());
}

TEST_F(LocalRemoteRepoTest, GetRefStatisticsWithoutObjectSizeMetadataReturnsError)
{
    publishRemote();
    auto metadata = consumer->fetchRefMetaData(remoteReference(), "binary", true);
    ASSERT_TRUE(metadata) << metadata.error().message();

    auto statistics = consumer->getRefStatistics(*metadata);
    if (statistics.has_value()) {
        GTEST_SKIP() << "OSTree commit exposes object size metadata; this test covers the "
                        "missing-metadata error path";
    }

    EXPECT_THAT(statistics.error().message(),
                ::testing::HasSubstr("ostree_commit_get_object_sizes"))
      << "OSTree version or commit metadata changed; update the precondition if this is no "
         "longer the missing-object-size error";
}

TEST_F(LocalRemoteRepoTest, PullFallsBackToLegacyRuntimeBranch)
{
    const std::string v2Ref = "stable/org.example.remote/2.0.0/x86_64/binary";
    const std::string legacyRef = "stable/org.example.remote/2.0.0/x86_64/runtime";
    publishRemote();

    const auto remoteHeads = remoteRoot / "repos" / "stable" / "refs" / "heads";
    std::error_code ec;
    ASSERT_TRUE(fs::exists(remoteHeads / legacyRef));
    ASSERT_TRUE(fs::remove(remoteHeads / v2Ref, ec)) << ec.message();
    EXPECT_FALSE(fs::exists(remoteHeads / v2Ref))
      << "binary candidate must be absent so pull has to fall back";
    regenerateRemoteSummary(remoteRoot / "repos" / "stable");

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           remoteReference().reference,
                                           { "binary" },
                                           { { "binary", remoteReference().repo } });

    ASSERT_TRUE(pulled) << pulled.error().message();
    EXPECT_FALSE(fs::exists(remoteHeads / v2Ref));
    auto item = consumer->getLayerItem(*appRef, "runtime");
    ASSERT_TRUE(item) << item.error().message();
    EXPECT_EQ(item->info.packageInfoV2Module, "runtime")
      << "fallback must install the layer published on the legacy runtime branch";
}

TEST_F(LocalRemoteRepoTest, PullAndMetadataReportMissingRemoteBranch)
{
    publishRemote();
    auto missingRef = Reference::parse("stable:org.example.remote/9.9.9/x86_64");
    ASSERT_TRUE(missingRef.has_value());
    const auto missing =
      package::ReferenceWithRepo{ .repo = remoteRepoConfig, .reference = *missingRef };

    service::Task pullTask;
    auto pulled = consumer->prepareModules(pullTask,
                                           missing.reference,
                                           { "binary" },
                                           { { "binary", missing.repo } });
    EXPECT_FALSE(pulled.has_value());
    EXPECT_THAT(pulled.error().message(), ::testing::HasSubstr("ostree_repo_pull_with_options"));

    auto metadata = consumer->fetchRefMetaData(missing, "binary", false);
    EXPECT_FALSE(metadata.has_value());
}

TEST(RefMetaDataTest, GetPackageInfoWhenEmptyReturnsError)
{
    linglong::repo::RefMetaData meta{ "rev" };

    auto result = meta.getPackageInfo();

    EXPECT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("package info is not provided"));
}

TEST(RefMetaDataTest, GetPackageInfoParsesValidV2Json)
{
    const std::string content = R"({
        "arch": ["x86_64"],
        "base": "org.deepin.base",
        "channel": "main",
        "command": ["testapp"],
        "description": "Test application",
        "id": "com.example.testapp",
        "kind": "app",
        "module": "binary",
        "name": "TestApp",
        "schema_version": "1.0",
        "size": 1024,
        "version": "1.0.0"
    })";
    linglong::repo::RefMetaData meta{ "rev", content };

    auto result = meta.getPackageInfo();

    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->id, "com.example.testapp");
    EXPECT_EQ(result->version, "1.0.0");
    EXPECT_EQ(result->packageInfoV2Module, "binary");
}

TEST(RefMetaDataTest, GetPackageInfoRejectsInvalidContent)
{
    linglong::repo::RefMetaData meta{ "rev", "this is not valid json" };

    auto result = meta.getPackageInfo();

    EXPECT_FALSE(result.has_value());
}

namespace {

using linglong::api::types::v1::RepositoryCacheLayersItem;

// Exposes the protected entry-export helpers so their behaviour can be verified
// against a real OSTree repository and an isolated entries tree.
class ExportRepo : public OSTreeRepo
{
public:
    ExportRepo(const std::filesystem::path &root, RepoConfigV2 config)
        : OSTreeRepo(root)
    {
        auto initialized = this->createNew(std::move(config));
        EXPECT_TRUE(initialized.has_value()) << initialized.error().message();
    }

    using OSTreeRepo::buildPullRefCandidates;
    using OSTreeRepo::exportAppBinaries;
    using OSTreeRepo::exportAppEntries;
    using OSTreeRepo::exportDir;
    using OSTreeRepo::exportLayerSignData;
    using OSTreeRepo::getDefaultSharedDir;
    using OSTreeRepo::getEntriesDir;
    using OSTreeRepo::getOverlayShareDir;
    using OSTreeRepo::shouldFallbackToRuntimeBranch;

    utils::error::Result<bool> shouldExportSignData() const noexcept override { return true; }
};

class RealRepoExportTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repoRoot = tempDir->path() / "repo-root";
        ASSERT_TRUE(std::filesystem::create_directories(repoRoot));

        auto config = makeRepoConfig();
        config.repos.push_back(Repo{ .name = "testing", .priority = 5, .url = "https://test" });
        config.repos.push_back(Repo{ .name = "stable2", .priority = 0, .url = "https://two" });
        repo = std::make_unique<ExportRepo>(repoRoot, config);
    }

    std::optional<RepositoryCacheLayersItem>
    importLayer(const std::string &id,
                const std::string &kind,
                const std::string &module,
                const std::vector<std::string> &files,
                const std::vector<std::string> &command = {})
    {
        auto layerDir = tempDir->path() / ("export-" + id + "-" + module);
        std::error_code ec;
        std::filesystem::remove_all(layerDir, ec);
        std::filesystem::create_directories(layerDir / "files", ec);
        for (const auto &rel : files) {
            auto path = layerDir / rel;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::ofstream{ path } << "[Desktop Entry]\nName=Demo\nExec=/usr/bin/demo %U\n"
                                     "Type=Application\n";
        }

        PackageInfoV2 info;
        info.id = id;
        info.version = "1.0.0";
        info.kind = kind;
        info.channel = "stable";
        info.arch = { "x86_64" };
        info.packageInfoV2Module = module;
        info.command = command;
        std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();

        auto imported = repo->importLayerDir(LayerDir{ layerDir });
        if (!imported) {
            ADD_FAILURE() << imported.error().message();
            return std::nullopt;
        }
        auto ref = Reference::fromPackageInfo(info);
        if (!ref) {
            ADD_FAILURE() << ref.error().message();
            return std::nullopt;
        }
        auto item = repo->getLayerItem(*ref, module);
        if (!item) {
            ADD_FAILURE() << item.error().message();
            return std::nullopt;
        }
        return *item;
    }

    std::unique_ptr<TempDir> tempDir;
    std::filesystem::path repoRoot;
    std::unique_ptr<ExportRepo> repo;
};

TEST_F(RealRepoExportTest, ExportDirLinksFilesAndRecursesIntoDirectories)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source / "nested");
    std::ofstream{ source / "plain.txt" } << "plain";
    std::ofstream{ source / "nested" / "deep.txt" } << "deep";
    std::ofstream{ source / "backup.linyaps.original" } << "backup";

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportDir("com.example.app", source, entries, "files", 10);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    EXPECT_TRUE(std::filesystem::is_symlink(entries / "files" / "plain.txt"));
    EXPECT_TRUE(std::filesystem::is_symlink(entries / "files" / "nested" / "deep.txt"));
    EXPECT_FALSE(std::filesystem::exists(entries / "files" / "backup.linyaps.original"));
    EXPECT_EQ(std::filesystem::canonical(entries / "files" / "plain.txt"), source / "plain.txt");
}

TEST_F(RealRepoExportTest, ExportDirRejectsInvalidDestinationsAndSources)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source);
    const auto entries = tempDir->path() / "entries";

    auto absolute = repo->exportDir("com.example.app", source, entries, "/absolute", 10);
    EXPECT_FALSE(absolute.has_value());

    auto parent = repo->exportDir("com.example.app", source, entries, "../escape", 10);
    EXPECT_FALSE(parent.has_value());

    auto missing = repo->exportDir("com.example.app", source / "missing", entries, "files", 10);
    EXPECT_FALSE(missing.has_value());
}

TEST_F(RealRepoExportTest, ExportDirStopsAtZeroDepth)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source);
    std::ofstream{ source / "plain.txt" } << "plain";
    const auto entries = tempDir->path() / "entries";

    auto exported = repo->exportDir("com.example.app", source, entries, "files", 0);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_FALSE(std::filesystem::exists(entries / "files"));
}

TEST_F(RealRepoExportTest, ExportDirRewritesApplicationEntriesInPlace)
{
    const auto source = tempDir->path() / "source";
    std::filesystem::create_directories(source / "share" / "applications");
    const auto desktop = source / "share" / "applications" / "com.example.app.desktop";
    std::ofstream{ desktop } << "[Desktop Entry]\nName=Demo\nExec=/usr/bin/demo %U\n"
                                "TryExec=/usr/bin/demo\nType=Application\n";

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportDir("com.example.app", source / "share", entries, "share", 10);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    EXPECT_TRUE(std::filesystem::exists(desktop));
    EXPECT_TRUE(std::filesystem::exists(desktop.string() + ".linyaps.original"));
    // 导出的桌面文件落在哪个目录由构建期的 LINGLONG_EXPORT_PATH 决定：
    // 默认是 share，deb 打包传的是 apps/share，这里不能写死。
    const auto applicationsDir = std::string{ LINGLONG_EXPORT_PATH } + "/applications";
    EXPECT_TRUE(std::filesystem::exists(entries / applicationsDir / "com.example.app.desktop"));
}

TEST_F(RealRepoExportTest, ExportAppBinariesCreatesExecutableWrapperAndSkipsOtherModules)
{
    RepositoryCacheLayersItem item{};
    item.info.id = "com.example.app";
    item.info.packageInfoV2Module = "binary";
    item.info.command = std::vector<std::string>{ "/usr/bin/demo", "--flag" };

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportAppBinaries(entries, item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();

    const auto wrapper = entries / "bin" / "apps" / item.info.id / "bin" / item.info.id;
    ASSERT_TRUE(std::filesystem::exists(wrapper));
    EXPECT_TRUE(std::filesystem::is_symlink(entries / "bin" / item.info.id));
    EXPECT_EQ(std::filesystem::status(wrapper).permissions() & std::filesystem::perms::owner_exec,
              std::filesystem::perms::owner_exec);
    std::ifstream script{ wrapper };
    std::string content{ std::istreambuf_iterator<char>{ script },
                         std::istreambuf_iterator<char>{} };
    EXPECT_NE(content.find("/usr/bin/demo"), std::string::npos);

    RepositoryCacheLayersItem develop = item;
    develop.info.packageInfoV2Module = "develop";
    EXPECT_TRUE(repo->exportAppBinaries(entries, develop).has_value());

    RepositoryCacheLayersItem empty = item;
    empty.info.command = std::vector<std::string>{};
    EXPECT_TRUE(repo->exportAppBinaries(entries, empty).has_value());
    EXPECT_FALSE(std::filesystem::exists(entries / "bin" / item.info.id));
}

TEST_F(RealRepoExportTest, LegacyMainCommitReplacementPublishesAndRebuildsTheNewWrapper)
{
    const std::string appID = "com.example.export";
    auto primary = importLayer(appID, "app", "runtime", {}, { "/usr/bin/old" });
    ASSERT_TRUE(primary);
    ASSERT_TRUE(importLayer(appID, "app", "develop", {}, { "/usr/bin/extra" }));

    const auto ref = Reference::fromPackageInfo(primary->info).value();
    const auto entries = repo->getEntriesDir();
    const auto wrapper = entries / "bin" / appID;
    const auto readWrapper = [&] {
        std::ifstream script{ wrapper };
        return std::string{ std::istreambuf_iterator<char>{ script }, {} };
    };
    ASSERT_TRUE(repo->activateReference(ref));
    EXPECT_THAT(readWrapper(), testing::HasSubstr("'/usr/bin/old'"));

    auto runtime = primary->info;
    runtime.command = std::vector<std::string>{ "/usr/bin/new" };
    const auto source = tempDir->path() / "legacy-main";
    ASSERT_TRUE(std::filesystem::create_directories(source / "files"));
    std::ofstream{ source / "info.json" } << nlohmann::json(runtime).dump();

    LayerView replacement;
    ASSERT_TRUE(repo->importLayerDir(LayerDir{ source }, {}, &replacement));
    ASSERT_EQ(replacement.size(), 2);
    ASSERT_TRUE(repo->activateReference(ref, std::nullopt, replacement));
    auto newCommand = testing::AllOf(testing::HasSubstr("'/usr/bin/new'"),
                                     testing::Not(testing::HasSubstr("'/usr/bin/old'")),
                                     testing::Not(testing::HasSubstr("'/usr/bin/extra'")));
    EXPECT_THAT(readWrapper(), newCommand);

    ASSERT_TRUE(std::filesystem::remove(wrapper));
    std::ofstream{ entries / ".version" } << "stale-entries";
    ASSERT_TRUE(repo->fixExportAllEntries());
    EXPECT_THAT(readWrapper(), newCommand);
}

TEST_F(RealRepoExportTest, ExportLayerSignDataCopiesVerifyEntries)
{
    auto item = importLayer("com.example.signed",
                            "app",
                            "binary",
                            { "entries/share/deepin-elf-verify/sign.json" },
                            { "/usr/bin/signed" });
    ASSERT_TRUE(item.has_value());

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportLayerSignData(entries, *item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_TRUE(std::filesystem::exists(entries / "share" / "deepin-elf-verify" / item->commit
                                        / "sign.json"));

    RepositoryCacheLayersItem missing = *item;
    missing.commit = "missing-commit";
    EXPECT_FALSE(repo->exportLayerSignData(entries, missing).has_value());
}

TEST_F(RealRepoExportTest, PriorityGroupsAliasesAndFallbackCandidates)
{
    auto groups = repo->getPriorityGroupedRepos();
    ASSERT_EQ(groups.size(), 2);
    auto testingGroup = std::find_if(groups.begin(), groups.end(), [](const auto &group) {
        return group.size() == 1 && group.front().name == "testing";
    });
    ASSERT_NE(testingGroup, groups.end());

    auto alias = repo->getRepoByAlias("stable2");
    ASSERT_TRUE(alias.has_value()) << alias.error().message();
    EXPECT_EQ(alias->name, "stable2");
    EXPECT_FALSE(repo->getRepoByAlias("missing").has_value());

    const auto binaryRef = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(binaryRef.has_value()) << binaryRef.error().message();
    EXPECT_EQ(repo->buildPullRefCandidates(*binaryRef, "binary").size(), 2);
    EXPECT_EQ(repo->buildPullRefCandidates(*binaryRef, "develop").size(), 1);

    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("develop", nullptr));
    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("binary", nullptr));
    GError noBranch{ G_FILE_ERROR, G_FILE_ERROR_FAILED, nullptr };
    noBranch.message = const_cast<gchar *>("No such branch");
    EXPECT_TRUE(repo->shouldFallbackToRuntimeBranch("binary", &noBranch));
    GError otherError{ G_FILE_ERROR, G_FILE_ERROR_FAILED, nullptr };
    otherError.message = const_cast<gchar *>("other");
    EXPECT_FALSE(repo->shouldFallbackToRuntimeBranch("binary", &otherError));
}

} // namespace

} // namespace

TEST_F(RealRepoTest, FixExportAllEntriesRebuildsAndSkipsMatchingVersion)
{
    auto first = repo->fixExportAllEntries();
    ASSERT_TRUE(first) << first.error().message();
    EXPECT_TRUE(fs::exists(repoRoot / "entries"));
    const auto versionFile = repoRoot / "entries" / ".version";
    ASSERT_TRUE(fs::exists(versionFile));

    // A matching version marker short-circuits the rebuild.
    auto second = repo->fixExportAllEntries();
    ASSERT_TRUE(second) << second.error().message();

    // A stale marker forces another rebuild.
    std::ofstream{ versionFile } << "stale-version";
    auto third = repo->fixExportAllEntries();
    ASSERT_TRUE(third) << third.error().message();
    std::ifstream versionInput{ versionFile };
    std::string version;
    std::getline(versionInput, version);
    EXPECT_FALSE(version.empty());
    EXPECT_NE(version, "stale-version");
}

namespace {

class RemoteModuleRepo : public OSTreeRepo
{
public:
    RemoteModuleRepo(const std::filesystem::path &root, RepoConfigV2 config)
        : OSTreeRepo(root)
    {
        auto initialized = this->createNew(std::move(config));
        EXPECT_TRUE(initialized.has_value()) << initialized.error().message();
    }

    std::function<utils::error::Result<std::vector<PackageInfoV2>>(const FuzzyReference &,
                                                                   const Repo &)>
      onSearchRemote;

    utils::error::Result<std::vector<PackageInfoV2>> searchRemote(const FuzzyReference &fuzzyRef,
                                                                  const Repo &repo,
                                                                  bool) const noexcept override
    {
        LINGLONG_TRACE("searchRemote");
        if (onSearchRemote) {
            return onSearchRemote(fuzzyRef, repo);
        }
        return LINGLONG_ERR("not mocked");
    }
};

} // namespace

TEST(RemoteModuleListTest, ReturnsSortedUniqueModulesFromRemoteSearch)
{
    TempDir tempDir;
    auto root = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(root));
    RemoteModuleRepo repo(root, makeRepoConfig());
    auto ref = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(ref) << ref.error().message();

    repo.onSearchRemote = [](const FuzzyReference &, const Repo &) {
        std::vector<PackageInfoV2> packages(3);
        packages[0].packageInfoV2Module = "develop";
        packages[1].packageInfoV2Module = "binary";
        packages[2].packageInfoV2Module = "binary";
        return packages;
    };

    auto modules = repo.getRemoteModuleList(*ref, makeRepoConfig().repos.front());

    ASSERT_TRUE(modules) << modules.error().message();
    EXPECT_EQ(*modules, (std::vector<std::string>{ "binary", "develop" }));
}

TEST(RemoteModuleListTest, EmptyRemoteSearchYieldsNoModules)
{
    TempDir tempDir;
    auto root = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(root));
    RemoteModuleRepo repo(root, makeRepoConfig());
    auto ref = Reference::parse("stable:com.example.app/1.0.0/x86_64");
    ASSERT_TRUE(ref) << ref.error().message();

    repo.onSearchRemote = [](const FuzzyReference &, const Repo &) {
        return std::vector<PackageInfoV2>{};
    };

    auto modules = repo.getRemoteModuleList(*ref, makeRepoConfig().repos.front());

    ASSERT_TRUE(modules) << modules.error().message();
    EXPECT_TRUE(modules->empty());
}

TEST_F(RealRepoExportTest, ExportAppEntriesExportsWhitelistedEntries)
{
    namespace fs = std::filesystem;
    const fs::path dataDir{ LINGLONG_DATA_DIR };
    const auto configFile = dataDir / "export-dirs.json";
    std::error_code ec;
    const bool dataDirExisted = fs::exists(dataDir, ec);
    fs::create_directories(dataDir, ec);
    if (ec) {
        GTEST_SKIP() << "cannot create data directory " << dataDir << ": " << ec.message();
    }
    {
        std::ofstream out(configFile);
        out << R"({"export-paths":["share/applications"]})";
        if (!out) {
            GTEST_SKIP() << "cannot write " << configFile;
        }
    }

    auto cleanup = linglong::utils::finally::finally([&] {
        std::error_code cleanupEc;
        fs::remove(configFile, cleanupEc);
        if (!dataDirExisted) {
            fs::remove(dataDir, cleanupEc);
        }
    });

    auto item = importLayer("com.example.whitelist",
                            "app",
                            "binary",
                            { "entries/share/applications/com.example.whitelist.desktop" },
                            { "/usr/bin/whitelist" });
    ASSERT_TRUE(item.has_value());

    const auto entries = tempDir->path() / "entries";
    auto exported = repo->exportAppEntries(entries, *item);
    ASSERT_TRUE(exported.has_value()) << exported.error().message();
    EXPECT_TRUE(std::filesystem::exists(entries / "share" / "applications"
                                        / "com.example.whitelist.desktop"));
}

} // namespace linglong::repo::test
