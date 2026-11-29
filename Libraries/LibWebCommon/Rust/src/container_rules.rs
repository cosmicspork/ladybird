/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The C ABI through which LibWebCommon's Containers::SiteAssignments reaches the container rules crate, which
//! decides which container a site opens in. Strings are lent as UTF-8 for the call. A container crosses as its ID,
//! and zero, which is no container's ID, stands for no container.

use ak::Span;
use libwebcommon_container_rules_rust::{Assignments, Decision, SitePattern, TabContext};

use crate::rust_panic::abort_on_panic;

/// The assignments that C++ holds, and frees with `container_rules_free`.
pub struct ContainerRules(Assignments);

/// The bytes as a string, or `None` where they are not UTF-8, which no host is.
fn as_str(bytes: Span<'_, u8>) -> Option<&str> {
    std::str::from_utf8(bytes.as_slice()).ok()
}

/// Rules under which no site is assigned to a container.
#[unsafe(no_mangle)]
pub extern "C" fn container_rules_create() -> *mut ContainerRules {
    abort_on_panic(|| Box::into_raw(Box::new(ContainerRules(Assignments::new()))))
}

/// # Safety
///
/// `rules` must be null or a pointer `container_rules_create` returned, which is not used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn container_rules_free(rules: *mut ContainerRules) {
    abort_on_panic(|| {
        if !rules.is_null() {
            // SAFETY: The caller passes a pointer from `container_rules_create` and gives it up.
            drop(unsafe { Box::from_raw(rules) });
        }
    });
}

/// Assigns the site to the container, and returns whether `site` is a site and `container` a container's ID.
///
/// # Safety
///
/// `rules` must be a pointer `container_rules_create` returned.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn container_rules_assign(
    rules: *mut ContainerRules,
    site: Span<'_, u8>,
    container: u32,
) -> bool {
    abort_on_panic(|| {
        let Some(pattern) = as_str(site).and_then(SitePattern::parse) else {
            return false;
        };
        if container == 0 {
            return false;
        }
        // SAFETY: The caller passes a pointer from `container_rules_create`.
        let rules = unsafe { &mut *rules };
        rules.0.assign(pattern, container);
        true
    })
}

/// The ID of the container the host is assigned to, or zero if it is assigned to none.
///
/// # Safety
///
/// `rules` must be a pointer `container_rules_create` returned.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn container_rules_container_for_host(rules: *const ContainerRules, host: Span<'_, u8>) -> u32 {
    abort_on_panic(|| {
        // SAFETY: The caller passes a pointer from `container_rules_create`.
        let rules = unsafe { &*rules };
        // NB: A host that is not UTF-8 is none that a site could have been assigned for.
        as_str(host)
            .and_then(|host| rules.0.container_for_host(host))
            .unwrap_or(0)
    })
}

/// The ID of the container that a page of the host belongs in instead of the tab that is about to show it, or zero if
/// the tab may show it. The host is empty for a page that has none. The tab is in the container with the ID
/// `current_container`, or in none if that is zero, unless it is in a private window.
///
/// # Safety
///
/// `rules` must be a pointer `container_rules_create` returned.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn container_rules_container_to_open_in(
    rules: *const ContainerRules,
    host: Span<'_, u8>,
    is_private: bool,
    current_container: u32,
) -> u32 {
    abort_on_panic(|| {
        // SAFETY: The caller passes a pointer from `container_rules_create`.
        let rules = unsafe { &*rules };
        let context = if is_private {
            TabContext::Private
        } else {
            TabContext::Ordinary((current_container != 0).then_some(current_container))
        };
        let host = as_str(host).filter(|host| !host.is_empty());
        match rules.0.decide(host, context) {
            Decision::Stay => 0,
            Decision::OpenIn(container) => container,
        }
    })
}

/// Whether a site can be assigned by the text: it is a host in the spelling a URL parser serializes one in.
#[unsafe(no_mangle)]
pub extern "C" fn container_rules_is_site(site: Span<'_, u8>) -> bool {
    abort_on_panic(|| as_str(site).and_then(SitePattern::parse).is_some())
}
