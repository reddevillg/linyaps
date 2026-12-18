// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/linglong_builder.h"
#include "linglong/builder/source_cache.h"
#include "linglong/builder/source_fetcher.h"
#include "linglong/mocks/linglong_builder_mock.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/package/reference.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace linglong;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::InSequence;
using ::testing::Return;

namespace {

const auto currentArchitecture = package::Architecture::currentCPUArchitecture().toString();

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<package::LayerDir>,
                getLayerDir,
                (const package::Reference &ref, const std::string &module),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<package::Reference>,
                clearReferenceLocal,
                (const package::FuzzyReference &fuzzy, bool semanticMatching),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<repo::RemotePackages>,
                matchRemoteByPriority,
                (const package::FuzzyReference &fuzzy,
                 const std::optional<api::types::v1::Repo> &remoteRepo),
                (override, const, noexcept));

    utils::error::Result<repo::RemotePackages> matchRemoteReferenceByPriority(
      const package::Reference &ref,
      const std::optional<api::types::v1::Repo> &remote) const noexcept override
    {
        LINGLONG_TRACE("match an exact test reference");
        auto fuzzy = package::FuzzyReference::parse(ref.toString());
        if (!fuzzy) {
            return LINGLONG_ERR(fuzzy);
        }
        return matchRemoteByPriority(*fuzzy, remote);
    }

    MOCK_METHOD(utils::error::Result<void>,
                activateReference,
                (const package::Reference &ref,
                 const std::optional<package::Reference> &oldRef,
                 const repo::LayerView &,
                 bool),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                prepareModules,
                (service::Task & taskContext,
                 const package::Reference &refRepo,
                 const std::vector<std::string> &modules,
                 const repo::ModuleSources &remoteRepo,
                 repo::LayerView *),
                (override, noexcept));

    MOCK_METHOD(std::vector<std::string>,
                getModuleList,
                (const package::Reference &ref),
                (override, const, noexcept));

    static api::types::v1::RepoConfigV2 makeConfig()
    {
        api::types::v1::RepoConfigV2 config;
        config.defaultRepo = "stable";
        config.version = 2;
        api::types::v1::Repo repo;
        repo.name = "stable";
        repo.priority = 0;
        repo.url = "https://example.com/repo";
        config.repos.push_back(std::move(repo));
        return config;
    }
};

std::string lockedReference(const package::Reference &reference, bool explicitArchitecture = true)
{
    return reference.channel + ":" + reference.id + "/" + reference.version.toString() + "/"
      + (explicitArchitecture ? reference.arch.toString() : "unknown");
}

std::string lockedReference(const utils::error::Result<package::Reference> &reference,
                            bool explicitArchitecture = true)
{
    return lockedReference(*reference, explicitArchitecture);
}

auto layerCached()
{
    return package::LayerDir("/fake/layer/dir");
}

auto refWithRepo(package::Reference ref, std::string repoName = "stable")
{
    api::types::v1::Repo remoteRepo;
    remoteRepo.name = std::move(repoName);
    remoteRepo.priority = 0;
    remoteRepo.url = "https://example.com/repo";

    return package::ReferenceWithRepo{
        .repo = std::move(remoteRepo),
        .reference = std::move(ref),
    };
}

repo::RemotePackages packagesFor(const package::ReferenceWithRepo &source)
{
    std::vector<api::types::v1::PackageInfoV2> packages;
    for (const auto *module : { "binary", "develop" }) {
        packages.push_back({ .arch = { source.reference.arch.toString() },
                             .channel = source.reference.channel,
                             .id = source.reference.id,
                             .kind = "runtime",
                             .packageInfoV2Module = module,
                             .version = source.reference.version.toString() });
    }
    repo::RemotePackages result;
    result.addPackages(source.repo, std::move(packages));
    return result;
}

