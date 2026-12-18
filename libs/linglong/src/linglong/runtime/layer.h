// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/ExtensionDefine.hpp"
#include "linglong/api/types/v1/RepositoryCacheLayersItem.hpp"
#include "linglong/package/layer_dir.h"
#include "linglong/package/reference.h"
#include "linglong/utils/error/error.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace linglong::repo {
class OSTreeRepo;
}

namespace linglong::runtime {

struct LayerExtensionInfo
{
    api::types::v1::ExtensionDefine extensionInfo;
    std::string forRef;
};

class UnresolvedLayer;

class ResolvedLayer
{
public:
    ResolvedLayer(const ResolvedLayer &) = delete;
    ResolvedLayer &operator=(const ResolvedLayer &) = delete;
    ResolvedLayer(ResolvedLayer &&) = default;
    ResolvedLayer &operator=(ResolvedLayer &&) = default;

    const package::Reference &getReference() const noexcept { return reference; }

    const api::types::v1::RepositoryCacheLayersItem &getPrimaryItem() const noexcept
    {
        return primaryItem;
    }

    const package::LayerDir &getLayerDir() const noexcept { return layerDir; }

    const std::map<std::string, std::string> &getModules() const noexcept { return modules; }

    const std::optional<LayerExtensionInfo> &getExtensionInfo() const noexcept
    {
        return extensionOf;
    }

private:
    friend class UnresolvedLayer;

    ResolvedLayer(package::Reference ref,
                  api::types::v1::RepositoryCacheLayersItem primary,
                  std::map<std::string, std::string> selectedModules,
                  package::LayerDir directory,
                  std::optional<package::TempLayerDir> temporary,
                  std::optional<LayerExtensionInfo> extension);

    package::Reference reference;
    api::types::v1::RepositoryCacheLayersItem primaryItem;
    std::map<std::string, std::string> modules;
    package::LayerDir layerDir;
    std::optional<package::TempLayerDir> tempLayerDir;
    std::optional<LayerExtensionInfo> extensionOf;
};

class UnresolvedLayer
{
public:
    UnresolvedLayer(const UnresolvedLayer &) = delete;
    UnresolvedLayer &operator=(const UnresolvedLayer &) = delete;
    UnresolvedLayer(UnresolvedLayer &&) = default;
    UnresolvedLayer &operator=(UnresolvedLayer &&) = default;

    static utils::error::Result<UnresolvedLayer>
    create(package::Reference ref,
           const repo::OSTreeRepo &repository,
           const std::optional<std::map<std::string, std::string>> &modules = std::nullopt);

    utils::error::Result<ResolvedLayer>
    resolve(const repo::OSTreeRepo &repository,
            const std::optional<std::vector<std::string>> &includeModules = std::nullopt,
            const std::optional<std::vector<std::string>> &excludeModules = std::nullopt,
            bool allowTemporaryMerge = false) const;

    const package::Reference &getReference() const noexcept { return reference; }

    const api::types::v1::RepositoryCacheLayersItem &getPrimaryItem() const noexcept
    {
        return primaryItem;
    }

    void setExtensionInfo(LayerExtensionInfo info) { extensionOf = std::move(info); }

    const std::optional<LayerExtensionInfo> &getExtensionInfo() const noexcept
    {
        return extensionOf;
    }

private:
    UnresolvedLayer(package::Reference ref,
                    api::types::v1::RepositoryCacheLayersItem primary,
                    std::optional<std::map<std::string, std::string>> recorded);

    package::Reference reference;
    api::types::v1::RepositoryCacheLayersItem primaryItem;
    std::optional<std::map<std::string, std::string>> recordedModules;
    std::optional<LayerExtensionInfo> extensionOf;
};

} // namespace linglong::runtime
