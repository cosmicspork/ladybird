/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The user's rules for which container a site opens in, and the decisions made from them.
//!
//! A container is a set of tabs that keep their cookies and other site data apart from every other tab. The user can
//! assign a site to a container, such as "always open example.com in Work". An [`Assignments`] holds those rules, and
//! decides, for a page that a tab is about to show, whether the tab may show it or whether the page belongs in a tab
//! of another container.
//!
//! This crate only decides. It does no I/O, knows nothing of URLs or of the public suffix list, and has no unsafe
//! code: whoever asks tells it the host of the page and where the tab is.

mod assignments;
mod site;

pub use assignments::{Assignments, ContainerId, Decision, TabContext};
pub use site::SitePattern;