repo::RemotePackages packagesForModules(const package::Reference &ref,
                                        const repo::ModuleSources &sources)
{
    repo::RemotePackages result;
    for (const auto &[module, source] : sources) {
        result.addPackages(source,
                           { api::types::v1::PackageInfoV2{ .arch = { ref.arch.toString() },
                                                            .channel = ref.channel,
                                                            .id = ref.id,
                                                            .kind = "runtime",
                                                            .packageInfoV2Module = module,
                                                            .version = ref.version.toString() } });
    }
    return result;
}

auto builderProject(std::optional<std::string> runtime = std::nullopt)
{
    api::types::v1::BuilderProject project;
    project.base = "org.deepin.base/23.0.0.0/" + currentArchitecture;
    project.build = "";
    project.command = std::vector<std::string>{ "true" };
    project.package = api::types::v1::BuilderProjectPackage{
        .architecture = std::string{ "x86_64" },
        .description = "test app",
        .id = "org.example.app",
        .kind = "app",
        .name = "test app",
        .version = "1.0.0.0",
    };
    project.runtime = std::move(runtime);
    project.version = "1";
    return project;
}

auto builderConfig()
{
    return api::types::v1::BuilderConfig{ .repo = "", .version = 1 };
}

runtime::ContainerBuilder &containerBuilder()
{
    static auto cli = ocppi::cli::crun::Crun::New(std::filesystem::current_path());
    static runtime::ContainerBuilder builder(**cli);
    return builder;
}

class PullDependencyTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_repo = std::make_unique<MockRepo>(m_tmpDir.path());
        EXPECT_CALL(*m_repo, activateReference(_, _, _, false))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });
    }

    void TearDown() override { m_repo.reset(); }

    void expectCachedModule(const package::Reference &reference, const std::string &module)
    {
        EXPECT_CALL(*m_repo, getLayerDir(reference, module))
          .WillRepeatedly([](const package::Reference &,
                             const std::string &) -> utils::error::Result<package::LayerDir> {
              return layerCached();
          });
    }

    void expectFreshBase(const package::Reference &reference)
    {
        EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(reference));
        EXPECT_CALL(*m_repo, clearReferenceLocal(_, false)).Times(0);
        EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_)).Times(0);
        EXPECT_CALL(*m_repo, getLayerDir(reference, "binary")).WillOnce(Return(layerCached()));
        expectCachedModule(reference, "develop");
        EXPECT_CALL(*m_repo, getLayerItem(reference, _)).Times(0);
        EXPECT_CALL(*m_repo, getModuleList(reference))
          .WillOnce(Return(std::vector<std::string>{ "binary" }));
    }

    void expectModuleDownloads(const package::Reference &ref,
                               repo::ModuleSources expected,
                               std::set<std::string> &available)
    {
        EXPECT_CALL(*m_repo, getLayerDir(ref, _))
          .WillRepeatedly(
            [&available](const auto &,
                         const std::string &module) -> utils::error::Result<package::LayerDir> {
                LINGLONG_TRACE("look up a test dependency module");
                const bool mainAvailable = (module == "binary" || module == "runtime")
                  && (available.count("binary") != 0 || available.count("runtime") != 0);
                if (mainAvailable || available.count(module) != 0) {
                    return layerCached();
                }
                return LINGLONG_ERR("not installed");
            });
        const auto downloads = expected.size();
        EXPECT_CALL(*m_repo, prepareModules(_, ref, _, _, _))
          .Times(downloads)
          .WillRepeatedly(
            [&available, expected = std::move(expected)](auto &,
                                                         const auto &,
                                                         const auto &modules,
                                                         const repo::ModuleSources &sources,
                                                         auto *) -> utils::error::Result<void> {
                LINGLONG_TRACE("download the selected dependency module");
                EXPECT_EQ(modules.size(), 1);
                EXPECT_EQ(sources.size(), 1);
                if (modules.size() != 1 || sources.size() != 1) {
                    return LINGLONG_ERR("unexpected module batch");
                }
                const auto &module = modules.front();
                if (module != "binary" && module != "runtime" && available.count("binary") == 0
                    && available.count("runtime") == 0) {
                    ADD_FAILURE() << "extra module prepared before its primary";
                    return LINGLONG_ERR("primary module is unavailable");
                }
                const auto wanted = expected.find(module);
                const auto actual = sources.find(module);
                if (wanted == expected.end() || actual == sources.end()) {
                    ADD_FAILURE() << "unexpected module: " << module;
                    return LINGLONG_ERR("unexpected module");
                }
                EXPECT_EQ(nlohmann::json(actual->second), nlohmann::json(wanted->second));
                available.insert(module);
                return {};
            });
    }

    TempDir m_tmpDir;
    std::unique_ptr<MockRepo> m_repo;
};

