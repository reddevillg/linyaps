// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/UabLayer.hpp"
#include "linglong/package/uab_file.h"
#include "linglong/package_manager/action.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"

#include <optional>
#include <vector>

namespace linglong::service {

class UabInstallationAction : public Action
{
public:
    static std::shared_ptr<UabInstallationAction> create(int uabFD,
                                                         PackageManager &pm,
                                                         repo::OSTreeRepo &repo,
                                                         api::types::v1::CommonOptions options);

    static utils::error::Result<void>
    checkDistributionModeUABLayers(const std::vector<linglong::api::types::v1::UabLayer> &layers);

    virtual ~UabInstallationAction();

    virtual utils::error::Result<void> prepare();
    virtual utils::error::Result<void> doAction(PackageTask &task);

protected:
    virtual utils::error::Result<void> preInstall(PackageTask &task);
    virtual utils::error::Result<void> install(PackageTask &task, Task &progress);
    virtual utils::error::Result<void> postInstall(Task &task);

private:
    friend class UabInstallationTest;

    UabInstallationAction(int uabFD,
                          PackageManager &pm,
                          repo::OSTreeRepo &repo,
                          api::types::v1::CommonOptions options);

    utils::error::Result<void> installDistributionModeUAB(PackageTask &task,
                                                          TaskContainer &progress);
    utils::error::Result<void> prepareUAB();
    utils::error::Result<void> prepareInstall(PackageTask &task,
                                              const std::vector<api::types::v1::UabLayer> &layers);
    utils::error::Result<void> loadUABFile(const std::filesystem::path &path);
    utils::error::Result<void> installUabLayer(Task &task,
                                               const std::vector<api::types::v1::UabLayer> &layers);

    int fd;
    std::optional<package::Reference> targetRef;
    repo::LayerView targetView;
    bool isApp{ false };
    std::vector<RefToInstall> dependencies;
    std::vector<api::types::v1::UabLayer> uabLayers;
    std::unique_ptr<package::UABFile> uabFile;
    std::filesystem::path uabMountPoint;
};

} // namespace linglong::service
