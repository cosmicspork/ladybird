/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/NonnullRefPtr.h>
#include <AK/RefPtr.h>
#include <LibWebView/BrowsingSession.h>
#include <LibWebView/ContainerStore.h>
#include <LibWebView/Export.h>
#include <LibWebView/Forward.h>

namespace WebView {

// The browsing sessions of the containers. Each container has a session of its own, with its own cookies, storage,
// HSTS policies, permissions and HTTP cache, which nothing shares with the ordinary session or with another container.
//
// A container that the store saves keeps its site data in directories named by its ID, so that its tabs find it again
// after a restart. A container that the store does not know, such as one that was removed while a tab of it was still
// open, gets a session that saves nothing.
class WEBVIEW_API ContainerSessions {
    AK_MAKE_NONCOPYABLE(ContainerSessions);
    AK_MAKE_NONMOVABLE(ContainerSessions);

public:
    AK_ALLOC_WITH_KMALLOC;

    // Where the containers keep what they save. Each container has a directory named by its ID in each of these.
    struct Directories {
        // The permission decisions.
        ByteString config;
        // The database of cookies, web storage and HSTS policies.
        ByteString data;
        // The HTTP caches, which RequestServerManager makes.
        ByteString cache;
    };

    enum class KeepsDatabases : u8 {
        No,
        Yes,
    };

    ContainerSessions(NonnullOwnPtr<ContainerStore>, Directories, KeepsDatabases, PermissionManager& ordinary_permission_manager);
    ~ContainerSessions();

    ContainerStore& store() { return *m_store; }
    ContainerStore const& store() const { return *m_store; }

    // The session of the container, which is made when first asked for.
    NonnullRefPtr<BrowsingSession> session_for(ContainerId);
    RefPtr<BrowsingSession> session_if_made(ContainerId) const;

    // Whether the permission manager of a session holds defaults of its own. One that saves nothing reads them from
    // the ordinary session, like that of a private session.
    enum class HasOwnPermissionDefaults : u8 {
        No,
        Yes,
    };
    void for_each_session(Function<void(BrowsingSession&, HasOwnPermissionDefaults)> const&) const;

    // Makes the session of every container that the store holds, for what has to reach the site data of them all,
    // including the containers that no tab has used in this run.
    void make_session_of_every_container();

    // Called with each session once it is made, before anything uses it.
    Function<void(BrowsingSession&, HasOwnPermissionDefaults)> on_session_made;

    // Removes the container from the store, along with what it saved. If a session of it was made in this run, its
    // processes still hold its files open: what the session holds is erased at once, and the files that are left are
    // deleted when the browser next starts. Closing the container's tabs is up to the caller.
    ErrorOr<void> remove_container(ContainerId);

    // Deletes what was saved for containers that the store does not hold, which were removed while in use.
    void delete_data_of_removed_containers();

private:
    struct Entry {
        NonnullRefPtr<BrowsingSession> session;
        HasOwnPermissionDefaults has_own_permission_defaults { HasOwnPermissionDefaults::No };
    };

    ErrorOr<void> open_databases(BrowsingSession&, ByteString const& directory);
    void delete_data_of(ContainerId);
    static void erase_site_data_of(BrowsingSession&);

    NonnullOwnPtr<ContainerStore> m_store;
    Directories m_directories;
    KeepsDatabases m_keeps_databases { KeepsDatabases::No };
    PermissionManager& m_ordinary_permission_manager;

    HashMap<ContainerId, Entry> m_sessions;
};

}
