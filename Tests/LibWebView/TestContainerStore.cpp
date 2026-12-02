/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/LexicalPath.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibTest/TestCase.h>
#include <LibWebView/ContainerStore.h>

using namespace WebView;

static ByteString persistence_path(StringView name)
{
    auto directory = LexicalPath::join(Core::StandardPaths::tempfile_directory(), ByteString::formatted("test-container-store-{}", Core::System::getpid())).string();
    MUST(Core::Directory::create(directory, Core::Directory::CreateDirectories::Yes));
    auto path = LexicalPath::join(directory, ByteString::formatted("{}.json", name)).string();
    if (FileSystem::exists(path))
        MUST(FileSystem::remove(path, FileSystem::RecursionMode::Disallowed));
    return path;
}

static void write_file(ByteString const& path, StringView contents)
{
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(contents.bytes()));
}

static ByteString read_file(ByteString const& path)
{
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Read));
    auto contents = MUST(file->read_until_eof());
    return ByteString { contents.bytes() };
}

struct CountingObserver final : public ContainerStoreObserver {
    virtual void containers_changed() override { ++changes; }
    size_t changes { 0 };
};

TEST_CASE(colors_round_trip_through_their_names)
{
    EXPECT_EQ(all_container_colors().size(), 8u);
    for (auto color : all_container_colors())
        EXPECT_EQ(container_color_from_string(container_color_to_string(color)), color);

    EXPECT(!container_color_from_string("Blue"sv).has_value());
    EXPECT(!container_color_from_string(""sv).has_value());
    EXPECT(!container_color_from_string("magenta"sv).has_value());
}

TEST_CASE(icons_round_trip_through_their_names)
{
    EXPECT_EQ(all_container_icons().size(), 8u);
    for (auto icon : all_container_icons())
        EXPECT_EQ(container_icon_from_string(container_icon_to_string(icon)), icon);

    EXPECT(!container_icon_from_string("Circle"sv).has_value());
    EXPECT(!container_icon_from_string(""sv).has_value());
    EXPECT(!container_icon_from_string("fingerprint"sv).has_value());
}

TEST_CASE(a_new_store_has_no_containers)
{
    auto store = ContainerStore::create(persistence_path("empty"sv));
    EXPECT(store->is_persistent());
    EXPECT(store->knows_every_container());
    EXPECT(store->containers().is_empty());
    EXPECT(store->site_assignments().sites().is_empty());
    EXPECT(!store->contains(1));
}

TEST_CASE(containers_are_added_in_order_with_ids_of_their_own)
{
    auto store = ContainerStore::create();
    auto work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(store->add("Banking"sv, ContainerColor::Green));

    EXPECT_NE(work.id, 0u);
    EXPECT_NE(banking.id, 0u);
    EXPECT_NE(work.id, banking.id);

    EXPECT_EQ(store->containers().size(), 2u);
    EXPECT_EQ(store->containers()[0], work);
    EXPECT_EQ(store->containers()[1], banking);
    EXPECT_EQ(store->find(banking.id)->name, "Banking"_string);
    EXPECT_EQ(store->find(banking.id)->color, ContainerColor::Green);
}

TEST_CASE(names_are_tidied_and_checked)
{
    EXPECT_EQ(ContainerStore::normalize_name("Work"sv), "Work"_string);
    EXPECT_EQ(ContainerStore::normalize_name("  Side \t  project \n"sv), "Side project"_string);
    EXPECT_EQ(ContainerStore::normalize_name("Büro ~ 1"sv), "Büro ~ 1"_string);
    EXPECT_EQ(ContainerStore::normalize_name("12345678901234567890123456789012"sv), "12345678901234567890123456789012"_string);
    // The limit counts characters, not bytes.
    EXPECT(ContainerStore::normalize_name("üüüüüüüüüüüüüüüüüüüüüüüüüüüüüüüü"sv).has_value());

    EXPECT(!ContainerStore::normalize_name(""sv).has_value());
    EXPECT(!ContainerStore::normalize_name("   "sv).has_value());
    EXPECT(!ContainerStore::normalize_name("123456789012345678901234567890123"sv).has_value());
    EXPECT(!ContainerStore::normalize_name("Wo\x1brk"sv).has_value());
    EXPECT(!ContainerStore::normalize_name("Wo\x7frk"sv).has_value());
    EXPECT(!ContainerStore::normalize_name("\xff\xfe"sv).has_value());

    auto store = ContainerStore::create();
    auto work = TRY_OR_FAIL(store->add("  Work  "sv, ContainerColor::Blue));
    EXPECT_EQ(work.name, "Work"_string);

    EXPECT(store->add(""sv, ContainerColor::Blue).is_error());
    EXPECT(store->add("work"sv, ContainerColor::Red).is_error());
    EXPECT(store->add(" WORK "sv, ContainerColor::Red).is_error());
    EXPECT_EQ(store->containers().size(), 1u);
}

