// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <algorithm>
#include <string_view>

namespace linglong::repo {

constexpr bool isPrimaryModule(std::string_view module) noexcept
{
    return module == "binary" || module == "runtime";
}

template <typename Iterator>
Iterator findPrimaryModule(Iterator first, Iterator last)
{
    auto binary = std::find_if(first, last, [](const auto &item) {
        return item.info.packageInfoV2Module == "binary";
    });
    if (binary != last) {
        return binary;
    }

    return std::find_if(first, last, [](const auto &item) {
        return item.info.packageInfoV2Module == "runtime";
    });
}

} // namespace linglong::repo