TEST_F(PullDependencyTest, GenerateAndUpdateCreateLockAfterResolvingDependencies)
{
    auto baseRef =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(baseRef) << baseRef.error().message();
    for (const auto mode :
         { builder::ProjectLockMode::Generate, builder::ProjectLockMode::Update }) {
        SCOPED_TRACE(static_cast<int>(mode));
        TempDir workingDir;
        builder::Builder builder(builderProject(),
                                 workingDir.path(),
                                 *m_repo,
                                 containerBuilder(),
                                 builderConfig());
        builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
        builder.setBuildOptions(builder::BuilderBuildOptions{ .skipPullDepend = true });
        utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                              (workingDir.path() / "cache").string());
        if (mode == builder::ProjectLockMode::Update) {
            std::ofstream(builder::projectLockPath(builder.projectYamlFile)) << "invalid old lock";
        }

        expectFreshBase(*baseRef);
        auto result = builder.processProjectLock(mode);
        ASSERT_TRUE(result) << result.error().message();
        auto written = builder::readProjectLock(builder::projectLockPath(builder.projectYamlFile));
        ASSERT_TRUE(written) << written.error().message();
        EXPECT_TRUE(written->sources.empty());
        ASSERT_EQ(written->dependencies.size(), 1);
        EXPECT_EQ(written->dependencies.front().resolved.reference, lockedReference(baseRef));
        testing::Mock::VerifyAndClearExpectations(m_repo.get());
    }
}

TEST_F(PullDependencyTest, CrossBuildGeneratesAndUpdatesLock)
{
    auto base = package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(base);
    for (const auto mode :
         { builder::ProjectLockMode::Generate, builder::ProjectLockMode::Update }) {
        SCOPED_TRACE(static_cast<int>(mode));
        TempDir workingDir;
        auto project = builderProject();
        project.package.architecture = "arm64";
        project.base = "org.deepin.base/23.0.0.0";
        builder::Builder builder(project,
                                 workingDir.path(),
                                 *m_repo,
                                 containerBuilder(),
                                 builderConfig());
        builder.projectYamlFile = (workingDir.path() / "linglong.arm64.yaml").string();
        builder.setBuildOptions(builder::BuilderBuildOptions{ .skipPullDepend = true });
        utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                              (workingDir.path() / "cache").string());
        if (mode == builder::ProjectLockMode::Update) {
            const builder::LockedDependency oldBase{ *project.base,
                                                     { { "binary" },
                                                       "main:org.deepin.base/23.0.0.0" },
                                                     "base" };
            auto oldLock = builder::completeProjectLock({}, oldBase);
            ASSERT_TRUE(builder::writeCompleteProjectLock(builder.projectYamlFile, oldLock));
        }

        expectFreshBase(*base);
        auto result = builder.processProjectLock(mode);
        ASSERT_TRUE(result) << result.error().message();
        auto written = builder::readProjectLock(builder::projectLockPath(builder.projectYamlFile));
        ASSERT_TRUE(written);
        auto baseEntry = builder::lockedDependency(*written, "base");
        ASSERT_TRUE(baseEntry);
        EXPECT_EQ(baseEntry->requested, *project.base);
        EXPECT_EQ(baseEntry->resolved.reference, lockedReference(base, false));
        testing::Mock::VerifyAndClearExpectations(m_repo.get());
    }
}

