// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package/fuzzy_reference.h"
#include "linglong/package_manager/action.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/repo/remote_packages.h"

namespace linglong::service {

class Task;

class RefInstallationAction : public Action
{
public:
    static std::shared_ptr<RefInstallationAction> create(package::FuzzyReference fuzzyRef,
                                                         std::vector<std::string> modules,
                                                         PackageManager &pm,
                                                         repo::OSTreeRepo &repo,
                                                         api::types::v1::CommonOptions options,
                                                         std::optional<std::string> repoAlias,
                                                         bool downloadOnly = false);

    static void checkModules(const std::vector<std::string> &modules,
                             bool &hasBinary,
                             bool &extraModule);
    static bool extraModuleOnly(const std::vector<std::string> &modules);

    virtual ~RefInstallationAction() = default;

    utils::error::Result<void> prepare() override { return LINGLONG_OK; }

    utils::error::Result<void> doAction(PackageTask &task) override;

private:
    struct InstallPlan
    {
        package::Reference targetRef;
        bool isApp;
        // Target module names before the plan is completed.
        std::vector<std::string> modules;
        bool modulesAvailableLocally{ true };
        std::vector<RefToInstall> refs;
    };

    utils::error::Result<InstallPlan> preInstall(Task &task);
    utils::error::Result<void> install(Task &task,
                                       const InstallPlan &plan,
                                       DownloadQueue::Session &downloads);
    utils::error::Result<void> postInstall(Task &task, const InstallPlan &plan);

    utils::error::Result<InstallPlan> createInstallPlan(package::Reference targetRef, bool isApp);
    utils::error::Result<InstallPlan>
    completeInstallPlan(InstallPlan plan, const std::optional<repo::RemotePackages> &candidates);

    RefInstallationAction(package::FuzzyReference fuzzyRef,
                          std::vector<std::string> modules,
                          PackageManager &pm,
                          repo::OSTreeRepo &repo,
                          api::types::v1::CommonOptions options,
                          std::optional<std::string> repoAlias,
                          bool downloadOnly);

    package::FuzzyReference fuzzyRef;
    const std::vector<std::string> modules;

    std::optional<std::string> repoAlias;
    const bool downloadOnly;
    PackageTask *mainTask;
};

} // namespace linglong::service
