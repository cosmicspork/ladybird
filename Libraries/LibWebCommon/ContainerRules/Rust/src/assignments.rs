/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use crate::site::SitePattern;

/// The name the browser knows a container by. It is never zero and never given to a second container.
pub type ContainerId = u32;

/// Where the tab is that is about to show a page.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TabContext {
    /// A tab of an ordinary window, in the container with the ID, or in none.
    Ordinary(Option<ContainerId>),
    /// A tab of a private window. Private windows have no containers.
    Private,
}

/// What to do with a page that a tab is about to show.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Decision {
    /// The tab shows the page.
    Stay,
    /// The page belongs in a tab of the container with the ID.
    OpenIn(ContainerId),
}

/// The sites the user assigned to containers.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Assignments {
    // NB: Kept in the order the user made them, which is the order they are shown in.
    rules: Vec<(SitePattern, ContainerId)>,
}

impl Assignments {
    /// No site is assigned to a container.
    pub fn new() -> Self {
        Self::default()
    }

    pub fn is_empty(&self) -> bool {
        self.rules.is_empty()
    }

    /// The assignments, in the order they were made.
    pub fn iter(&self) -> impl Iterator<Item = (&SitePattern, ContainerId)> {
        self.rules.iter().map(|(pattern, container)| (pattern, *container))
    }

    /// Assigns the site to the container. A site that was assigned to another container moves to this one, and keeps
    /// its place among the assignments.
    pub fn assign(&mut self, pattern: SitePattern, container: ContainerId) {
        match self.rules.iter_mut().find(|(existing, _)| *existing == pattern) {
            Some(rule) => rule.1 = container,
            None => self.rules.push((pattern, container)),
        }
    }

    /// Returns whether the site was assigned.
    pub fn unassign(&mut self, pattern: &SitePattern) -> bool {
        let count = self.rules.len();
        self.rules.retain(|(existing, _)| existing != pattern);
        self.rules.len() != count
    }

    /// Forgets every assignment to the container, which is what happens to them when the container is removed.
    /// Returns how many there were.
    pub fn unassign_container(&mut self, container: ContainerId) -> usize {
        let count = self.rules.len();
        self.rules.retain(|(_, existing)| *existing != container);
        count - self.rules.len()
    }

    /// The container the host is assigned to: that of the most specific pattern that covers it.
    pub fn container_for_host(&self, host: &str) -> Option<ContainerId> {
        self.rules
            .iter()
            .filter(|(pattern, _)| pattern.covers(host))
            .max_by_key(|(pattern, _)| pattern.specificity())
            .map(|(_, container)| *container)
    }

