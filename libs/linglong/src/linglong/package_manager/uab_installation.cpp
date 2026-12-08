// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "uab_installation.h"

#include "linglong/package_manager/data_monitor.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <set>

#include <unistd.h>

namespace linglong::service {

std::shared_ptr<UabInstallationAction> UabInstallationAction::create(
  int uabFD, PackageManager &pm, repo::OSTreeRepo &repo, api::types::v1::CommonOptions opts)
{
    auto p = new UabInstallationAction(uabFD, pm, repo, std::move(opts));
    return std::shared_ptr<UabInstallationAction>(p);
}

// distribution mode includes one or more module layers from a single package
utils::error::Result<void> UabInstallationAction::checkDistributionModeUABLayers(
  const std::vector<linglong::api::types::v1::UabLayer> &layers)
{
    LINGLONG_TRACE("check distribution mode uab layers");

    if (layers.empty()) {
        return LINGLONG_ERR("no layers found");
    }

    const bool isApp = layers.front().info.kind == "app";
    if (std::any_of(layers.begin(), layers.end(), [isApp](const auto &layer) {
            return (layer.info.kind == "app") != isApp;
        })) {
        return LINGLONG_ERR("layers from multiple packages found");
    }

    const auto &front = layers.front().info;
    std::set<std::string> modules;
    bool hasPrimary = false;
    for (const auto &layer : layers) {
        if (layer.info.arch.empty()) {
            return LINGLONG_ERR("missing architecture in UAB layer");
        }
        auto arch = package::Architecture::parse(layer.info.arch.front());
        if (!arch) {
            return LINGLONG_ERR(arch);
        }
        if (*arch != package::Architecture::currentCPUArchitecture()) {
            return LINGLONG_ERR(
              fmt::format("uab arch: {} not match host architecture", layer.info.arch.front()));
        }

        if (layer.info.id != front.id) {
            return LINGLONG_ERR("more than one layers with different id");
        }

        if (layer.info.version != front.version) {
            return LINGLONG_ERR("modules have different version");
        }

        if (layer.info.channel != front.channel) {
            return LINGLONG_ERR("modules have different channel");
        }

        const auto &module = layer.info.packageInfoV2Module;
        if (!modules.insert(module).second) {
            return LINGLONG_ERR(fmt::format("duplicate module in UAB: {}", module));
        }
        if (module == "binary" || module == "runtime") {
            if (hasPrimary) {
                return LINGLONG_ERR("UAB contains more than one main module");
            }
            hasPrimary = true;
        }
    }

    return LINGLONG_OK;
}

UabInstallationAction::UabInstallationAction(int uabFD,
                                             PackageManager &pm,
                                             repo::OSTreeRepo &repo,
                                             api::types::v1::CommonOptions opts)
    : Action(pm, repo, opts)
    , fd(dup(uabFD))
{
}

UabInstallationAction::~UabInstallationAction()
{
    close(fd);
}

utils::error::Result<void> UabInstallationAction::prepare()
{
    LINGLONG_TRACE("uab installation prepare");

    setTaskName("installing uab");
    return LINGLONG_OK;
}

utils::error::Result<void> UabInstallationAction::loadUABFile(const std::filesystem::path &path)
{
    LINGLONG_TRACE("load staged uab file");

    auto uabFileRet = package::UABFile::loadFromFile(path);
    if (!uabFileRet) {
        return LINGLONG_ERR(fmt::format("failed to load staged uab file {}", path), uabFileRet);
    }
    auto uabFile = std::move(uabFileRet).value();

    auto res = uabFile->verify();
    if (!res) {
        return LINGLONG_ERR(res);
    }
    if (!*res) {
        return LINGLONG_ERR("failed to verify uab file");
    }

    auto metaInfoRet = uabFile->getMetaInfo();
    if (!metaInfoRet) {
        return LINGLONG_ERR(metaInfoRet);
    }
    const auto &metaInfo = metaInfoRet->get();

    if (metaInfo.onlyApp.value_or(false)) {
        return LINGLONG_ERR("executable UAB installation is not supported");
    }

    auto checked = checkDistributionModeUABLayers(metaInfo.layers);
    if (!checked) {
        return LINGLONG_ERR(checked);
    }

    uabLayers = metaInfo.layers;

    this->uabFile = std::move(uabFile);

    return LINGLONG_OK;
}

utils::error::Result<void> UabInstallationAction::prepareUAB()
{
    LINGLONG_TRACE("prepare staged uab file");

    auto stagedFileRet = pm.copyToStaging(fd);
    if (!stagedFileRet) {
        return LINGLONG_ERR(stagedFileRet);
    }
    auto stagedFile = std::move(stagedFileRet).value();

    auto ret = pm.executeInstallHooks(stagedFile);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    uabMountPoint = stagedFile;
    uabMountPoint += ".unpack";
    uabMountPoint /= "unpack";

    return loadUABFile(stagedFile);
}

utils::error::Result<void> UabInstallationAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("uab installation action");

