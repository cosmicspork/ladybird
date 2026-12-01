/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Atomic.h>
#include <AK/HashMap.h>
#include <AK/Optional.h>
#include <AK/RWLockProtected.h>
#include <AK/String.h>
#include <AK/kmalloc.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/StorageAPI/SiteDataPolicy.h>

namespace Web::StorageAPI {

// Holds the user's rules for which sites may keep site data, for this process: a policy for every site and the
// exceptions to it. Populated from the browser process, which holds the rules of the browsing session and decides by
// them itself for the storage it keeps.
//
// The site that decides is the one of the top-level document, so a frame keeps data by the rules of the page it is in.
//
// The rules are set on the main thread. Any thread may ask them, as a worker's thread does when it opens a database.
class WEB_API SiteDataSettings {
public:
    AK_ALLOC_WITH_KMALLOC;

    static SiteDataSettings& the();

    void set_rules(SiteDataPolicy, OrderedHashMap<String, SiteDataPolicy> site_policies);

    // Changes one exception, or removes it when no policy is given, and keeps the rest of the rules.
    void set_site_policy_for_testing(String const& site, Optional<SiteDataPolicy>);

    // Whether the user lets the environment use storage that is kept by storage key.
    bool allows_storage_in(HTML::Environment const&) const;

private:
    SiteDataSettings();
    ~SiteDataSettings();

    RWLockProtected<SiteDataRules> m_rules;

    // Whether every site may keep site data, which is so until the user says otherwise.
    Atomic<bool> m_allow_everything { true };
};

}
