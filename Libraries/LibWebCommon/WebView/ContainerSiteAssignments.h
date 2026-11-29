/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/HashMap.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringView.h>
#include <AK/Types.h>
#include <LibURL/Forward.h>
#include <LibWebCommon/Export.h>

namespace Web::FFI {

struct ContainerRules;

}

namespace WebView {

// The name the browser knows a container by. It is never zero and never given to a second container.
using ContainerId = u32;

// The site a user assigns to a container, from what they typed, or nothing if the text names no site. The text may be
// a host name or a URL; its scheme, port and path are dropped. A public suffix such as "com" is not a site.
WEBCOMMON_API Optional<String> normalize_container_site(StringView);

// The sites the user assigned to containers, such as "always open example.com in Work". An assignment for a host name
// is also one for the hosts below it, and the most specific assignment wins. The container rules crate decides by them
// (Libraries/LibWebCommon/ContainerRules/Rust).
class WEBCOMMON_API ContainerSiteAssignments {
public:
    ContainerSiteAssignments();
    // NB: An assignment whose site is not in the spelling of normalize_container_site() is left out.
    explicit ContainerSiteAssignments(OrderedHashMap<String, ContainerId>);
    ContainerSiteAssignments(ContainerSiteAssignments const&);
    ContainerSiteAssignments(ContainerSiteAssignments&&);
    ContainerSiteAssignments& operator=(ContainerSiteAssignments const&);
    ContainerSiteAssignments& operator=(ContainerSiteAssignments&&);
    ~ContainerSiteAssignments();

    OrderedHashMap<String, ContainerId> const& sites() const { return m_sites; }

    // The container the host is assigned to. The host is as URL::Host::serialize() spells it.
    Optional<ContainerId> container_for_host(StringView host) const;

    enum class TabIsPrivate : u8 {
        No,
        Yes,
    };

    // The container a page belongs in instead of the tab that is about to show it, or nothing if the tab may show it.
    // A page of an assigned site opens in its container from anywhere else, a page of any other site stays where the
    // tab is, and so does every page of a private window. Only HTTP and HTTPS pages have a site.
    Optional<ContainerId> container_to_open_in(URL::URL const&, TabIsPrivate, Optional<ContainerId> current_container) const;

private:
    void rebuild();

    OrderedHashMap<String, ContainerId> m_sites;
    Web::FFI::ContainerRules* m_rules { nullptr };
};

}