TEST_CASE(a_container_can_be_renamed_and_recolored)
{
    auto store = ContainerStore::create();
    auto work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(store->add("Banking"sv, ContainerColor::Green));

    // A container has the plainest icon until it is given another.
    EXPECT_EQ(work.icon, ContainerIcon::Circle);

    TRY_OR_FAIL(store->rename(work.id, "Office"sv));
    TRY_OR_FAIL(store->set_color(work.id, ContainerColor::Purple));
    TRY_OR_FAIL(store->set_icon(work.id, ContainerIcon::Briefcase));
    EXPECT_EQ(store->find(work.id)->name, "Office"_string);
    EXPECT_EQ(store->find(work.id)->color, ContainerColor::Purple);
    EXPECT_EQ(store->find(work.id)->icon, ContainerIcon::Briefcase);
    EXPECT_EQ(store->find(banking.id)->icon, ContainerIcon::Circle);
    EXPECT(store->set_icon(banking.id + 100, ContainerIcon::Money).is_error());

    // A container may change the case of its own name, but not take the name of another.
    TRY_OR_FAIL(store->rename(work.id, "OFFICE"sv));
    EXPECT_EQ(store->find(work.id)->name, "OFFICE"_string);
    EXPECT(store->rename(work.id, "banking"sv).is_error());
    EXPECT(store->rename(work.id, ""sv).is_error());
    EXPECT_EQ(store->find(work.id)->name, "OFFICE"_string);

    EXPECT(store->rename(banking.id + 100, "Other"sv).is_error());
    EXPECT(store->set_color(banking.id + 100, ContainerColor::Red).is_error());
}

TEST_CASE(sites_are_assigned_to_containers)
{
    auto store = ContainerStore::create();
    auto work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(store->add("Banking"sv, ContainerColor::Green));

    EXPECT_EQ(TRY_OR_FAIL(store->assign_site("https://Example.com/inbox"sv, work.id)), "example.com"_string);
    EXPECT_EQ(TRY_OR_FAIL(store->assign_site("pay.example.com"sv, banking.id)), "pay.example.com"_string);

    EXPECT_EQ(store->site_assignments().container_for_host("www.example.com"sv), work.id);
    EXPECT_EQ(store->site_assignments().container_for_host("pay.example.com"sv), banking.id);

    // Assigning a site again moves it.
    TRY_OR_FAIL(store->assign_site("example.com"sv, banking.id));
    EXPECT_EQ(store->site_assignments().container_for_host("www.example.com"sv), banking.id);
    EXPECT_EQ(store->site_assignments().sites().size(), 2u);

    EXPECT(store->assign_site("com"sv, work.id).is_error());
    EXPECT(store->assign_site("not a site"sv, work.id).is_error());
    EXPECT(store->assign_site("example.org"sv, banking.id + 100).is_error());
    EXPECT_EQ(store->site_assignments().sites().size(), 2u);

    EXPECT(store->unassign_site("https://EXAMPLE.com/"sv));
    EXPECT(!store->unassign_site("example.com"sv));
    EXPECT(!store->unassign_site("not a site"sv));
    EXPECT(!store->site_assignments().container_for_host("www.example.com"sv).has_value());
    EXPECT_EQ(store->site_assignments().container_for_host("pay.example.com"sv), banking.id);
}

TEST_CASE(removing_a_container_unassigns_its_sites_and_retires_its_id)
{
    auto store = ContainerStore::create();
    auto work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    auto banking = TRY_OR_FAIL(store->add("Banking"sv, ContainerColor::Green));
    TRY_OR_FAIL(store->assign_site("example.com"sv, work.id));
    TRY_OR_FAIL(store->assign_site("bank.example"sv, banking.id));

    TRY_OR_FAIL(store->remove(work.id));
    EXPECT(!store->contains(work.id));
    EXPECT(store->remove(work.id).is_error());
    EXPECT_EQ(store->containers().size(), 1u);
    EXPECT(!store->site_assignments().container_for_host("example.com"sv).has_value());
    EXPECT_EQ(store->site_assignments().container_for_host("bank.example"sv), banking.id);

    // The name is free again, and the container that takes it is another one.
    auto second_work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    EXPECT_NE(second_work.id, work.id);
    EXPECT_NE(second_work.id, banking.id);
}