TEST_F(PullDependencyTest, FailedSharedLockUpdatePreservesOldLock)
{
    auto project = builderProject();
    project.base = "org.deepin.base/23.0.0.0";
    builder::Builder builder(project,
                             m_tmpDir.path(),
                             *m_repo,
                             containerBuilder(),
                             builderConfig());
    builder.projectYamlFile = (m_tmpDir.path() / "linglong.yaml").string();
    builder.setBuildOptions(builder::BuilderBuildOptions{ .skipPullDepend = true });
    utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                          (m_tmpDir.path() / "cache").string());
    const auto current = package::Architecture::currentCPUArchitecture();
    const builder::LockedDependency base{ *project.base,
                                          { { "binary" }, "main:org.deepin.base/23.0.0.0" },
                                          "base" };
    auto lock = builder::completeProjectLock({}, base);
    ASSERT_TRUE(builder::writeCompleteProjectLock(builder.projectYamlFile, lock));
    const auto path = builder::projectLockPath(builder.projectYamlFile);
    auto before = utils::readFile(path);
    ASSERT_TRUE(before);
    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true))
      .WillOnce([&](const package::FuzzyReference &fuzzy,
                    bool) -> utils::error::Result<package::Reference> {
          LINGLONG_TRACE("look up a dependency for the new build architecture");
          EXPECT_EQ(fuzzy.arch, current);
          return LINGLONG_ERR("not installed for current architecture");
      });
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*m_repo, prepareModules(_, _, _, _, testing::_)).Times(0);

    auto result = builder.processProjectLock(builder::ProjectLockMode::Update);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("failed to get local ref"));
    auto after = utils::readFile(path);
    ASSERT_TRUE(after);
    EXPECT_EQ(*after, *before);
}

TEST_F(PullDependencyTest, ResolvingAProjectKeepsTheSelectedGroupsModuleSources)
{
    LINGLONG_TRACE("resolve and fetch a project dependency from one priority group");
    const auto ref =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources sources{
        { "binary", api::types::v1::Repo{ .name = "main", .priority = 10 } },
        { "develop", api::types::v1::Repo{ .name = "extras", .priority = 10 } }
    };
    auto candidates = packagesForModules(ref, sources);
    auto newer =
      package::Reference::parse("main:org.deepin.base/24.0.0.0/" + currentArchitecture).value();
    auto newerPackages = packagesForModules(newer, { { "develop", sources.at("develop") } });
    for (const auto &[remote, packages] : newerPackages.getRepoPackages()) {
        candidates.addPackages(remote, packages);
    }
    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(candidates)));
    std::set<std::string> available;
    expectModuleDownloads(ref, sources, available);
    EXPECT_CALL(*m_repo, getModuleList(ref)).WillOnce([&](const auto &) {
        return std::vector<std::string>(available.begin(), available.end());
    });

    auto project = builderProject();
    project.base = "org.deepin.base";
    builder::Builder target(project, m_tmpDir.path(), *m_repo, containerBuilder(), builderConfig());
    target.projectYamlFile = (m_tmpDir.path() / "linglong.yaml").string();
    utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                          (m_tmpDir.path() / "cache").string());
    auto result = target.processProjectLock(builder::ProjectLockMode::Generate);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(available, (std::set<std::string>{ "binary", "develop" }));
    auto lock = builder::readProjectLock(builder::projectLockPath(target.projectYamlFile));
    ASSERT_TRUE(lock) << lock.error().message();
    auto base = builder::lockedDependency(*lock, "base");
    ASSERT_TRUE(base);
    EXPECT_THAT(base->resolved.modules, ElementsAre("binary", "develop"));
    EXPECT_EQ(base->resolved.reference, lockedReference(ref, false));
}

