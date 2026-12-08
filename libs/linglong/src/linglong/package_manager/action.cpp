// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "action.h"

#include "linglong/api/types/v1/InteractionMessageType.hpp"
#include "linglong/api/types/v1/PackageManager1RequestInteractionAdditionalMessage.hpp"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"

#include <algorithm>

namespace linglong::service {

utils::error::Result<std::vector<DownloadQueue::Request>>
Action::downloadRequests(const std::vector<RefToInstall> &refs, bool statistics)
{
    LINGLONG_TRACE("resolve download requests");

    std::vector<DownloadQueue::Request> requests;
    for (const auto &group : refs) {
        for (const auto &module : group.modulesToDownload) {
            if (!group.remoteRepo) {
                return LINGLONG_ERR("missing source repository");
            }
            uint64_t bytes = 0;
            if (statistics) {
                auto stat = repo.getRefStatistics(module.meta);
                if (stat) {
                    bytes = stat->needed_archived;
                } else {
                    LogW("failed to get download statistics: {}", stat.error());
                }
            }
            requests.push_back({ repo.getRepoDir(),
                                 package::ReferenceWithRepo{ *group.remoteRepo, group.ref },
                                 module.module,
                                 module.meta.getRev(),
                                 bytes });
        }
    }
    return requests;
}

utils::error::Result<void> Action::installGroup(Task &task,
                                                const RefToInstall &group,
                                                DownloadQueue::Session &downloads)
{
    LINGLONG_TRACE("install reference with known download revisions");

    return pm.installRef(task, group.ref, group.modules, downloads);
}

std::string Action::getTaskName() const
{
    std::lock_guard lock(taskTextMutex);
    return taskName;
}

void Action::setTaskName(std::string name)
{
    std::lock_guard lock(taskTextMutex);
    taskName = std::move(name);
}

void Action::setTaskMessage(std::string message)
{
    std::lock_guard lock(taskTextMutex);
    taskMessage = std::move(message);
}

std::string Action::getTaskMessage() const
{
    std::lock_guard lock(taskTextMutex);
    return taskMessage;
}

utils::error::Result<void>
Action::checkAppInstallPolicy(PackageTask &task,
                              const package::Reference &targetRef,
                              const std::optional<package::Reference> &defaultRef,
                              bool confirmDowngrade)
{
    LINGLONG_TRACE("check application install policy");

    if (!defaultRef || *defaultRef == targetRef) {
        return LINGLONG_OK;
    }

    using Interaction = api::types::v1::InteractionMessageType;
    if (targetRef.version < defaultRef->version) {
        if (!options.force) {
            return LINGLONG_ERR("latest version already installed",
                                utils::error::ErrorCode::AppInstallNeedDowngrade);
        }
        if (confirmDowngrade) {
            return confirmInstallChange(task, Interaction::Downgrade, *defaultRef, targetRef);
        }
    }

    if (targetRef.version > defaultRef->version) {
        return confirmInstallChange(task, Interaction::Upgrade, *defaultRef, targetRef);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Action::confirmInstallChange(PackageTask &task,
                                                        api::types::v1::InteractionMessageType type,
                                                        const package::Reference &currentRef,
                                                        const package::Reference &targetRef)
{
    LINGLONG_TRACE("confirm installation change");

    if (options.skipInteraction) {
        return LINGLONG_OK;
    }

    auto message = api::types::v1::PackageManager1RequestInteractionAdditionalMessage{
        .localRef = currentRef.toString(),
        .remoteRef = targetRef.toString()
    };
    if (!task.requestInteraction(type, message)) {
        task.Cancel();
        return LINGLONG_ERR("action canceled");
    }

    return LINGLONG_OK;
}

utils::error::Result<void> Action::checkAppExtraModuleInstallPolicy(
  repo::OSTreeRepo &repo, const package::Reference &targetRef)
{
    LINGLONG_TRACE("check App extra module install policy");

    auto query = package::FuzzyReference::create(targetRef.channel,
                                                 targetRef.id,
                                                 std::nullopt,
                                                 targetRef.arch);
    if (!query) {
        return LINGLONG_ERR(query);
    }

    auto selected = repo.latestLocalReference(*query);
    if (!selected) {
        return LINGLONG_ERR(selected);
    }
    if (*selected != targetRef) {
        return LINGLONG_ERR("extra modules require the default main module",
                            utils::error::ErrorCode::AppInstallModuleRequireAppFirst);
    }

    return LINGLONG_OK;
}

utils::error::Result<Action::RefToInstall>
Action::gatherRefToInstall(package::Reference ref,
                           const std::vector<std::string> &modules,
                           std::optional<api::types::v1::Repo> remoteRepo,
                           bool fetchInfo)
{
    LINGLONG_TRACE("gather reference to install");

    RefToInstall group{ std::move(ref), std::move(remoteRepo), {}, {} };
    for (const auto &module : modules) {
        const bool fetchPackageInfo = fetchInfo && (module == "binary" || module == "runtime");
        auto res = gatherModuleToInstall(group, module, fetchPackageInfo);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    return group;
}

utils::error::Result<void> Action::gatherModuleToInstall(RefToInstall &group,
                                                         std::string module,
                                                         bool fetchInfo)
{
    LINGLONG_TRACE("gather module to install");

    auto local = repo.getLayerItem(group.ref, module);
    const auto &selected = local ? local->info.packageInfoV2Module : module;
    if (std::find(group.modules.begin(), group.modules.end(), selected) != group.modules.end()) {
        return LINGLONG_OK;
    }

    if (local) {
        group.modules.push_back(selected);
        group.hasPendingModules = group.hasPendingModules || !repo::isReady(*local);
        return LINGLONG_OK;
    }

    if (!group.remoteRepo) {
        return LINGLONG_ERR("no remote repository for missing module " + group.ref.toString() + "/"
                            + module);
    }

    const package::ReferenceWithRepo source{ .repo = *group.remoteRepo, .reference = group.ref };
    auto meta = repo.fetchRefMetaData(source, module, fetchInfo);
    if (!meta) {
        return LINGLONG_ERR(meta);
    }
    group.modules.push_back(module);
    group.modulesToDownload.push_back({ std::move(module), std::move(*meta) });
    return LINGLONG_OK;
}

utils::error::Result<void> Action::gatherAppDependencies(std::vector<RefToInstall> &refs,
                                                         const api::types::v1::PackageInfoV2 &info)
{
    LINGLONG_TRACE("gather application dependencies");

    std::vector<std::string> dependencies{ info.base };
    if (info.runtime) {
        dependencies.push_back(*info.runtime);
    }
    for (const auto &dependency : dependencies) {
        auto toInstall = pm.needToInstall(dependency, info.channel);
        if (!toInstall) {
            return LINGLONG_ERR(toInstall);
        }
        if (toInstall->has_value()) {
            auto source = std::move(*toInstall).value();
            auto group = std::find_if(refs.begin(), refs.end(), [&](const auto &item) {
                return item.ref == source.reference;
            });
            if (group == refs.end()) {
                refs.push_back({ std::move(source.reference), std::move(source.repo), {}, {} });
                group = refs.end() - 1;
            }

            auto res = gatherModuleToInstall(*group, "binary");
            if (!res) {
                return LINGLONG_ERR(res);
            }
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<api::types::v1::PackageInfoV2>
Action::getInstallPackageInfo(const RefToInstall &group)
{
    LINGLONG_TRACE("get installation package information");

    for (const auto &item : group.modulesToDownload) {
        if (item.module == "binary" || item.module == "runtime") {
            return item.meta.getPackageInfo();
        }
    }

    auto primary = repo.getLayerItem(group.ref);
    if (!primary) {
        return LINGLONG_ERR(primary);
    }

    return primary->info;
}

void Action::runPostInstallHooks(const package::Reference &ref)
{
    auto hooks = pm.executePostInstallHooks(ref);
    if (!hooks) {
        LogW("failed to execute post-install hooks for {}: {}", ref.toString(), hooks.error());
    }
}

} // namespace linglong::service
