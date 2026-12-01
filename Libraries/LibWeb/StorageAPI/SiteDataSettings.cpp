/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibURL/Origin.h>
#include <LibURL/Site.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/StorageAPI/SiteDataSettings.h>

namespace Web::StorageAPI {

SiteDataSettings& SiteDataSettings::the()
{
    static auto& settings = *new SiteDataSettings;
    return settings;
}

SiteDataSettings::SiteDataSettings() = default;
SiteDataSettings::~SiteDataSettings() = default;

void SiteDataSettings::set_rules(SiteDataPolicy policy, OrderedHashMap<String, SiteDataPolicy> site_policies)
{
    m_rules.with_write_locked([&](SiteDataRules& rules) {
        rules = SiteDataRules { policy, move(site_policies) };
        m_allow_everything.store(rules.allow_everything());
    });
}

void SiteDataSettings::set_site_policy_for_testing(String const& site, Optional<SiteDataPolicy> policy)
{
    m_rules.with_write_locked([&](SiteDataRules& rules) {
        auto site_policies = rules.site_policies();
        if (policy.has_value())
            site_policies.set(site, *policy);
        else
            site_policies.remove(site);
        rules = SiteDataRules { rules.default_policy(), move(site_policies) };
        m_allow_everything.store(rules.allow_everything());
    });
}

bool SiteDataSettings::allows_storage_in(HTML::Environment const& environment) const
{
    if (m_allow_everything.load())
        return true;

    auto const* settings = as_if<HTML::EnvironmentSettingsObject>(environment);
    auto origin = settings ? settings->origin() : environment.creation_url.origin();

    // NB: An environment is in a page of its own site until it says which page it is in.
    auto const& top_level_origin = environment.top_level_origin.has_value() ? *environment.top_level_origin : origin;

    auto has_cross_site_ancestor = settings && settings->has_cross_site_ancestor();

    return m_rules.with_read_locked([&](SiteDataRules const& rules) {
        return rules.storage_access(top_level_origin, origin, has_cross_site_ancestor) != SiteDataAccess::Denied;
    });
}

}