TEST_F(PullDependencyTest, ReusedNewerLocalPrimaryChoosesAGroupForItsExactReference)
{
    const auto ref =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture).value();
    const auto older =
      package::Reference::parse("main:org.deepin.base/22.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources extraSource{
        { "develop", api::types::v1::Repo{ .name = "extras", .priority = 0 } }
    };
    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(ref));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(packagesFor(refWithRepo(older, "older"))))
      .WillOnce([&](const auto &fuzzy, const auto &) -> utils::error::Result<repo::RemotePackages> {
          EXPECT_EQ(fuzzy.toString(), ref.toString());
          return packagesForModules(ref, extraSource);
      });
    std::set<std::string> available{ "binary" };
    expectModuleDownloads(ref, extraSource, available);
    EXPECT_CALL(*m_repo, getModuleList(ref)).WillOnce([&](const auto &) {
        return std::vector<std::string>(available.begin(), available.end());
    });
    auto project = builderProject();
    project.base = "org.deepin.base";
    builder::Builder target(project, m_tmpDir.path(), *m_repo, containerBuilder(), builderConfig());
    target.projectYamlFile = (m_tmpDir.path() / "linglong.yaml").string();
    utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                          (m_tmpDir.path() / "cache").string());
    auto result = target.processProjectLock(builder::ProjectLockMode::Generate);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(available, (std::set<std::string>{ "binary", "develop" }));
}

TEST_F(PullDependencyTest, LockedDependencyFetchesLegacyPrimaryBeforeExtrasFromAnotherRepo)
{
    const auto ref =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources sources{
        { "runtime", api::types::v1::Repo{ .name = "main", .priority = 10 } },
        { "develop", api::types::v1::Repo{ .name = "extras", .priority = 10 } }
    };
    EXPECT_CALL(*m_repo, clearReferenceLocal(_, _)).Times(0);
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(packagesForModules(ref, sources)));
    std::set<std::string> available;
    expectModuleDownloads(ref, sources, available);
    builder::BuilderMock target(builderProject(),
                                m_tmpDir.path(),
                                *m_repo,
                                containerBuilder(),
                                builderConfig());
    const builder::LockedDependency locked{ ref.toString(),
                                            { { "develop", "runtime" }, ref.toString() },
                                            "base" };
    auto result = target.fetchProjectDependency(builder::LockedDependencyRequest{ locked });
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(*result, ref);
    EXPECT_EQ(available, (std::set<std::string>{ "runtime", "develop" }));
}

TEST_F(PullDependencyTest, LockedDependencyDoesNotReselectAGroupForAMissingRequiredModule)
{
    const auto ref =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources sources{ { "binary",
                                         api::types::v1::Repo{ .name = "main", .priority = 10 } } };
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(packagesForModules(ref, sources)));
    std::set<std::string> available;
    expectModuleDownloads(ref, sources, available);
    builder::BuilderMock target(builderProject(),
                                m_tmpDir.path(),
                                *m_repo,
                                containerBuilder(),
                                builderConfig());
    const builder::LockedDependency locked{ ref.toString(),
                                            { { "binary", "develop" }, ref.toString() },
                                            "base" };
    auto result = target.fetchProjectDependency(builder::LockedDependencyRequest{ locked });
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("selected priority group"));
    EXPECT_EQ(available, (std::set<std::string>{ "binary" }));
}

TEST_F(PullDependencyTest, LockedDependencyReusesLocalPrimaryWithAnExtraOnlyRemoteGroup)
{
    const auto ref =
      package::Reference::parse("main:org.deepin.base/23.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources sources{
        { "develop", api::types::v1::Repo{ .name = "extras", .priority = 10 } }
    };
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(packagesForModules(ref, sources)));
    std::set<std::string> available{ "binary" };
    expectModuleDownloads(ref, sources, available);
    builder::BuilderMock target(builderProject(),
                                m_tmpDir.path(),
                                *m_repo,
                                containerBuilder(),
                                builderConfig());
    const builder::LockedDependency locked{ ref.toString(),
                                            { { "binary", "develop" }, ref.toString() },
                                            "base" };
    auto result = target.fetchProjectDependency(builder::LockedDependencyRequest{ locked });
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(available, (std::set<std::string>{ "binary", "develop" }));
}