    /// Whether a tab may show a page of the host, which is `None` for a page that has none, such as `about:blank`
    /// or a file.
    ///
    /// A page of an assigned site opens in its container, from wherever it is reached. A page of a site that is not
    /// assigned stays where the tab is, so that following a link out of a container does not leave the container.
    /// The pages of a private window stay in the private window.
    pub fn decide(&self, host: Option<&str>, context: TabContext) -> Decision {
        let TabContext::Ordinary(current) = context else {
            return Decision::Stay;
        };
        match host.and_then(|host| self.container_for_host(host)) {
            Some(assigned) if current != Some(assigned) => Decision::OpenIn(assigned),
            _ => Decision::Stay,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const WORK: ContainerId = 1;
    const BANKING: ContainerId = 2;
    const SHOPPING: ContainerId = 3;

    fn pattern(text: &str) -> SitePattern {
        SitePattern::parse(text).unwrap_or_else(|| panic!("{text:?} should be a pattern"))
    }

    fn assignments(rules: &[(&str, ContainerId)]) -> Assignments {
        let mut assignments = Assignments::new();
        for (site, container) in rules {
            assignments.assign(pattern(site), *container);
        }
        assignments
    }

    #[test]
    fn nothing_is_assigned_at_first() {
        let assignments = Assignments::new();
        assert!(assignments.is_empty());
        assert_eq!(assignments.container_for_host("example.com"), None);
        assert_eq!(
            assignments.decide(Some("example.com"), TabContext::Ordinary(None)),
            Decision::Stay
        );
        assert_eq!(
            assignments.decide(Some("example.com"), TabContext::Ordinary(Some(WORK))),
            Decision::Stay
        );
    }

    #[test]
    fn a_site_and_the_hosts_below_it_are_assigned() {
        let assignments = assignments(&[("example.com", WORK)]);
        assert_eq!(assignments.container_for_host("example.com"), Some(WORK));
        assert_eq!(assignments.container_for_host("docs.example.com"), Some(WORK));
        assert_eq!(assignments.container_for_host("example.org"), None);
        assert_eq!(assignments.container_for_host("notexample.com"), None);
    }

    #[test]
    fn the_most_specific_assignment_wins_in_any_order() {
        for rules in [
            [("example.com", WORK), ("pay.example.com", BANKING)],
            [("pay.example.com", BANKING), ("example.com", WORK)],
        ] {
            let assignments = assignments(&rules);
            assert_eq!(assignments.container_for_host("example.com"), Some(WORK));
            assert_eq!(assignments.container_for_host("www.example.com"), Some(WORK));
            assert_eq!(assignments.container_for_host("pay.example.com"), Some(BANKING));
            assert_eq!(assignments.container_for_host("secure.pay.example.com"), Some(BANKING));
        }
    }

    #[test]
    fn assigning_a_site_again_moves_it_and_keeps_its_place() {
        let mut assignments = assignments(&[("example.com", WORK), ("shop.example", SHOPPING)]);
        assignments.assign(pattern("example.com"), BANKING);

        let rules: Vec<_> = assignments
            .iter()
            .map(|(pattern, container)| (pattern.as_str().to_owned(), container))
            .collect();
        assert_eq!(
            rules,
            [
                ("example.com".to_owned(), BANKING),
                ("shop.example".to_owned(), SHOPPING)
            ]
        );
    }

    #[test]
    fn a_site_can_be_unassigned() {
        let mut assignments = assignments(&[("example.com", WORK)]);
        assert!(!assignments.unassign(&pattern("www.example.com")));
        assert_eq!(assignments.container_for_host("www.example.com"), Some(WORK));

        assert!(assignments.unassign(&pattern("example.com")));
        assert!(!assignments.unassign(&pattern("example.com")));
        assert!(assignments.is_empty());
    }

    #[test]
    fn removing_a_container_forgets_its_assignments_only() {
        let mut assignments = assignments(&[
            ("example.com", WORK),
            ("bank.example", BANKING),
            ("intranet.example", WORK),
        ]);
        assert_eq!(assignments.unassign_container(WORK), 2);
        assert_eq!(assignments.unassign_container(WORK), 0);
        assert_eq!(assignments.container_for_host("example.com"), None);
        assert_eq!(assignments.container_for_host("bank.example"), Some(BANKING));
    }

    #[test]
    fn an_assigned_site_opens_in_its_container_from_anywhere_else() {
        let assignments = assignments(&[("bank.example", BANKING)]);
        for context in [
            TabContext::Ordinary(None),
            TabContext::Ordinary(Some(WORK)),
            TabContext::Ordinary(Some(SHOPPING)),
        ] {
            assert_eq!(
                assignments.decide(Some("bank.example"), context),
                Decision::OpenIn(BANKING)
            );
            assert_eq!(
                assignments.decide(Some("login.bank.example"), context),
                Decision::OpenIn(BANKING)
            );
        }
    }

    #[test]
    fn an_assigned_site_stays_in_its_container() {
        let assignments = assignments(&[("bank.example", BANKING)]);
        assert_eq!(
            assignments.decide(Some("bank.example"), TabContext::Ordinary(Some(BANKING))),
            Decision::Stay
        );
    }

    #[test]
    fn a_site_that_is_not_assigned_stays_where_the_tab_is() {
        let assignments = assignments(&[("bank.example", BANKING)]);
        for context in [
            TabContext::Ordinary(None),
            TabContext::Ordinary(Some(BANKING)),
            TabContext::Ordinary(Some(WORK)),
        ] {
            assert_eq!(assignments.decide(Some("news.example"), context), Decision::Stay);
        }
    }

    #[test]
    fn a_page_without_a_host_stays_where_the_tab_is() {
        let assignments = assignments(&[("bank.example", BANKING)]);
        assert_eq!(assignments.decide(None, TabContext::Ordinary(None)), Decision::Stay);
        assert_eq!(
            assignments.decide(None, TabContext::Ordinary(Some(WORK))),
            Decision::Stay
        );
    }

    #[test]
    fn a_private_window_keeps_its_pages() {
        let assignments = assignments(&[("bank.example", BANKING)]);
        assert_eq!(
            assignments.decide(Some("bank.example"), TabContext::Private),
            Decision::Stay
        );
        assert_eq!(assignments.decide(None, TabContext::Private), Decision::Stay);
    }
}
