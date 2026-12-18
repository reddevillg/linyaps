// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "ref_installation.h"

#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace linglong::service {

std::shared_ptr<RefInstallationAction>
RefInstallationAction::create(package::FuzzyReference fuzzyRef,
                              std::vector<std::string> modules,
                              PackageManager &pm,
                              repo::OSTreeRepo &repo,
                              api::types::v1::CommonOptions opts,
                              std::optional<std::string> repoAlias)
{
    auto p =
      new RefInstallationAction(fuzzyRef, modules, pm, repo, std::move(opts), std::move(repoAlias));
    return std::shared_ptr<RefInstallationAction>(p);
}

void RefInstallationAction::checkModules(const std::vector<std::string> &modules,
                                         bool &hasBinary,
                                         bool &extraModule)
{
    for (const auto &module : modules) {
        if (module == "binary" || module == "runtime") {
            hasBinary = true;
        } else {
            extraModule = true;
        }
    }
}

bool RefInstallationAction::extraModuleOnly(const std::vector<std::string> &modules)
{
    bool hasBinary = false;
    bool extraModule = false;
    checkModules(modules, hasBinary, extraModule);

    return extraModule && !hasBinary;
}

RefInstallationAction::RefInstallationAction(package::FuzzyReference fuzzyRef,
                                             std::vector<std::string> modules,
                                             PackageManager &pm,
                                             repo::OSTreeRepo &repo,
                                             api::types::v1::CommonOptions opts,
                                             std::optional<std::string> repoAlias)
    : Action(pm, repo, opts)
    , fuzzyRef(std::move(fuzzyRef))
    , modules(std::move(modules))
    , repoAlias(std::move(repoAlias))
    , taskTotalSize(0)
    , taskNeededSize(0)
    , taskFetchedSize(0)
{
    setTaskName(fmt::format("Install {}", this->fuzzyRef.toString()));
}

utils::error::Result<void> RefInstallationAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("ref installation do action");

    mainTask = &task;

    DataMonitor monitor(5, 1, [this, &task](DataMonitor &m) {
        task.updateStateMessage(
          fmt::format("{} {:>9}", getTaskMessage(), fmt::format("[{}]", m.getHumanSpeed())));
    });

    const auto dataConnection =
      QObject::connect(mainTask,
                       &service::PackageTask::DataArrived,
                       [this, &monitor](uint arrived) {
                           monitor.dataArrived(arrived);
                           monitor.start();

                           taskFetchedSize += arrived;
                           if (taskTotalSize > 0 && taskNeededSize > 0) {
                               mainTask->updateProgress(taskFetchedSize * 100.0 / taskNeededSize);
                           }
                       });

    auto disconnectData = utils::finally::finally([dataConnection] {
        QObject::disconnect(dataConnection);
    });

    auto plan = preInstall(task);
    if (!plan) {
        return LINGLONG_ERR(plan);
    }

    auto res = install(task, *plan);
    if (!res) {
        return res;
    }

    return postInstall(task, *plan);
}

utils::error::Result<RefInstallationAction::InstallPlan>
RefInstallationAction::preInstall(Task &task)
{
    LINGLONG_TRACE("ref installation preInstall");

    task.updateState(linglong::api::types::v1::State::Processing,
                     fmt::format("Installing {} - Preparing...", fuzzyRef.id));

    if (modules.empty()) {
        return LINGLONG_ERR("no modules requested");
    }

    std::optional<api::types::v1::Repo> usedRepo;
    if (repoAlias) {
        auto selected = repo.getRepoByAlias(*repoAlias);
        if (!selected) {
            return LINGLONG_ERR(selected);
        }
        usedRepo = std::move(*selected);
    }

    const bool installingExtraModulesOnly = extraModuleOnly(modules);
    auto localRef = repo.latestLocalReference(fuzzyRef);
    if (installingExtraModulesOnly) {
        if (!localRef) {
            return LINGLONG_ERR("no matched binary module found",
                                utils::error::ErrorCode::AppInstallModuleRequireAppFirst);
        }

        // Use the locally installed binary module's version to locate corresponding remote
        // modules
        fuzzyRef.version = localRef->version.toString();
    }

    const bool localMain = localRef && localRef->version.toString() == fuzzyRef.version;
    std::optional<InstallPlan> plan;
    if (localMain) {
        auto layer = repo.getLayerItem(*localRef);
        if (!layer) {
            return LINGLONG_ERR(layer);
        }

        if (installingExtraModulesOnly && layer->info.kind == "app") {
            auto policy = checkAppExtraModuleInstallPolicy(repo, *localRef);
            if (!policy) {
                return LINGLONG_ERR(policy);
            }
        }

        auto created = createInstallPlan(*localRef, layer->info.kind == "app");
        if (!created) {
            return LINGLONG_ERR(created);
        }

        plan = std::move(*created);
    }

    std::optional<repo::RemotePackages> candidates;
    if (!plan || !plan->modulesAvailableLocally) {
        auto remote = plan ? repo.matchRemoteReferenceByPriority(plan->targetRef, usedRepo)
                           : repo.matchRemoteByPriority(fuzzyRef, usedRepo);
        if (!remote) {
            return LINGLONG_ERR(remote);
        }
        candidates = std::move(*remote);

        if (!plan) {
            auto target = candidates->getLatestPackage();
            if (!target) {
                return LINGLONG_ERR("package not found: " + target.error().message(),
                                    utils::error::ErrorCode::AppInstallNotFoundFromRemote);
            }

            const auto &targetInfo = target->second.get();
            auto targetRef = package::Reference::fromPackageInfo(targetInfo);
            if (!targetRef) {
                return LINGLONG_ERR(targetRef);
            }

            auto created = createInstallPlan(std::move(*targetRef), targetInfo.kind == "app");
            if (!created) {
                return LINGLONG_ERR(created);
            }
            plan = std::move(*created);
        }
    }

    return completeInstallPlan(std::move(*plan), candidates);
}