TEST_CASE(there_is_a_limit_to_the_number_of_containers)
{
    auto store = ContainerStore::create();
    for (size_t i = 0; i < ContainerStore::maximum_container_count; ++i)
        TRY_OR_FAIL(store->add(MUST(String::formatted("Container {}", i)), ContainerColor::Blue));
    EXPECT(store->add("One too many"sv, ContainerColor::Blue).is_error());
    EXPECT_EQ(store->containers().size(), ContainerStore::maximum_container_count);
}

TEST_CASE(observers_hear_of_each_change_and_of_nothing_else)
{
    auto store = ContainerStore::create();
    CountingObserver observer;
    store->register_observer(observer);

    auto work = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    EXPECT_EQ(observer.changes, 1u);
    TRY_OR_FAIL(store->rename(work.id, "Office"sv));
    EXPECT_EQ(observer.changes, 2u);
    TRY_OR_FAIL(store->set_color(work.id, ContainerColor::Red));
    EXPECT_EQ(observer.changes, 3u);
    TRY_OR_FAIL(store->assign_site("example.com"sv, work.id));
    EXPECT_EQ(observer.changes, 4u);
    TRY_OR_FAIL(store->set_icon(work.id, ContainerIcon::Star));
    EXPECT_EQ(observer.changes, 5u);

    // Nothing changes when a container is given what it has, or when a change is refused.
    TRY_OR_FAIL(store->rename(work.id, "Office"sv));
    TRY_OR_FAIL(store->set_color(work.id, ContainerColor::Red));
    TRY_OR_FAIL(store->set_icon(work.id, ContainerIcon::Star));
    TRY_OR_FAIL(store->assign_site("example.com"sv, work.id));
    EXPECT(store->add("office"sv, ContainerColor::Blue).is_error());
    EXPECT(!store->unassign_site("example.org"sv));
    EXPECT_EQ(observer.changes, 5u);

    EXPECT(store->unassign_site("example.com"sv));
    EXPECT_EQ(observer.changes, 6u);
    TRY_OR_FAIL(store->remove(work.id));
    EXPECT_EQ(observer.changes, 7u);

    store->unregister_observer(observer);
    TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
    EXPECT_EQ(observer.changes, 7u);
}

TEST_CASE(containers_and_assignments_persist_across_a_restart)
{
    auto path = persistence_path("restart"sv);
    ContainerId work_id = 0;
    ContainerId banking_id = 0;
    ContainerId removed_id = 0;
    {
        auto store = ContainerStore::create(path);
        work_id = TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Orange, ContainerIcon::Briefcase)).id;
        removed_id = TRY_OR_FAIL(store->add("Shopping"sv, ContainerColor::Pink, ContainerIcon::Cart)).id;
        banking_id = TRY_OR_FAIL(store->add("Banking"sv, ContainerColor::Green)).id;
        TRY_OR_FAIL(store->set_icon(banking_id, ContainerIcon::Money));
        TRY_OR_FAIL(store->assign_site("example.com"sv, work_id));
        TRY_OR_FAIL(store->assign_site("shop.example"sv, removed_id));
        TRY_OR_FAIL(store->assign_site("bank.example"sv, banking_id));
        TRY_OR_FAIL(store->rename(work_id, "Office"sv));
        TRY_OR_FAIL(store->remove(removed_id));
    }

    auto store = ContainerStore::create(path);
    EXPECT(store->is_persistent());
    EXPECT_EQ(store->containers().size(), 2u);
    EXPECT_EQ(store->containers()[0], (Container { .id = work_id, .name = "Office"_string, .color = ContainerColor::Orange, .icon = ContainerIcon::Briefcase }));
    EXPECT_EQ(store->containers()[1], (Container { .id = banking_id, .name = "Banking"_string, .color = ContainerColor::Green, .icon = ContainerIcon::Money }));
    EXPECT_EQ(store->site_assignments().sites().size(), 2u);
    EXPECT_EQ(store->site_assignments().container_for_host("example.com"sv), work_id);
    EXPECT_EQ(store->site_assignments().container_for_host("bank.example"sv), banking_id);
    EXPECT(!store->site_assignments().container_for_host("shop.example"sv).has_value());

    // The ID of the removed container stays retired after the restart, even though nothing names it anymore.
    auto shopping = TRY_OR_FAIL(store->add("Shopping"sv, ContainerColor::Pink));
    EXPECT_NE(shopping.id, removed_id);
    EXPECT_NE(shopping.id, work_id);
    EXPECT_NE(shopping.id, banking_id);
}

