// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/layer.h"

#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/log/log.h"

#include <fmt/ranges.h>

#include <algorithm>

namespace linglong::runtime {
namespace {

utils::error::Result<repo::LayerItem>
queryPrimaryItem(const repo::OSTreeRepo &repository,
                 const package::Reference &reference,
                 const std::optional<std::map<std::string, std::string>> &recordedModules)
{
    LINGLONG_TRACE("query runtime primary module");

    if (recordedModules) {
        auto primary = recordedModules->find("binary");
        if (primary == recordedModules->end()) {
            primary = recordedModules->find("runtime");
        }
        if (primary == recordedModules->end()) {
            return LINGLONG_ERR("recorded module view must contain binary or runtime");
        }

        return repository.getLayerItemByCommit(reference, primary->first, primary->second);
    }

    // Metadata and default content must come from the same generation.
    const auto view = repository.getUsableView(reference);
    const auto primary = repo::findPrimaryModule(view.begin(), view.end());
    if (primary != view.end()) {
        return *primary;
    }

    return LINGLONG_ERR("no primary module in the default view: " + reference.toString());
}

utils::error::Result<package::LayerDir>
resolveModuleDirectory(const repo::OSTreeRepo &repository,
                       const package::Reference &reference,
                       const std::map<std::string, std::string> &modules,
                       bool allowTemporaryMerge,
                       std::optional<package::TempLayerDir> &temporary)
{
    LINGLONG_TRACE("resolve exact module directory");

    auto directory = repository.getMergedModuleDirForView(reference, modules);
    if (directory) {
        return directory;
    }
    if (!allowTemporaryMerge) {
        return LINGLONG_ERR(
          "requested module view is unavailable and temporary merging is disabled",
          directory);
    }

    auto merged = repository.createTempMergedModuleDirForView(reference, modules);
    if (!merged) {
        return LINGLONG_ERR(merged);
    }
    temporary = std::move(*merged);
    return temporary->layerDir();
}

} // namespace

ResolvedLayer::ResolvedLayer(package::Reference ref,
                             api::types::v1::RepositoryCacheLayersItem primary,
                             std::map<std::string, std::string> selectedModules,
                             package::LayerDir directory,
                             std::optional<package::TempLayerDir> temporary,
                             std::optional<LayerExtensionInfo> extension)
    : reference(std::move(ref))
    , primaryItem(std::move(primary))
    , modules(std::move(selectedModules))
    , layerDir(std::move(directory))
    , tempLayerDir(std::move(temporary))
    , extensionOf(std::move(extension))
{
}

utils::error::Result<UnresolvedLayer>
UnresolvedLayer::create(package::Reference ref,
                        const repo::OSTreeRepo &repository,
                        const std::optional<std::map<std::string, std::string>> &modules)
{
    LINGLONG_TRACE(fmt::format("create unresolved layer from ref {}", ref.toString()));

    auto primary = queryPrimaryItem(repository, ref, modules);
    if (!primary) {
        return LINGLONG_ERR("failed to create unresolved layer", primary);
    }

    return UnresolvedLayer(std::move(ref), std::move(*primary), modules);
}

UnresolvedLayer::UnresolvedLayer(package::Reference ref,
                                 api::types::v1::RepositoryCacheLayersItem primary,
                                 std::optional<std::map<std::string, std::string>> recorded)
    : reference(std::move(ref))
    , primaryItem(std::move(primary))
    , recordedModules(std::move(recorded))
{
}

utils::error::Result<ResolvedLayer>
UnresolvedLayer::resolve(const repo::OSTreeRepo &repo,
                         const std::optional<std::vector<std::string>> &includeModules,
                         const std::optional<std::vector<std::string>> &excludeModules,
                         bool allowTemporaryMerge) const
{
    LINGLONG_TRACE("resolve layer");

    if (recordedModules) {
        auto directory = repo.getMergedModuleDirForView(reference, *recordedModules);
        if (!directory) {
            return LINGLONG_ERR(directory);
        }
        return ResolvedLayer(reference,
                             primaryItem,
                             *recordedModules,
                             *directory,
                             std::nullopt,
                             extensionOf);
    }
    std::vector<std::string> optimalModules;
    repo::LayerView selectedLayers;
    auto layer = repo.getMergedModuleDir(reference, &optimalModules, &selectedLayers);
    if (!layer) {
        return LINGLONG_ERR("layer doesn't exist: " + reference.toString(), layer);
    }

    std::optional<package::TempLayerDir> resolvedTempLayer;
    if (includeModules || excludeModules) {
        auto normalizeModules = [](std::vector<std::string> modules) {
            std::sort(modules.begin(), modules.end());
            modules.erase(std::unique(modules.begin(), modules.end()), modules.end());
            return modules;
        };

        optimalModules = normalizeModules(std::move(optimalModules));
        auto modules = includeModules ? normalizeModules(*includeModules) : optimalModules;
        if (excludeModules) {
            const auto &excluded = *excludeModules;
            auto it = std::remove_if(modules.begin(), modules.end(), [&excluded](const auto &m) {
                return std::find(excluded.begin(), excluded.end(), m) != excluded.end();
            });
            modules.erase(it, modules.end());
        }
        if (std::none_of(modules.begin(), modules.end(), [](const auto &module) {
                return module == "binary" || module == "runtime";
            })) {
            return LINGLONG_ERR("selected module view must contain binary or runtime");
        }

        if (modules != optimalModules) {
            if (modules.size() == 1) {
                auto selected =
                  std::find_if(selectedLayers.begin(), selectedLayers.end(), [&](const auto &item) {
                      return item.info.packageInfoV2Module == modules.front();
                  });
                if (selected != selectedLayers.end()) {
                    selectedLayers = { *selected };
                } else {
                    auto item = repo.getLayerItem(reference, modules.front());
                    if (!item || !repo::isReady(*item)) {
                        return LINGLONG_ERR("requested module is not Ready");
                    }
                    selectedLayers = { *item };
                }
                layer = repo.getLayerDir(selectedLayers.front());
            } else {
                repo::LayerView requestedLayers;
                std::map<std::string, std::string> requestedCommits;
                for (const auto &module : modules) {
                    auto selected = std::find_if(selectedLayers.begin(),
                                                 selectedLayers.end(),
                                                 [&](const auto &item) {
                                                     return item.info.packageInfoV2Module == module;
                                                 });
                    auto item = selected != selectedLayers.end()
                      ? utils::error::Result<repo::LayerItem>{ *selected }
                      : repo.getLayerItem(reference, module);
                    if (!item || !repo::isReady(*item)) {
                        return LINGLONG_ERR("requested module is not Ready");
                    }
                    if (requestedCommits.emplace(item->info.packageInfoV2Module, item->commit)
                          .second) {
                        requestedLayers.push_back(std::move(*item));
                    }
                }

                layer = resolveModuleDirectory(repo,
                                               reference,
                                               requestedCommits,
                                               allowTemporaryMerge,
                                               resolvedTempLayer);
                if (!layer) {
                    return LINGLONG_ERR(layer);
                }
                selectedLayers = std::move(requestedLayers);
            }
        }
    }

    if (!layer) {
        return LINGLONG_ERR("layer doesn't exist: " + reference.toString(), layer);
    }

    const auto primary = repo::findPrimaryModule(selectedLayers.begin(), selectedLayers.end());
    if (primary == selectedLayers.end()) {
        return LINGLONG_ERR("resolved view has no primary module");
    }

    std::map<std::string, std::string> selectedModules;
    for (const auto &item : selectedLayers) {
        selectedModules.emplace(item.info.packageInfoV2Module, item.commit);
    }

    return ResolvedLayer(reference,
                         *primary,
                         std::move(selectedModules),
                         *layer,
                         std::move(resolvedTempLayer),
                         extensionOf);
}
} // namespace linglong::runtime