TEST_F(PullDependencyTest, clearDependency_useRemoteFalse_returns_local_ref)
{
    auto ref = package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(ref.has_value()) << ref.error().message();

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*ref)));

    auto result =
      builder::detail::clearDependency("org.example.test/1.0.0.0/" + currentArchitecture,
                                       *m_repo,
                                       false);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(result->remote);
    ASSERT_TRUE(result->local);
    EXPECT_EQ(result->local->toString(), "main:org.example.test/1.0.0.0/" + currentArchitecture);
}

TEST_F(PullDependencyTest, clearDependency_useRemoteFalse_not_found_returns_error)
{
    LINGLONG_TRACE("clearDependency_useRemoteFalse_not_found_returns_error");

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(LINGLONG_ERR("not found")));

    auto result =
      builder::detail::clearDependency("org.example.missing/1.0.0.0/" + currentArchitecture,
                                       *m_repo,
                                       false);
    EXPECT_FALSE(result.has_value());
}

TEST_F(PullDependencyTest, clearDependency_returns_local_variant)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/3.0.0.0/" + currentArchitecture);
    auto remoteRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    auto result =
      builder::detail::clearDependency("org.example.test/2.0.0.0/" + currentArchitecture,
                                       *m_repo,
                                       true);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(result->remote);
    ASSERT_TRUE(result->local);
    EXPECT_EQ(result->local->version.toString(), "3.0.0.0");
}

TEST_F(PullDependencyTest, clearDependency_exact_version_returns_local_variant)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*m_repo, getLayerDir(_, _)).Times(0);

    auto result =
      builder::detail::clearDependency("org.example.test/1.0.0.0/" + currentArchitecture,
                                       *m_repo,
                                       true);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(result->local);
    EXPECT_FALSE(result->remote);
    EXPECT_EQ(result->local->version.toString(), "1.0.0.0");
}

TEST_F(PullDependencyTest, useRemoteTrue_prefers_remote_when_newer)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    auto remoteRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    EXPECT_CALL(*m_repo, getLayerDir(_, "binary")).WillOnce(Return(layerCached()));

    auto result = builder::detail::pullDependency("org.example.test", *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->version.toString(), "2.0.0.0");
}

TEST_F(PullDependencyTest, useRemoteTrue_prefers_local_when_newer)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/3.0.0.0/" + currentArchitecture);
    auto remoteRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).Times(0);

    auto result =
      builder::detail::pullDependency("org.example.test/2.0.0.0/" + currentArchitecture, *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->version.toString(), "3.0.0.0");
}

TEST_F(PullDependencyTest, useRemoteTrue_falls_back_to_local_when_remote_pull_fails)
{
    LINGLONG_TRACE("useRemoteTrue_falls_back_to_local_when_remote_pull_fails");

    auto localRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    auto remoteRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    EXPECT_CALL(*m_repo, getLayerDir(_, "binary")).WillOnce(Return(LINGLONG_ERR("not found")));
    EXPECT_CALL(*m_repo, prepareModules(_, _, ElementsAre("binary"), _, testing::_))
      .WillOnce(Return(LINGLONG_ERR("not found")));

    auto result = builder::detail::pullDependency("org.example.test", *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->version.toString(), "1.0.0.0");
}

TEST_F(PullDependencyTest, useRemoteTrue_equal_version_prefers_local)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    auto remoteRef =
      package::Reference::parse("main:org.example.test/2.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).Times(0);

    auto result = builder::detail::pullDependency("org.example.test", *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
}

TEST_F(PullDependencyTest, exact_version_local_match_skips_remote_lookup)
{
    auto localRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_)).Times(0);

    auto result =
      builder::detail::clearDependency("org.example.test/1.0.0.0/" + currentArchitecture,
                                       *m_repo,
                                       true);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(result->remote);
    ASSERT_TRUE(result->local);
    EXPECT_EQ(result->local->toString(), "main:org.example.test/1.0.0.0/" + currentArchitecture);
}

