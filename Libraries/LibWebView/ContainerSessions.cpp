/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashTable.h>
#include <AK/LexicalPath.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibCore/DirIterator.h>
#include <LibCore/Directory.h>
#include <LibDatabase/Database.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebCommon/Permissions/Permissions.h>
#include <LibWebView/BlobURLStore.h>
#include <LibWebView/ContainerSessions.h>
#include <LibWebView/CookieJar.h>
#include <LibWebView/HSTSStore.h>
#include <LibWebView/PermissionManager.h>
#include <LibWebView/StorageJar.h>

namespace WebView {

static ByteString directory_of_container(ByteString const& directory, ContainerId container_id)
{
    return LexicalPath::join(directory, ByteString::formatted("{}", container_id)).string();
}

ContainerSessions::ContainerSessions(NonnullOwnPtr<ContainerStore> store, Directories directories, KeepsDatabases keeps_databases, PermissionManager& ordinary_permission_manager)
    : m_store(move(store))
    , m_directories(move(directories))
    , m_keeps_databases(keeps_databases)
    , m_ordinary_permission_manager(ordinary_permission_manager)
{
}

ContainerSessions::~ContainerSessions() = default;

RefPtr<BrowsingSession> ContainerSessions::session_if_made(ContainerId container_id) const
{
    if (auto entry = m_sessions.get(container_id); entry.has_value())
        return entry->session;
    return nullptr;
}

NonnullRefPtr<BrowsingSession> ContainerSessions::session_for(ContainerId container_id)
{
    if (auto entry = m_sessions.get(container_id); entry.has_value())
        return entry->session;

    auto session = BrowsingSession::create_for_container(container_id);

    // NB: Only what belongs to a container that the store saves may be saved. Anything else would stay behind with no
    //     container to find it by, or be found by a container that is given the ID later.
    auto saves_site_data = m_store->is_persistent() && m_store->contains(container_id);

    auto has_own_permission_defaults = HasOwnPermissionDefaults::No;
    if (saves_site_data) {
        auto path = LexicalPath::join(directory_of_container(m_directories.config, container_id), "Permissions.json"sv).string();
        session->permission_manager = PermissionManager::create_for_ordinary_session(move(path));
        has_own_permission_defaults = HasOwnPermissionDefaults::Yes;
    } else {
        session->permission_manager = PermissionManager::create_for_private_session(m_ordinary_permission_manager);
    }

    if (saves_site_data && m_keeps_databases == KeepsDatabases::Yes) {
        if (auto result = open_databases(*session, directory_of_container(m_directories.data, container_id)); result.is_error())
            warnln("Unable to open the browsing database of container {}: {}", container_id, result.error());
    }
    if (!session->cookie_jar)
        session->cookie_jar = CookieJar::create();
    if (!session->hsts_store)
        session->hsts_store = HSTSStore::create();
    if (!session->storage_jar)
        session->storage_jar = StorageJar::create();
    session->blob_url_store = make<BlobURLStore>();

    m_sessions.set(container_id, { .session = session, .has_own_permission_defaults = has_own_permission_defaults });
    if (on_session_made)
        on_session_made(*session, has_own_permission_defaults);
    return session;
}

// NB: The stores are left null for a database that this version cannot use, and the caller then makes ones that save
//     nothing. As for the ordinary session, the decision is made for the file as a whole.
ErrorOr<void> ContainerSessions::open_databases(BrowsingSession& session, ByteString const& directory)
{
    TRY(Core::Directory::create(directory, Core::Directory::CreateDirectories::Yes, 0700));
    auto database = TRY(Database::Database::create(directory, "Ladybird"sv));

    auto cookies_outcome = TRY(CookieJar::migrate_schema(database, Database::MigrationMode::CheckOnly));
    auto hsts_outcome = TRY(HSTSStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
    auto storage_outcome = TRY(StorageJar::migrate_schema(database, Database::MigrationMode::CheckOnly));

    auto all_succeeded = [&] {
        return cookies_outcome == Database::MigrationOutcome::Success
            && hsts_outcome == Database::MigrationOutcome::Success
            && storage_outcome == Database::MigrationOutcome::Success;
    };

    if (all_succeeded()) {
        cookies_outcome = TRY(CookieJar::migrate_schema(database));
        if (cookies_outcome == Database::MigrationOutcome::Success)
            hsts_outcome = TRY(HSTSStore::migrate_schema(database));
        if (all_succeeded())
            storage_outcome = TRY(StorageJar::migrate_schema(database));
    }

    if (!all_succeeded()) {
        warnln("The browsing database of container {} was created by a newer Ladybird version; its cookies, web storage and HSTS policies will not be persisted this session", *session.container_id());
        return {};
    }

    auto cookie_jar = TRY(CookieJar::create(database));
    auto hsts_store = TRY(HSTSStore::create(database));
    auto storage_jar = TRY(StorageJar::create(database));

    session.cookie_jar = move(cookie_jar);
    session.hsts_store = move(hsts_store);
    session.storage_jar = move(storage_jar);
    return {};
}

void ContainerSessions::for_each_session(Function<void(BrowsingSession&, HasOwnPermissionDefaults)> const& callback) const
{
    for (auto const& [container_id, entry] : m_sessions)
        callback(*entry.session, entry.has_own_permission_defaults);
}

void ContainerSessions::make_session_of_every_container()
{
    // NB: Whoever hears of a new session may change the store, so the store is not walked while they are made.
    Vector<ContainerId> container_ids;
    for (auto const& container : m_store->containers())
        container_ids.append(container.id);

    for (auto container_id : container_ids) {
        if (m_store->contains(container_id))
            (void)session_for(container_id);
    }
}

ErrorOr<void> ContainerSessions::remove_container(ContainerId container_id)
{
    TRY(m_store->remove(container_id));

    // NB: A session that was made holds its database open, and so do the processes that serve its tabs.
    if (auto entry = m_sessions.get(container_id); entry.has_value())
        erase_site_data_of(*entry->session);
    else
        delete_data_of(container_id);
    return {};
}

void ContainerSessions::erase_site_data_of(BrowsingSession& session)
{
    session.cookie_jar->expire_cookies_accessed_since(UnixDateTime::earliest());
    session.storage_jar->remove_items_accessed_since(UnixDateTime::earliest());
    session.hsts_store->remove_policies_observed_since(UnixDateTime::earliest());

    for (auto name : Web::Permissions::PERMISSION_NAMES) {
        for (auto const& site : session.permission_manager->site_decisions(name))
            session.permission_manager->set_decision(name, site.origin, {});
    }

    session.trusted_certificates.clear();
    session.rejected_self_signed_certificates.clear();
}

void ContainerSessions::delete_data_of(ContainerId container_id)
{
    for (auto const& directory : { m_directories.config, m_directories.data, m_directories.cache }) {
        auto path = directory_of_container(directory, container_id);
        if (!FileSystem::exists(path))
            continue;
        if (auto result = FileSystem::remove(path, FileSystem::RecursionMode::Allowed); result.is_error())
            warnln("Unable to delete the site data of container {} at {}: {}", container_id, path, result.error());
    }
}

void ContainerSessions::delete_data_of_removed_containers()
{
    // NB: A store that could not read its file holds no containers, which does not mean that there are none.
    if (!m_store->is_persistent() || !m_store->knows_every_container())
        return;

    HashTable<ContainerId> containers_with_data;
    for (auto const& directory : { m_directories.config, m_directories.data, m_directories.cache }) {
        Core::DirIterator iterator(directory, Core::DirIterator::SkipParentAndBaseDir);
        while (iterator.has_next()) {
            // NB: Only this class puts anything here, so a name that is not an ID is nothing to delete.
            if (auto container_id = iterator.next_path().to_number<ContainerId>(); container_id.has_value())
                containers_with_data.set(*container_id);
        }
    }

    for (auto container_id : containers_with_data) {
        if (!m_store->contains(container_id) && !m_sessions.contains(container_id))
            delete_data_of(container_id);
    }
}

}