    auto cleanupStaging = utils::finally::finally([this] {
        // Unmount the bundle before removing its staging directory.
        uabFile.reset();
        auto ret = pm.cleanStaging();
        if (!ret) {
            LogW("failed to clean staging directory: {}", ret.error());
        }
    });

    TaskContainer progress(task, { 10, 85, 5 });
    auto &preparation = progress.next();
    auto ret = preInstall(task);
    if (!ret) {
        return ret;
    }
    preparation.updateProgress(100);

    ret = install(task, progress.next());
    if (!ret) {
        return ret;
    }

    return postInstall(progress.next());
}

utils::error::Result<void> UabInstallationAction::preInstall(PackageTask &task)
{
    LINGLONG_TRACE("uab installation preInstall");

    task.updateState(linglong::api::types::v1::State::Processing, "preparing uab");

    auto ret = prepareUAB();
    if (!ret) {
        return ret;
    }

    task.updateStateMessage("Preparing installation");

    return prepareInstall(task, uabLayers);
}

utils::error::Result<void> UabInstallationAction::prepareInstall(
  PackageTask &task, const std::vector<api::types::v1::UabLayer> &layers)
{
    LINGLONG_TRACE("prepare uab installation policy");

    auto ref = package::Reference::fromPackageInfo(layers.front().info);
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    targetRef = std::move(*ref);
    dependencies.clear();
    isApp = layers.front().info.kind == "app";

    const bool extraModulesOnly = std::none_of(layers.begin(), layers.end(), [](const auto &layer) {
        const auto &module = layer.info.packageInfoV2Module;
        return module == "binary" || module == "runtime";
    });
    auto primary = repo.getLayerItem(*targetRef);
    bool overwrite = false;
    if (!extraModulesOnly) {
        if (primary && repo::isReady(*primary)) {
            if (!options.force) {
                return LINGLONG_ERR("package already installed; use --force to overwrite",
                                    utils::error::ErrorCode::AppInstallAlreadyInstalled);
            }
            overwrite = true;
        }
    } else {
        if (!primary || !repo::isReady(*primary)) {
            return LINGLONG_ERR("no matched Ready main module found",
                                utils::error::ErrorCode::AppInstallModuleRequireAppFirst);
        }

        for (const auto &layer : layers) {
            if (layer.info.kind != primary->info.kind) {
                return LINGLONG_ERR(fmt::format("UAB module {} has kind {}, but the installed "
                                                "main module has kind {}",
                                                layer.info.packageInfoV2Module,
                                                layer.info.kind,
                                                primary->info.kind));
            }
        }

        if (isApp) {
            auto policy = checkAppExtraModuleInstallPolicy(repo, *targetRef);
            if (!policy) {
                return LINGLONG_ERR(policy);
            }
        }

        for (const auto &layer : layers) {
            const auto &module = layer.info.packageInfoV2Module;
            auto existing = repo.getLayerItem(*targetRef, module);
            if (existing && repo::isReady(*existing)
                && existing->info.packageInfoV2Module == module) {
                if (!options.force) {
                    return LINGLONG_ERR(
                      fmt::format("module {} already installed; use --force to overwrite", module),
                      utils::error::ErrorCode::AppInstallModuleAlreadyExists);
                }
                overwrite = true;
                break;
            }
        }
    }

    if (isApp) {
        auto current = pm.findDefaultAppRef(*targetRef);
        if (!current) {
            return LINGLONG_ERR(current);
        }

        auto policy = checkAppInstallPolicy(task, *targetRef, *current, true);
        if (!policy) {
            return LINGLONG_ERR(policy);
        }
    }

    if (overwrite) {
        auto confirmed = confirmInstallChange(task,
                                              api::types::v1::InteractionMessageType::Overwrite,
                                              *targetRef,
                                              *targetRef);
        if (!confirmed) {
            return LINGLONG_ERR(confirmed);
        }
    }

    if (isApp) {
        auto gathered = gatherAppDependencies(dependencies, layers.front().info);
        if (!gathered) {
            return LINGLONG_ERR(gathered);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> UabInstallationAction::install(PackageTask &task, Task &progress)
{
    LINGLONG_TRACE("uab installation install");

    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }

    // Unpack, install dependencies, import modules, then activate the target.
    TaskContainer stages(progress, { 15, 40, 25, 5 });
    auto &unpacking = stages.next();
    unpacking.updateStateMessage(fmt::format("Unpacking {}", targetRef->toString()));
    auto ret = uabFile->unpack(uabMountPoint);
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    unpacking.updateProgress(100);

    return installDistributionModeUAB(task, stages);
}

utils::error::Result<void> UabInstallationAction::postInstall(Task &task)
{
    LINGLONG_TRACE("uab installation postInstall");

    const auto &newRef = *targetRef;
    task.updateStateMessage(fmt::format("Finishing {}", newRef.toString()));

    if (isApp) {
        auto cleaned = pm.cleanupOtherAppVersions(newRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}", newRef.toString(), cleaned.error());
        }

        if (cleaned && *cleaned) {
            auto pruneRet =
              options.noAutoPrune.value_or(false) ? pm.pruneObjects() : pm.pruneUnused();
            if (!pruneRet) {
                LogE("failed to prune after installing {}: {}",
                     newRef.toString(),
                     pruneRet.error());
            }
        }
    }

    task.updateProgress(100);
    task.updateStateMessage("install uab successfully");

    return LINGLONG_OK;
}

utils::error::Result<void> UabInstallationAction::installUabLayer(
  Task &task, const std::vector<api::types::v1::UabLayer> &layers)
{
    LINGLONG_TRACE("install uab layers from single package");

    std::vector<std::pair<package::Reference, std::vector<repo::OSTreeRepo::LayerImport>>> groups;
    std::vector<std::filesystem::path> overlays;
    auto cleanup = utils::finally::finally([&overlays] {
        for (const auto &dir : overlays) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            if (ec) {
                LogW("failed to remove temporary directory {}", dir);
            }
        }
    });
    for (const auto &layer : layers) {
        auto ref = package::Reference::fromPackageInfo(layer.info);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        std::error_code ec;
        auto layerDirPath =
          uabMountPoint / "layers" / layer.info.id / layer.info.packageInfoV2Module;
        if (!std::filesystem::exists(layerDirPath, ec)) {
            if (ec) {
                auto msg = fmt::format("get status of {} failed: {}", layerDirPath, ec.message());
                return LINGLONG_ERR(msg);
            }

            auto msg = fmt::format("layer directory {} doesn't exist", layerDirPath);
            return LINGLONG_ERR(msg);
        }

        package::LayerDir layerDir{ layerDirPath };
        auto info = layerDir.info();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        if (info->kind != layer.info.kind
            || info->packageInfoV2Module != layer.info.packageInfoV2Module) {
            return LINGLONG_ERR("unpacked layer metadata does not match the UAB module");
        }

        if (groups.empty()) {
            auto signPath = uabFile->extractSignData(uabMountPoint.parent_path() / "sign-data");
            if (!signPath) {
                return LINGLONG_ERR(signPath);
            }
            if (!signPath->empty()) {
                overlays.emplace_back(std::move(*signPath));
            }
        }
        auto group = std::find_if(groups.begin(), groups.end(), [&](const auto &candidate) {
            return candidate.first == *ref;
        });
        if (group == groups.end()) {
            groups.emplace_back(*ref, std::vector<repo::OSTreeRepo::LayerImport>{});
            group = groups.end() - 1;
        }
        group->second.push_back({ std::move(layerDir), overlays });
    }
    for (const auto &[ref, sources] : groups) {
        if (task.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
        }

        repo::LayerView view;
        auto result = pm.importLayers(ref, sources, &view);
        if (!result) {
            return LINGLONG_ERR(result);
        }

        if (ref == *targetRef) {
            targetView = view;
        }
        if (ref != *targetRef) {
            auto activated = pm.activateRef(ref, view);
            if (!activated) {
                return LINGLONG_ERR(activated);
            }

            runPostInstallHooks(ref);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
UabInstallationAction::installDistributionModeUAB(PackageTask &task, TaskContainer &progress)
{
    LINGLONG_TRACE("install distribution mode uab");

    auto requests = downloadRequests(dependencies);
    if (!requests) {
        return LINGLONG_ERR(requests);
    }

    auto &dependencyProgress = progress.next();
    {
        DataMonitor monitor(task, dependencyProgress, [this] {
            return getTaskMessage();
        });
        auto downloads = pm.createDownloadSession(dependencyProgress, std::move(*requests));
        for (const auto &group : dependencies) {
            const auto message = fmt::format("Installing {}", group.ref.toString());
            setTaskMessage(message);
            dependencyProgress.updateStateMessage(message);

            auto installed = installGroup(dependencyProgress, group, downloads);
            if (!installed) {
                return LINGLONG_ERR(installed);
            }

            runPostInstallHooks(group.ref);
        }
    }

    dependencyProgress.updateProgress(100);

    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }

    auto &importing = progress.next();
    importing.updateStateMessage(fmt::format("Installing {}", targetRef->toString()));
    auto imported = installUabLayer(importing, uabLayers);
    if (!imported) {
        return LINGLONG_ERR(imported);
    }

    importing.updateProgress(100);

    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }

    const auto &newRef = *targetRef;

    auto &activation = progress.next();
    activation.updateStateMessage(fmt::format("Activating {}", newRef.toString()));
    auto activated = pm.activateRef(newRef, targetView);
    if (!activated) {
        return LINGLONG_ERR(activated);
    }

    runPostInstallHooks(newRef);
    activation.updateProgress(100);

    return LINGLONG_OK;
}

} // namespace linglong::service