TEST_F(PullDependencyTest, useRemoteTrue_only_local_exists)
{
    LINGLONG_TRACE("useRemoteTrue_only_local_exists");

    auto localRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(localRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(std::move(*localRef)));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(LINGLONG_ERR("not found")));

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).Times(0);

    auto result = builder::detail::pullDependency("org.example.test", *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->toString(), "main:org.example.test/1.0.0.0/" + currentArchitecture);
}

TEST_F(PullDependencyTest, useRemoteTrue_only_remote_exists)
{
    LINGLONG_TRACE("useRemoteTrue_only_remote_exists");

    auto remoteRef =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(remoteRef.has_value());

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(LINGLONG_ERR("not found")));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(packagesFor(refWithRepo(std::move(*remoteRef)))));

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).WillOnce(Return(layerCached()));

    auto result =
      builder::detail::pullDependency("org.example.test/1.0.0.0/" + currentArchitecture, *m_repo);
    ASSERT_TRUE(result.has_value()) << result.error().message();
}

TEST_F(PullDependencyTest, PullDependencyFetchesLegacyRuntimeAsThePrimaryModule)
{
    LINGLONG_TRACE("fetch the legacy primary without a module argument");
    const auto ref =
      package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture).value();
    const repo::ModuleSources sources{
        { "runtime", api::types::v1::Repo{ .name = "legacy", .priority = 10 } }
    };
    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(packagesForModules(ref, sources)));
    std::set<std::string> available;
    expectModuleDownloads(ref, sources, available);

    auto result = builder::detail::pullDependency("org.example.test", *m_repo);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(*result, ref);
    EXPECT_EQ(available, (std::set<std::string>{ "runtime" }));
}

TEST_F(PullDependencyTest, useRemoteTrue_neither_exists_returns_error)
{
    LINGLONG_TRACE("useRemoteTrue_neither_exists_returns_error");

    EXPECT_CALL(*m_repo, clearReferenceLocal(_, true)).WillOnce(Return(LINGLONG_ERR("not found")));
    EXPECT_CALL(*m_repo, matchRemoteByPriority(testing::_, testing::_))
      .WillOnce(Return(LINGLONG_ERR("not found")));

    auto result =
      builder::detail::pullDependency("org.example.missing/1.0.0.0/" + currentArchitecture,
                                      *m_repo);
    EXPECT_FALSE(result.has_value());
}

TEST_F(PullDependencyTest, invalid_fuzzy_ref_returns_error)
{
    auto result = builder::detail::pullDependency("::invalid///ref", *m_repo);
    EXPECT_FALSE(result.has_value());
}

TEST_F(PullDependencyTest, pullResolvedRef_cached_module_returns_ok)
{
    auto ref = package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(ref.has_value()) << ref.error().message();

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).WillOnce(Return(layerCached()));

    auto result = builder::detail::pullResolvedRef(refWithRepo(std::move(*ref)), *m_repo, "binary");
    EXPECT_TRUE(result.has_value()) << result.error().message();
}

TEST_F(PullDependencyTest, pullResolvedRef_not_cached_triggers_pull)
{
    LINGLONG_TRACE("pullResolvedRef_not_cached_triggers_pull");

    auto ref = package::Reference::parse("main:org.example.test/1.0.0.0/" + currentArchitecture);
    ASSERT_TRUE(ref.has_value()) << ref.error().message();

    EXPECT_CALL(*m_repo, getLayerDir(_, _)).WillOnce(Return(LINGLONG_ERR("not found")));
    EXPECT_CALL(*m_repo, prepareModules(_, _, _, _, testing::_))
      .WillOnce([](service::Task &,
                   const package::Reference &,
                   const std::vector<std::string> &,
                   const repo::ModuleSources &remoteRepo,
                   repo::LayerView *) -> utils::error::Result<void> {
          EXPECT_THAT(
            remoteRepo,
            testing::Contains(
              testing::Pair("binary", testing::Field(&api::types::v1::Repo::name, "custom"))));
          return {};
      });

    auto result =
      builder::detail::pullResolvedRef(refWithRepo(std::move(*ref), "custom"), *m_repo, "binary");
    EXPECT_TRUE(result.has_value()) << result.error().message();
}

} // namespace