TEST_CASE(damaged_entries_are_left_out_and_keep_their_ids)
{
    auto path = persistence_path("damaged-entries"sv);
    write_file(path, R"~~~({
        "version": 1,
        "nextId": 2,
        "containers": [
            { "id": 1, "name": "Work", "color": "blue" },
            { "id": 1, "name": "Same ID", "color": "red" },
            { "id": 0, "name": "No ID", "color": "red" },
            { "id": 7, "name": "", "color": "red" },
            { "id": 3, "name": "work", "color": "red" },
            { "id": 4, "name": "Later color", "color": "ultraviolet" },
            { "id": 5, "name": "With icon", "color": "red", "icon": "gift" },
            { "id": 6, "name": "Later icon", "color": "red", "icon": "hologram" },
            { "id": 9, "name": "Icon of another kind", "color": "red", "icon": 3 },
            { "name": "Missing ID", "color": "red" },
            "not a container"
        ],
        "siteAssignments": [
            { "site": "example.com", "container": 1 },
            { "site": "Example.ORG", "container": 1 },
            { "site": "example.net", "container": 7 },
            { "site": "example.test" },
            42
        ]
    })~~~"sv);

    auto store = ContainerStore::create(path);
    EXPECT(store->is_persistent());
    EXPECT(store->knows_every_container());
    EXPECT_EQ(store->containers().size(), 5u);
    // NB: A container that was saved before containers had icons gets the plainest one.
    EXPECT_EQ(store->containers()[0], (Container { .id = 1, .name = "Work"_string, .color = ContainerColor::Blue, .icon = ContainerIcon::Circle }));
    EXPECT_EQ(store->containers()[1], (Container { .id = 4, .name = "Later color"_string, .color = ContainerColor::Blue }));
    EXPECT_EQ(store->containers()[2], (Container { .id = 5, .name = "With icon"_string, .color = ContainerColor::Red, .icon = ContainerIcon::Gift }));
    EXPECT_EQ(store->containers()[3], (Container { .id = 6, .name = "Later icon"_string, .color = ContainerColor::Red, .icon = ContainerIcon::Circle }));
    EXPECT_EQ(store->containers()[4], (Container { .id = 9, .name = "Icon of another kind"_string, .color = ContainerColor::Red, .icon = ContainerIcon::Circle }));

    EXPECT_EQ(store->site_assignments().sites().size(), 1u);
    EXPECT_EQ(store->site_assignments().container_for_host("example.com"sv), 1u);

    // No new container gets the ID of one that the file named, damaged or not.
    auto added = TRY_OR_FAIL(store->add("New"sv, ContainerColor::Blue));
    EXPECT_EQ(added.id, 10u);
}

TEST_CASE(a_file_that_cannot_be_understood_is_left_as_it_is)
{
    for (auto contents : { "this is not JSON"sv, "[1, 2, 3]"sv, R"~~~({ "version": 2, "containers": [ { "id": 1, "name": "Future", "color": "blue" } ] })~~~"sv, "{}"sv }) {
        auto path = persistence_path("not-understood"sv);
        write_file(path, contents);

        auto store = ContainerStore::create(path);
        EXPECT(!store->is_persistent());
        EXPECT(!store->knows_every_container());
        EXPECT(store->containers().is_empty());

        // The store still works for this run, and the file keeps what it had.
        TRY_OR_FAIL(store->add("Work"sv, ContainerColor::Blue));
        EXPECT_EQ(store->containers().size(), 1u);
        EXPECT_EQ(read_file(path), contents);
    }
}

TEST_CASE(a_store_that_saves_nothing_knows_its_containers)
{
    auto store = ContainerStore::create();
    EXPECT(!store->is_persistent());
    EXPECT(store->knows_every_container());
}
