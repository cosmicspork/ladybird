/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/StdLibExtras.h>
#include <AK/Vector.h>
#include <LibURL/Parser.h>
#include <LibURL/PublicSuffixData.h>
#include <LibURL/URL.h>
#include <LibWebCommon/RustFFI.h>
#include <LibWebCommon/WebView/ContainerSiteAssignments.h>

namespace WebView {

Optional<String> normalize_container_site(StringView input)
{
    input = input.trim_whitespace();
    if (input.is_empty())
        return {};

    // NB: A host name with a port, such as "localhost:8080", would parse as a URL with the scheme "localhost".
    Optional<URL::URL> url;
    if (input.contains("://"sv)) {
        url = URL::Parser::basic_parse(input);
    } else {
        auto with_scheme = MUST(String::formatted("https://{}", input));
        url = URL::Parser::basic_parse(with_scheme.bytes_as_string_view());
    }

    if (!url.has_value() || !url->host().has_value())
        return {};
    auto site = url->host()->serialize();

    // NB: An assignment also covers the hosts below it, so one for a public suffix would be one for every site that
    //     ends in it. A name that is only a suffix by the rule for unlisted top-level domains, such as "localhost" or
    //     that of an intranet, is a site.
    if (URL::PublicSuffixData::is_matching_public_suffix(site, URL::PublicSuffixData::IncludeStarRule::No))
        return {};

    if (!Web::FFI::container_rules_is_site(site.bytes()))
        return {};
    return site;
}

ContainerSiteAssignments::ContainerSiteAssignments()
{
    rebuild();
}

ContainerSiteAssignments::ContainerSiteAssignments(OrderedHashMap<String, ContainerId> sites)
    : m_sites(move(sites))
{
    rebuild();
}

ContainerSiteAssignments::ContainerSiteAssignments(ContainerSiteAssignments const& other)
    : m_sites(other.m_sites)
{
    rebuild();
}

ContainerSiteAssignments::ContainerSiteAssignments(ContainerSiteAssignments&& other)
    : m_sites(move(other.m_sites))
    , m_rules(exchange(other.m_rules, nullptr))
{
    // NB: Assignments that were moved from are those of the default constructor.
    other.m_sites.clear();
    other.rebuild();
}

ContainerSiteAssignments& ContainerSiteAssignments::operator=(ContainerSiteAssignments const& other)
{
    if (this != &other) {
        m_sites = other.m_sites;
        rebuild();
    }
    return *this;
}

ContainerSiteAssignments& ContainerSiteAssignments::operator=(ContainerSiteAssignments&& other)
{
    if (this != &other) {
        swap(m_sites, other.m_sites);
        swap(m_rules, other.m_rules);
    }
    return *this;
}

ContainerSiteAssignments::~ContainerSiteAssignments()
{
    Web::FFI::container_rules_free(m_rules);
}

void ContainerSiteAssignments::rebuild()
{
    Web::FFI::container_rules_free(m_rules);
    m_rules = Web::FFI::container_rules_create();

    Vector<String> sites_that_are_none;
    for (auto const& [site, container] : m_sites) {
        if (!Web::FFI::container_rules_assign(m_rules, site.bytes(), container))
            sites_that_are_none.append(site);
    }
    for (auto const& site : sites_that_are_none)
        m_sites.remove(site);
}

Optional<ContainerId> ContainerSiteAssignments::container_for_host(StringView host) const
{
    auto container = Web::FFI::container_rules_container_for_host(m_rules, host.bytes());
    if (container == 0)
        return {};
    return container;
}

Optional<ContainerId> ContainerSiteAssignments::container_to_open_in(URL::URL const& url, TabIsPrivate tab_is_private, Optional<ContainerId> current_container) const
{
    String host;
    if (url.scheme().is_one_of("http"sv, "https"sv) && url.host().has_value())
        host = url.host()->serialize();

    auto container = Web::FFI::container_rules_container_to_open_in(m_rules, host.bytes(), tab_is_private == TabIsPrivate::Yes, current_container.value_or(0));
    if (container == 0)
        return {};
    return container;
}

}
