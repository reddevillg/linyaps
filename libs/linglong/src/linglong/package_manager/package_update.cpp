// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "package_update.h"

#include "linglong/api/types/v1/CommonOptions.hpp"
#include "linglong/extension/extension.h"
#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

namespace linglong::service {

std::shared_ptr<PackageUpdateAction>
PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
                            bool depsOnly,
                            bool noAutoPrune,
                            PackageManager &pm,
                            repo::OSTreeRepo &repo)
{
    auto p = new PackageUpdateAction(std::move(toUpgrade), depsOnly, noAutoPrune, pm, repo);
    return std::shared_ptr<PackageUpdateAction>(p);
}

PackageUpdateAction::PackageUpdateAction(
  std::vector<api::types::v1::PackageManager1Package> toUpgrade,
  bool depsOnly,
  bool noAutoPrune,
  PackageManager &pm,
  repo::OSTreeRepo &repo)
    : Action(pm, repo, api::types::v1::CommonOptions{})
    , toUpgrade(std::move(toUpgrade))
    , depsOnly(depsOnly)
    , noAutoPrune(noAutoPrune)
    , taskTotalSize(0)
    , taskNeededSize(0)
    , taskFetchedSize(0)
{
}

utils::error::Result<void> PackageUpdateAction::prepare()
{
    LINGLONG_TRACE("package update prepare");

    if (prepared) {
        return LINGLONG_OK;
    }

    prepared = true;
    setTaskName(fmt::format("update apps"));
    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("package update action");

    task.updateState(linglong::api::types::v1::State::Processing, "Updating applications");

    if (!prepared) {
        return LINGLONG_ERR("action not prepared");
    }

    // check if the app is already installed
    auto apps = repo.listLocalApps();
    if (!apps) {
        return LINGLONG_ERR(apps.error());
    }

    if (!toUpgrade.empty()) {
        for (const auto &ref : toUpgrade) {
            auto it = std::find_if(apps->begin(), apps->end(), [&ref](const auto &app) {
                return app.id == ref.id && app.channel == ref.channel;
            });
            if (it != apps->end()) {
                appsToUpgrade.emplace_back(*it);
            }
        }
    } else {
        appsToUpgrade = std::move(apps).value();
    }

    if (appsToUpgrade.empty()) {
        return LINGLONG_ERR("No apps to upgrade", utils::error::ErrorCode::AppUpgradeLocalNotFound);
    }

    auto res = update(task);
    if (!res) {
        return LINGLONG_ERR(res.error());
    }

    auto postUpdateRet = postUpdate(task);
    if (!postUpdateRet) {
        return LINGLONG_ERR(postUpdateRet.error());
    }

    task.updateState(linglong::api::types::v1::State::Succeed, "Update applications success");

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::update(PackageTask &task)
{
    LINGLONG_TRACE("package update");

    DataMonitor monitor(5, 1, [this, &task](DataMonitor &m) {
        task.updateStateMessage(
          fmt::format("{} {:>9}", getTaskMessage(), fmt::format("[{}]", m.getHumanSpeed())));
    });

    const auto dataConnection =
      QObject::connect(&task,
                       &service::PackageTask::DataArrived,
                       [this, &task, &monitor](uint arrived) {
                           monitor.dataArrived(arrived);
                           monitor.start();
                           monitor.pause(false);

                           if (taskTotalSize > 0 && taskNeededSize > 0) {
                               taskFetchedSize += arrived;
                               task.updateProgress(taskFetchedSize * 100.0 / taskNeededSize);
                           }
                       });

    auto disconnectData = utils::finally::finally([dataConnection] {
        QObject::disconnect(dataConnection);
    });

    bool allFailed = true;
    for (const auto &app : appsToUpgrade) {
        if (task.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled");
        }

        auto res = updateApp(task, app, depsOnly);
        if (!res) {
            LogW("failed to update app {}: {}", app.id, res.error());
            task.sendMessage(
              fmt::format("failed to update app {}: {}", app.id, res.error().message()));
            continue;
        }
        monitor.pause(true);
        allFailed = false;
    }

    if (allFailed) {
        return LINGLONG_ERR("all apps failed to upgrade",
                            utils::error::ErrorCode::AppUpgradeFailed);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::postUpdate([[maybe_unused]] Task &task)
{
    LINGLONG_TRACE("package update postUpdate");

    if (repositoryChanged) {
        auto pruneRet = noAutoPrune ? repo.prune() : pm.pruneUnused();
        if (!pruneRet) {
            LogE("failed to prune after update: {}", pruneRet.error());
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::updateApp(Task &task,
                                                          const api::types::v1::PackageInfoV2 &app,
                                                          bool depsOnly)
{
    LINGLONG_TRACE(fmt::format("update app: {} depsOnly: {}", app.id, depsOnly));

    // reset task status
    taskTotalSize = 0;
    taskNeededSize = 0;
    taskFetchedSize = 0;

    const auto message = fmt::format("Checking for updates {}", app.id);
    setTaskMessage(message);
    task.resetProgress(message);

    auto localRef = package::Reference::fromPackageInfo(app);
    if (!localRef) {
        return LINGLONG_ERR(localRef);
    }

    std::optional<RefToInstall> appToInstall;
    if (!depsOnly) {
        auto fuzzyRef =
          package::FuzzyReference::create(app.channel, app.id, std::nullopt, std::nullopt);
        if (!fuzzyRef) {
            return LINGLONG_ERR(fuzzyRef);
        }

        std::optional<package::Reference> local{ *localRef };
        auto res = gatherRefToUpdate(*fuzzyRef, local);
        if (!res) {
            return LINGLONG_ERR(res);
        }
        appToInstall = std::move(*res);
    }

    std::optional<api::types::v1::PackageInfoV2> newAppInfo;
    if (appToInstall) {
        auto info = getInstallPackageInfo(*appToInstall);
        if (!info) {
            return LINGLONG_ERR(info);
        }
        newAppInfo = std::move(info).value();
    }

    RefsToInstall refsToInstall;
    auto res = gatherAppDepsToUpgrade(refsToInstall, newAppInfo ? newAppInfo.value() : app);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    std::optional<package::Reference> targetRef;
    if (appToInstall) {
        targetRef = appToInstall->ref;
        refsToInstall.push_back(std::move(*appToInstall));
    }

    for (const auto &group : refsToInstall) {
        for (const auto &item : group.modulesToDownload) {
            auto stat = repo.getRefStatistics(item.meta);
            if (!stat) {
                LogW("failed to get stat {}", stat.error());
                continue;
            }

            taskTotalSize += stat->archived;
            taskNeededSize += stat->needed_archived;
        }
    }

    LogD("update total size {}, need download size {}", taskTotalSize, taskNeededSize);

    for (const auto &group : refsToInstall) {
        const auto message = fmt::format("Updating {}", group.ref.toString());
        setTaskMessage(message);
        task.updateStateMessage(message);

        auto installed = pm.installRef(task, group.ref, group.modules, group.remoteRepo);
        if (!installed) {
            return LINGLONG_ERR(installed);
        }
        repositoryChanged = true;

        runPostInstallHooks(group.ref);
    }

    if (targetRef) {
        auto cleaned = pm.cleanupOtherAppVersions(*targetRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}", targetRef->toString(), cleaned.error());
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<std::optional<Action::RefToInstall>>
PackageUpdateAction::gatherRefToUpdate(const package::FuzzyReference &fuzzyRef,
                                       std::optional<package::Reference> &local,
                                       bool installIfMissing)
{
    LINGLONG_TRACE("gather reference to update");

    auto res = pm.needToUpgrade(fuzzyRef, local, installIfMissing);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    if (!res->has_value()) {
        return std::nullopt;
    }

    const auto &[remoteRef, modules] = res->value();
    auto group = gatherRefToInstall(remoteRef.reference, modules, remoteRef.repo, true);
    if (!group) {
        return LINGLONG_ERR(group);
    }

    return std::optional<RefToInstall>{ std::move(*group) };
}

utils::error::Result<void> PackageUpdateAction::gatherExtensionsToUpdate(
  RefsToInstall &refsToInstall, const api::types::v1::PackageInfoV2 &info)
{
    LINGLONG_TRACE("gather extensions to upgrade info");

    if (!info.extensions) {
        return LINGLONG_OK;
    }

    for (const auto &extension : *info.extensions) {
        std::string name = extension.name;
        auto ext = extension::ExtensionFactory::makeExtension(name);
        if (!ext->shouldEnable(name)) {
            continue;
        }
        auto res = gatherDepsToUpdate(refsToInstall,
                                      fmt::format("{}/{}", name, extension.version),
                                      info.channel,
                                      true);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherDepsToUpdate(RefsToInstall &refsToInstall,
                                                                   const std::string &refStr,
                                                                   const std::string &channel,
                                                                   bool isExtension)
{
    LINGLONG_TRACE("gather to upgrade info from deps");

    auto fuzzyRef = package::FuzzyReference::parse(refStr);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    if (!channel.empty() && !fuzzyRef->channel) {
        fuzzyRef->channel = channel;
    }

    std::optional<package::Reference> local;
    auto toUpdate = gatherRefToUpdate(*fuzzyRef, local, !isExtension);
    if (!toUpdate) {
        return LINGLONG_ERR(toUpdate);
    }

    api::types::v1::PackageInfoV2 info;
    if (!isExtension) {
        if (toUpdate->has_value()) {
            auto parsed = getInstallPackageInfo(**toUpdate);
            if (!parsed) {
                return LINGLONG_ERR(parsed);
            }
            info = std::move(*parsed);
        } else if (local) {
            const auto view = repo.getDefaultView(*local);
            const auto primary = repo::findPrimaryModule(view.begin(), view.end());
            if (primary == view.end()) {
                return LINGLONG_ERR("no primary module in the default view: " + local->toString());
            }

            info = primary->info;
        }
    }

    if (toUpdate->has_value()) {
        auto &group = **toUpdate;
        if (std::none_of(refsToInstall.begin(), refsToInstall.end(), [&](const auto &existing) {
                return existing.ref == group.ref;
            })) {
            refsToInstall.push_back(std::move(group));
        }
    }

    if (!isExtension) {
        auto res = gatherExtensionsToUpdate(refsToInstall, info);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherAppDepsToUpgrade(
  RefsToInstall &refsToInstall, const api::types::v1::PackageInfoV2 &info)
{
    LINGLONG_TRACE("gather app deps to upgrade info");

    auto res = gatherDepsToUpdate(refsToInstall, info.base, info.channel);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (info.runtime) {
        res = gatherDepsToUpdate(refsToInstall, *info.runtime, info.channel);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    res = gatherExtensionsToUpdate(refsToInstall, info);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return LINGLONG_OK;
}

} // namespace linglong::service
