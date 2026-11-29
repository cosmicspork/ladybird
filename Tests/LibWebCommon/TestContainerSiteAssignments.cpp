/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebCommon/WebView/ContainerSiteAssignments.h>

using WebView::ContainerId;
using WebView::ContainerSiteAssignments;
using WebView::normalize_container_site;

static constexpr ContainerId work = 1;
static constexpr ContainerId banking = 2;

static URL::URL url(StringView text)
{
    return URL::Parser::basic_parse(text).release_value();
}

struct SiteAndContainer {
    StringView site;
    ContainerId container { 0 };
};

static ContainerSiteAssignments assignments(std::initializer_list<SiteAndContainer> sites)
{
    OrderedHashMap<String, ContainerId> map;
    for (auto const& site : sites)
        map.set(MUST(String::from_utf8(site.site)), site.container);
    return ContainerSiteAssignments { move(map) };
}

TEST_CASE(a_site_is_the_host_of_what_the_user_typed)
{
    EXPECT_EQ(normalize_container_site("example.com"sv), "example.com"_string);
    EXPECT_EQ(normalize_container_site("  Example.COM  "sv), "example.com"_string);
    EXPECT_EQ(normalize_container_site("mail.example.com"sv), "mail.example.com"_string);
    EXPECT_EQ(normalize_container_site("https://www.example.com:8443/path?query#fragment"sv), "www.example.com"_string);
    EXPECT_EQ(normalize_container_site("http://example.com"sv), "example.com"_string);
    EXPECT_EQ(normalize_container_site("example.com:8080"sv), "example.com"_string);
    EXPECT_EQ(normalize_container_site("example.co.uk"sv), "example.co.uk"_string);
    EXPECT_EQ(normalize_container_site("bücher.example"sv), "xn--bcher-kva.example"_string);
    EXPECT_EQ(normalize_container_site("localhost"sv), "localhost"_string);
    EXPECT_EQ(normalize_container_site("127.0.0.1"sv), "127.0.0.1"_string);
    EXPECT_EQ(normalize_container_site("[::1]"sv), "[::1]"_string);
}

TEST_CASE(text_that_names_no_site_is_refused)
{
    EXPECT(!normalize_container_site(""sv).has_value());
    EXPECT(!normalize_container_site("   "sv).has_value());
    EXPECT(!normalize_container_site("exa mple.com"sv).has_value());
    EXPECT(!normalize_container_site("about:blank"sv).has_value());
    EXPECT(!normalize_container_site("file:///home/user/page.html"sv).has_value());

    // An assignment for a public suffix would be one for every site that ends in it.
    EXPECT(!normalize_container_site("com"sv).has_value());
    EXPECT(!normalize_container_site("co.uk"sv).has_value());
}

TEST_CASE(a_host_is_assigned_by_the_most_specific_site_above_it)
{
    auto sites = assignments({ { "example.com"sv, work }, { "pay.example.com"sv, banking } });

    EXPECT_EQ(sites.container_for_host("example.com"sv), work);
    EXPECT_EQ(sites.container_for_host("www.example.com"sv), work);
    EXPECT_EQ(sites.container_for_host("pay.example.com"sv), banking);
    EXPECT_EQ(sites.container_for_host("secure.pay.example.com"sv), banking);
    EXPECT(!sites.container_for_host("example.org"sv).has_value());
    EXPECT(!sites.container_for_host("notexample.com"sv).has_value());
    EXPECT(!sites.container_for_host(""sv).has_value());
}

TEST_CASE(an_assigned_site_opens_in_its_container)
{
    auto sites = assignments({ { "bank.example"sv, banking } });
    using enum ContainerSiteAssignments::TabIsPrivate;

    // From a tab in no container, and from a tab in another container.
    EXPECT_EQ(sites.container_to_open_in(url("https://bank.example/login"sv), No, {}), banking);
    EXPECT_EQ(sites.container_to_open_in(url("http://www.bank.example:8080/"sv), No, work), banking);

    // A tab that is in the container already may show the page.
    EXPECT(!sites.container_to_open_in(url("https://bank.example/login"sv), No, banking).has_value());
}

TEST_CASE(other_pages_stay_where_the_tab_is)
{
    auto sites = assignments({ { "bank.example"sv, banking } });
    using enum ContainerSiteAssignments::TabIsPrivate;

    EXPECT(!sites.container_to_open_in(url("https://news.example/"sv), No, {}).has_value());
    EXPECT(!sites.container_to_open_in(url("https://news.example/"sv), No, banking).has_value());

    // Only pages loaded over HTTP have a site.
    EXPECT(!sites.container_to_open_in(url("about:blank"sv), No, {}).has_value());
    EXPECT(!sites.container_to_open_in(url("file:///home/user/bank.example"sv), No, {}).has_value());
    EXPECT(!sites.container_to_open_in(url("ftp://bank.example/"sv), No, {}).has_value());
    EXPECT(!sites.container_to_open_in(url("data:text/html,bank.example"sv), No, work).has_value());

    // A private window has no containers.
    EXPECT(!sites.container_to_open_in(url("https://bank.example/"sv), Yes, {}).has_value());
}

TEST_CASE(assignments_that_cannot_be_are_left_out)
{
    auto sites = assignments({
        { "example.com"sv, work },
        { "Example.org"sv, work },
        { "https://example.net"sv, work },
        { "example.test"sv, 0 },
    });

    EXPECT_EQ(sites.sites().size(), 1u);
    EXPECT_EQ(sites.sites().get("example.com"sv), work);
    EXPECT(!sites.container_for_host("example.org"sv).has_value());
    EXPECT(!sites.container_for_host("example.test"sv).has_value());
}

TEST_CASE(assignments_can_be_copied_and_moved)
{
    auto sites = assignments({ { "example.com"sv, work } });

    auto copy = sites;
    EXPECT_EQ(copy.container_for_host("example.com"sv), work);
    EXPECT_EQ(sites.container_for_host("example.com"sv), work);

    auto moved = move(sites);
    EXPECT_EQ(moved.container_for_host("example.com"sv), work);
    EXPECT(sites.sites().is_empty());
    EXPECT(!sites.container_for_host("example.com"sv).has_value());

    ContainerSiteAssignments assigned;
    assigned = copy;
    EXPECT_EQ(assigned.container_for_host("example.com"sv), work);
    assigned = ContainerSiteAssignments {};
    EXPECT(!assigned.container_for_host("example.com"sv).has_value());
}