utils::error::Result<RefInstallationAction::InstallPlan>
RefInstallationAction::createInstallPlan(package::Reference targetRef, bool isApp)
{
    LINGLONG_TRACE("create installation plan");

    InstallPlan plan{
        .targetRef = std::move(targetRef),
        .isApp = isApp,
    };

    std::optional<package::Reference> defaultRef;
    if (plan.isApp) {
        auto selected = pm.findDefaultAppRef(plan.targetRef);
        if (!selected) {
            return LINGLONG_ERR(selected);
        }
        defaultRef = std::move(*selected);

        auto policy = checkAppInstallPolicy(*mainTask, plan.targetRef, defaultRef);
        if (!policy) {
            return LINGLONG_ERR(policy);
        }
    }

    auto requestedModules = modules;
    if (defaultRef && *defaultRef != plan.targetRef) {
        for (const auto &item : repo.getDefaultView(*defaultRef)) {
            const auto &module = item.info.packageInfoV2Module;
            if (std::find(requestedModules.begin(), requestedModules.end(), module)
                == requestedModules.end()) {
                requestedModules.push_back(module);
            }
        }
    }

    const auto activeView = repo.getActiveView(plan.targetRef);
    bool modulesInActiveView = true;
    for (const auto &module : requestedModules) {
        auto local = repo.getLayerItem(plan.targetRef, module);
        plan.modulesAvailableLocally = plan.modulesAvailableLocally && local.has_value();
        modulesInActiveView = modulesInActiveView && local
          && std::any_of(activeView.begin(), activeView.end(), [&](const auto &item) {
                                  return item.commit == local->commit;
                              });

        const auto &selected = local ? local->info.packageInfoV2Module : module;
        if (std::find(plan.modules.begin(), plan.modules.end(), selected) == plan.modules.end()) {
            plan.modules.push_back(selected);
        }
    }
    if (modulesInActiveView && repo.hasViewDirectory(plan.targetRef, activeView)) {
        return LINGLONG_ERR("requested modules already installed",
                            extraModuleOnly(modules)
                              ? utils::error::ErrorCode::AppInstallModuleAlreadyExists
                              : utils::error::ErrorCode::AppInstallAlreadyInstalled);
    }

    return plan;
}

utils::error::Result<RefInstallationAction::InstallPlan> RefInstallationAction::completeInstallPlan(
  InstallPlan plan, const std::optional<repo::RemotePackages> &candidates)
{
    LINGLONG_TRACE("complete installation plan");

    repo::ModuleSources sources;
    auto selected = plan.modules;
    if (!plan.modulesAvailableLocally && candidates) {
        auto selectedModules =
          pm.selectInstallModules(plan.targetRef, plan.modules, *candidates, modules);
        if (!selectedModules) {
            return LINGLONG_ERR(selectedModules);
        }
        selected = std::move(*selectedModules);

        // Dropping unavailable inherited modules can leave a wholly local request.
        sources = candidates->getReferenceSources(plan.targetRef, selected);
    }

    auto target = gatherRefToInstall(plan.targetRef, selected, sources, plan.isApp);
    if (!target) {
        return LINGLONG_ERR(target);
    }

    if (plan.isApp && target->needsInstall()) {
        auto info = getInstallPackageInfo(*target);
        if (!info) {
            return LINGLONG_ERR(info);
        }

        auto res = gatherAppDependencies(plan.refs, *info);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    // Prepare dependencies before the target, including targets with only local work.
    plan.refs.push_back(std::move(*target));
    plan.modules.clear();
    return plan;
}

utils::error::Result<void> RefInstallationAction::install(Task &task, const InstallPlan &plan)
{
    LINGLONG_TRACE("execute installation plan");

    if (plan.needsDownload()) {
        for (const auto &group : plan.refs) {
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
    }

    LogD("install total size {}, need download size {}", taskTotalSize, taskNeededSize);

    for (const auto &group : plan.refs) {
        const auto message = fmt::format("Installing {}", group.ref.toString());
        setTaskMessage(message);
        task.updateStateMessage(message);

        auto installed = pm.installRef(task, group.ref, group.modules, group.sources());
        if (!installed) {
            return LINGLONG_ERR(installed);
        }

        runPostInstallHooks(group.ref);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> RefInstallationAction::postInstall(Task &task, const InstallPlan &plan)
{
    LINGLONG_TRACE("ref installation postInstall");

    if (plan.isApp) {
        auto cleaned = pm.cleanupOtherAppVersions(plan.targetRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}",
                 plan.targetRef.toString(),
                 cleaned.error());
        }

        if (cleaned && *cleaned) {
            auto pruneRet =
              options.noAutoPrune.value_or(false) ? this->repo.prune() : pm.pruneUnused();
            if (!pruneRet) {
                LogE("failed to prune after installing {}: {}",
                     plan.targetRef.toString(),
                     pruneRet.error());
            }
        }
    }

    task.updateState(linglong::api::types::v1::State::Succeed,
                     fmt::format("Install {} success", plan.targetRef.toString()));

    return LINGLONG_OK;
}

} // namespace linglong::service
