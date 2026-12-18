/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/repo/migrate.h"

#include <common/tempdir.h>
#include <ostree.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace linglong::repo;

namespace {

linglong::api::types::v1::RepoConfigV2 makeConfig()
{
    return linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .priority = 0,
                                                   .url = "https://example.com/repo" } },
        .version = 2,
    };
}

} // namespace

TEST(MigrateVersionTest, ParsesTheThreeComponents)
{
    const auto v = detail::parseVersion("1.7.3");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(v->major, 1);
    EXPECT_EQ(v->minor, 7);
    EXPECT_EQ(v->patch, 3);
}

TEST(MigrateVersionTest, RejectsMalformedVersions)
{
    for (const auto *input : { "", "1", "1.7", "1.7.0.1", "1.7.x", "a.b.c" }) {
        EXPECT_FALSE(detail::parseVersion(input).has_value()) << "input: " << input;
    }
}

TEST(MigrateVersionTest, OrdersByComponentNotByLooseComparison)
{
    const auto threshold = detail::parseVersion("1.7.0");
    ASSERT_TRUE(threshold.has_value());

    const std::vector<std::pair<const char *, bool>> cases = {
        // A repo older than 1.7.0 must migrate.
        { "1.6.0", true },
        { "0.9.9", true },
        // Equal or newer must not.
        { "1.7.0", false },
        { "1.8.0", false },
        { "1.10.0", false },
        { "2.0.0", false },
        { "2.3.4", false },
        { "3.1.0", false },
        { "10.0.0", false },
    };

    for (const auto &[input, expected] : cases) {
        const auto from = detail::parseVersion(input);
        ASSERT_TRUE(from.has_value()) << "input: " << input;
        EXPECT_EQ(*from < *threshold, expected)
          << input << " < 1.7.0 should be " << (expected ? "true" : "false");
    }
}

TEST(MigrateVersionTest, ComparingPermutationsIsConsistent)
{
    // Whatever the pair is, exactly one of a<b, a==b, b<a holds.
    for (const auto *lhs : { "1.6.0", "1.7.0", "1.8.0", "2.0.0", "10.0.0" }) {
        for (const auto *rhs : { "1.6.0", "1.7.0", "1.8.0", "2.0.0", "10.0.0" }) {
            const auto a = detail::parseVersion(lhs);
            const auto b = detail::parseVersion(rhs);
            ASSERT_TRUE(a && b);
            const int holds = (*a < *b ? 1 : 0) + (*a == *b ? 1 : 0) + (*b < *a ? 1 : 0);
            EXPECT_EQ(holds, 1) << lhs << " vs " << rhs;
        }
    }
}

TEST(MigrateLayoutTest, AlreadyMigratedRefsAreNotOverwritten)
{
    TempDir dir;
    std::ofstream{ dir.path() / ".version" } << "1.5.0";

    auto repoPath = dir.path() / "repo";
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) gf = g_file_new_for_path(repoPath.c_str());
    g_autoptr(OstreeRepo) repo = ostree_repo_new(gf);
    ASSERT_NE(repo, nullptr);
    ASSERT_TRUE(ostree_repo_create(repo, OSTREE_REPO_MODE_BARE, nullptr, &gErr))
      << (gErr ? gErr->message : "ostree_repo_create failed");

    // Three legacy unprefixed refs, each of which already has a "stable:"
    // counterpart. Two of the prefixed refs intentionally keep a different
    // checksum: if migration re-applies an already-migrated ref it would
    // overwrite those checksums.
    const char *checksumA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const char *checksumB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const char *checksumC = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    const char *oldChecksumB = "1111111111111111111111111111111111111111111111111111111111111111";
    const char *oldChecksumC = "2222222222222222222222222222222222222222222222222222222222222222";

    ASSERT_TRUE(ostree_repo_prepare_transaction(repo, nullptr, nullptr, &gErr));
    ostree_repo_transaction_set_ref(repo, nullptr, "org.test.aaa/main", checksumA);
    ostree_repo_transaction_set_ref(repo, nullptr, "org.test.bbb/main", checksumB);
    ostree_repo_transaction_set_ref(repo, nullptr, "org.test.ccc/main", checksumC);
    ostree_repo_transaction_set_ref(repo, "stable", "org.test.aaa/main", checksumA);
    ostree_repo_transaction_set_ref(repo, "stable", "org.test.bbb/main", oldChecksumB);
    ostree_repo_transaction_set_ref(repo, "stable", "org.test.ccc/main", oldChecksumC);
    ASSERT_NE(ostree_repo_commit_transaction(repo, nullptr, nullptr, &gErr), 0)
      << (gErr ? gErr->message : "commit transaction failed");

    // Provide the legacy layer paths so a buggy migration that re-applies the
    // already-migrated refs still completes. The checksum overwrite is what
    // this test must catch, not the missing layers error.
    for (const auto *name : { "org.test.aaa", "org.test.bbb", "org.test.ccc" }) {
        std::filesystem::create_directories(dir.path() / "layers" / name);
        std::ofstream{ dir.path() / "layers" / name / "main" } << "";
    }

    auto migrated = detail::migrateLegacyLayout(repo, dir.path(), makeConfig());
    ASSERT_TRUE(migrated) << migrated.error().message();

    g_autoptr(GHashTable) refs = nullptr;
    ASSERT_TRUE(ostree_repo_list_refs(repo, nullptr, &refs, nullptr, &gErr));

    struct Checksums
    {
        std::string a;
        std::string b;
        std::string c;
    } seen;

    g_hash_table_foreach(
      refs,
      [](gpointer key, gpointer value, gpointer data) {
          auto *d = static_cast<Checksums *>(data);
          std::string_view ref{ static_cast<const char *>(key) };
          std::string_view checksum{ static_cast<const char *>(value) };
          if (ref == "stable:org.test.aaa/main") {
              d->a = std::string{ checksum };
          }
          if (ref == "stable:org.test.bbb/main") {
              d->b = std::string{ checksum };
          }
          if (ref == "stable:org.test.ccc/main") {
              d->c = std::string{ checksum };
          }
      },
      &seen);

    // Already-migrated refs must keep their existing checksums. The previous
    // refPrefix.append() bug only checked the first candidate correctly and
    // re-applied the rest, overwriting these values.
    EXPECT_EQ(seen.a, checksumA) << "stable:org.test.aaa/main was overwritten";
    EXPECT_EQ(seen.b, oldChecksumB) << "stable:org.test.bbb/main was overwritten";
    EXPECT_EQ(seen.c, oldChecksumC) << "stable:org.test.ccc/main was overwritten";
}
